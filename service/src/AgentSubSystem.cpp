#include "AgentSubSystem.h"
#include "Bridge/SIM/HistorySimulationBase.h"
#include "Bridge/exchange.h"
#include "ExchangeManager.h"
#include "KBarBuilder.h"
#include "Nodes/FunctionNode.h"
#include "Nodes/PortfolioNode.h"
#include "Nodes/ProtectionNode.h"
#include "Nodes/QuoteNode.h"
#include "Nodes/DebugNode.h"
#include "Nodes/XGBoostNode.h"
#include "Nodes/SignalNode.h"
#include "Nodes/SignalNodeBase.h"
#include "StrategyNode.h"
#include "Util/log.h"
#include "Util/DecisionSet.h"
#include "server.h"
#include "Util/system.h"
#include "Util/QuoteDB.h"
#include "Util/EodReport.h"
#include "StrategySubSystem.h"
#include "BrokerSubSystem.h"
#include "MarketTiming/ManualTiming.h"
#include <exception>
#include <limits>
#include <stdexcept>
#include <typeinfo>
#include <cmath>
#include <thread>
#include <algorithm>
#include <chrono>
#include "RiskSubSystem.h"
#include "Nodes/ScriptNode.h"
#include "Nodes/ExecuteNode.h"

#include "Metric/Return.h"
#include "Metric/Sharp.h"
#include "Metric/Drawdown.h"
#include "Metric/RiskMetric.h"
#include "Metric/Covariance.h"
#include "Metric/MonteCarloSimulator.h"

namespace {
// 回测中每 N 个 epoch 输出一次性能快照，避免长回测刷屏
constexpr uint64_t kGraphPerfLogInterval = 200;

constexpr bool kEnableMonteCarlo = false;

// 决策/最后 bar 的输入快照：行情 + 基本面 + 模型特征 + 预测，一行一只标的。
// 复盘时逐值 diff 就能定位"同一根 bar 两边算出不同信号"的环节（例如成交量口径
// 不同 → VMD 特征不同 → raw_strength 反号）。基本面字段名取决于 FundamentalNode
// 配置，这里按类别前缀扫描 context，不写死字段。
template <typename SymbolRange>
void DumpLastBarContext(const String& tag, DataContext& context,
                        const List<QNode*>& graph, const SymbolRange& symbols) {
    const double nan = std::numeric_limits<double>::quiet_NaN();
    auto readLast = [&context, nan](const String& key) -> double {
        if (!context.exist(key)) return nan;
        try {
            auto& v = context.get(key);
            if (auto* vec = std::get_if<Vector<double>>(&v))
                return vec->empty() ? nan : vec->back();
            if (auto* d = std::get_if<double>(&v)) return *d;
        } catch (...) {}
        return nan;
    };

    // 基本面 key 形如 "<symbol>.<category>.<field>"，按类别前缀归类
    static const Vector<String> kFundTags = {
        ".profit.", ".balance.", ".cashflow.", ".operation.",
        ".growth.", ".dupont.", ".dividend."
    };
    Map<String, Vector<String>> fundKeys;
    for (const auto& kv : context.TopKeysBySize(std::numeric_limits<size_t>::max())) {
        const String& key = kv.first;
        bool isFund = false;
        for (const auto& t : kFundTags) {
            if (key.find(t) != String::npos) { isFund = true; break; }
        }
        if (!isFund) continue;
        auto dot2 = key.find('.', key.find('.') + 1);
        if (dot2 == String::npos) continue;
        fundKeys[key.substr(0, dot2)].push_back(key);
    }

    const XGBoostNode* xgb = nullptr;
    for (auto node : graph) {
        if (auto* p = dynamic_cast<XGBoostNode*>(node)) { xgb = p; break; }
    }

    INFO("[BarDump][{}] bar_time={} symbols={} (行情+基本面+特征+预测)",
         tag,
         context.GetTime().empty() ? String("-")
                                   : ToString(context.GetTime().back(), "%Y-%m-%d %H:%M:%S"),
         symbols.size());

    for (auto sym : symbols) {
        const String s = get_symbol(sym);
        String feats;
        if (xgb) {
            auto it = xgb->resolvedFeatures().find(s);
            if (it != xgb->resolvedFeatures().end()) {
                for (const auto& key : it->second) {
                    if (!feats.empty()) feats += " ";
                    feats += fmt::format("{}={:.6f}", key, readLast(key));
                }
            }
        }
        String fund;
        auto fit = fundKeys.find(s);
        if (fit != fundKeys.end()) {
            for (const auto& key : fit->second) {
                if (!fund.empty()) fund += " ";
                fund += fmt::format("{}={:.4f}", key, readLast(key));
            }
        }
        INFO("[BarDump][{}] {} close={:.4f} org_close={:.4f} open={:.4f} high={:.4f} low={:.4f} "
             "vol={:.0f} | pred raw={:.6f} p0={:.6f} p1={:.6f} p2={:.6f} | fund[{}] | feat[{}]",
             tag, s,
             readLast(s + ".close"), readLast(s + ".org_close"),
             readLast(s + ".open"), readLast(s + ".high"), readLast(s + ".low"),
             readLast(s + ".volume"),
             readLast(s + ".raw_strength"),
             readLast(s + ".xgb_probs_0"), readLast(s + ".xgb_probs_1"), readLast(s + ".xgb_probs_2"),
             fund.empty() ? String("-") : fund, feats.empty() ? String("-") : feats);
    }
}

// 把最后一根 bar 真正喂进策略图的输入值落盘，与 live 的 [BarDump][live] 同格式。
// 背景：回测与 live 的成交量口径曾经不一致（EMD/VMD 的输入是 volume），同一根
// bar 会算出不同特征、甚至相反的信号。两边逐 bar 同格式打印后可直接 diff 复盘。
// 额外打印 vwap（amount/volume）与 adjf（adj_close/close）：前者偏离 close 一个量级
// 就是成交量单位不对（手/股），后者偏离历史一个量级就是复权基准不对，一眼可辨。
void DumpLastBarInputs(const BacktestContext* btContext, uint64_t epochs) {
    if (!btContext) return;
    for (auto sym : btContext->getSymbols()) {
        const QuoteInfo* q = btContext->getQuote(sym);
        if (!q || q->_time <= 0) continue;
        const double amount = static_cast<double>(q->_amount);
        INFO("[BarDump][backtest] {} {} close={:.4f} adj_close={:.4f} open={:.4f} "
             "high={:.4f} low={:.4f} vol={} amount={:.2f} vwap={:.4f} adjf={:.6f}",
             get_symbol(sym), ToString(q->_time, "%Y-%m-%d"),
             q->_close, q->_adj_close, q->_open, q->_high, q->_low,
             static_cast<long long>(q->_volume), amount,
             q->_volume > 0 ? amount / static_cast<double>(q->_volume) : 0.0,
             q->_close > 0 ? q->_adj_close / q->_close : 0.0);
    }
    INFO("[BarDump][backtest] window={}~{} epochs={}",
         ToString(btContext->getCommonStartTime(), "%Y-%m-%d"),
         ToString(btContext->getCommonEndTime(), "%Y-%m-%d"),
         static_cast<long long>(epochs));
}
}   // namespace

FlowSubsystem::FlowSubsystem(Server* handle):_handle(handle) {
    auto default_config = handle->GetConfig().GetDefault();
    _stock_working_range = GetWorkingRange(ExchangeName::MT_Beijing);
}

FlowSubsystem::~FlowSubsystem() {
    Release();
}

bool FlowSubsystem::LoadFlow(const String& strategy, const List<QNode*>& topo_flow) {
    bool status = true;
    _flows[strategy]._graph = topo_flow;
    _flows[strategy]._lastError.clear();
    if (!_handle->GetConfig().IsTestMode()) {
        OptimizeGraph(strategy);
    }
    return status;
}

void FlowSubsystem::OptimizeGraph(const String& strategy) {
    auto& graph = _flows[strategy]._graph;
    size_t removed = 0;

    for (auto it = graph.begin(); it != graph.end(); ) {
        auto* debugNode = dynamic_cast<DebugNode*>(*it);
        if (!debugNode) { ++it; continue; }

        // 断开所有上游连接：upstream._outs 移除指向 debugNode 的边
        for (auto& [handle, upstream] : debugNode->ins())
            upstream->Disconnect(debugNode);
        // 断开所有下游连接：downstream._ins 移除指向 debugNode 的边
        for (auto& [handle, downstream] : debugNode->outs())
            downstream->Disconnect(debugNode);

        delete debugNode;
        it = graph.erase(it);
        ++removed;
    }

    if (removed > 0)
        INFO("[OptimizeGraph] Strategy '{}': removed {} DebugNode(s)", strategy, removed);

    // TODO 1：检查每个节点的输出特征的生命周期，过了生命周期后就释放掉，初次创建时预分配vector空间，避免重复创建离散空间
    // TODO 2: 一次性计算完特征的所有vector元素，使用并行计算
}

void FlowSubsystem::ClearFlow(const String& strategy) {
    auto it = _flows.find(strategy);
    if (it != _flows.end()) {
        // 同步等待日级执行线程结束，避免 delete 节点时线程仍在使用（ExecuteNode/ManualTiming 悬空）
        joinDailyWorkerSync(it->second, strategy);
        for (auto node: it->second._graph) {
            delete node;
        }
        it->second._graph.clear();
        _flows.erase(it);
    }
}

void FlowSubsystem::SetShadowMode(const String& strategy) {
    _flows[strategy].isShadowMode = true;
    INFO("[FlowSubsystem] Strategy '{}' configured as Shadow mode", strategy);
}

void FlowSubsystem::SetStrategyCapital(const String& strategy, double capital) {
    _flows[strategy]._capital = capital;
    INFO("[FlowSubsystem] Strategy '{}' capital set to {:.0f}", strategy, capital);
}

void FlowSubsystem::SetStrategyMarginConfig(const String& strategy, const MarginConfig& config) {
    _flows[strategy]._marginConfig = config;
    INFO("[FlowSubsystem] Strategy '{}' margin config set: allowShort={}, marginRatio={}, financingRate={}, lendingRate={}",
         strategy, config._allowShort, config._initialMarginRatio, config._financingRate, config._securitiesLendingRate);
}

MarginConfig FlowSubsystem::GetStrategyMarginConfig(const String& strategy) const {
    auto it = _flows.find(strategy);
    if (it != _flows.end()) {
        return it->second._marginConfig;
    }
    return MarginConfig{};
}

void FlowSubsystem::SetStrategyCostProfile(const String& strategy, const CostProfile& profile) {
    _flows[strategy]._costProfile = profile;
    INFO("[FlowSubsystem] Strategy '{}' cost profile set: commission={:.6f}, trade_fees={}",
         strategy, profile.commissionRate(), profile._tradeFees.size());
}

CostProfile FlowSubsystem::GetStrategyCostProfile(const String& strategy) const {
    auto it = _flows.find(strategy);
    if (it != _flows.end()) {
        return it->second._costProfile;
    }
    return CostProfile{};
}

void FlowSubsystem::SetStrategyTradeMode(const String& strategy, TradeMode mode) {
    _flows[strategy]._tradeMode = mode;
    INFO("[FlowSubsystem] Strategy '{}' trade_mode set: {}", strategy, tradeModeName(mode));
}

TradeMode FlowSubsystem::GetStrategyTradeMode(const String& strategy) const {
    auto it = _flows.find(strategy);
    if (it != _flows.end()) {
        return it->second._tradeMode;
    }
    return TradeMode::Current;
}

MarginHoldingCost FlowSubsystem::AccrueLiveMarginHoldingCost(
    const String& strategy,
    const Map<symbol_t, double>& closePrices,
    const MarginConfig& marginCfg,
    time_t curDay) {
    auto* broker = _handle->GetBrokerSubSystem();
    if (!broker) return {};
    auto* ledger = broker->GetLedger();
    if (!ledger) return {};

    StrategyCreditState st = ledger->GetCreditState(strategy);
    const time_t prevDay = st._lastAccrualDay;
    MarginAccrualResult accrued = AccrueMarginHoldingCost(
        marginCfg, st, closePrices, curDay, st._lastAccrualDay);

    if (accrued._cost._total > 0.0) {
        ledger->UpdateAvailable(strategy, -accrued._cost._total);
    }
    if (st._lastAccrualDay != prevDay) {
        ledger->SetCreditAccrualDay(strategy, st._lastAccrualDay);
        broker->PersistLedger();
    }
    if (accrued._days > 0.0) {
        INFO("[FlowSubsystem] Strategy '{}' margin holding cost accrued: days={:.0f}, "
             "borrowedValue={:.2f}, lendingFee={:.2f}, financingInterest={:.2f}, total={:.2f}",
             strategy, accrued._days, accrued._cost._borrowedValue,
             accrued._cost._lendingFee, accrued._cost._financingInterest,
             accrued._cost._total);
    }
    return accrued._cost;
}

double FlowSubsystem::GetStrategyCommissionRate(const String& strategy) const {
    auto it = _flows.find(strategy);
    // 费率从档案派生；未配置费率时退回默认值（万0.9），与旧行为一致
    if (it != _flows.end() && it->second._costProfile.known()) {
        return it->second._costProfile.commissionRate();
    }
    return trading_cost::kDefaultCommissionRate;
}

void FlowSubsystem::Start() {
    auto strategySys = _handle->GetStrategySystem();
    for (auto& item : _flows) {
        auto name = item.first;
        auto symbols = strategySys->GetPools(name);
        Start(name, symbols);
    }
}

void FlowSubsystem::joinDailyWorkerAsync(StrategyFlowInfo& flow, const String& strategy) {
    std::unique_ptr<std::thread> worker;
    {
        std::lock_guard<std::mutex> lock(flow._flowMtx);
        worker = std::move(flow._dailyWorker);
    }
    if (worker && worker->joinable()) {
        // detached monitor：join 完成后自动 delete thread 对象
        // 注：std::async future 析构会阻塞至任务完成，无法实现真正非阻塞；
        // 若 _dailyWorker 线程卡死，monitor 线程会泄漏（极端场景，表明 worker 内部有 bug）
        auto* raw = worker.release();
        std::thread([raw, strategy]() {
            raw->join();
            INFO("[FlowSubsystem] dailyWorker joined and cleaned up for '{}'", strategy);
            delete raw;
        }).detach();
        INFO("[FlowSubsystem] dailyWorker async join pending for '{}'", strategy);
    }
}

void FlowSubsystem::joinDailyWorkerSync(StrategyFlowInfo& flow, const String& strategy) {
    std::unique_ptr<std::thread> worker;
    {
        std::lock_guard<std::mutex> lock(flow._flowMtx);
        worker = std::move(flow._dailyWorker);
    }
    if (worker && worker->joinable()) {
        INFO("[FlowSubsystem] dailyWorker sync join for '{}'", strategy);
        worker->join();
        INFO("[FlowSubsystem] dailyWorker joined for '{}'", strategy);
    }
}

void FlowSubsystem::Stop(const String& strategy) {
    auto it = _flows.find(strategy);
    if (it == _flows.end()) return;
    auto& flow = it->second;
    flow._running = false;
    if (flow._worker) {
        if (flow._worker->joinable()) flow._worker->join();
        delete flow._worker;
    }
    flow._worker = nullptr;

    // 同步等待日级执行线程结束（StartDaily 线程可能在 SendSummaryEmail/回调期间访问 flow 内对象）
    joinDailyWorkerSync(flow, strategy);

    // NotifyNodesDone 已由各 worker 线程内的 DoneGuard 在 context 析构前调用，
    // 此处不再调用——worker 退出后 DataContext 已销毁，裸指针悬空。

    // 停止该策略启动的 Exchange（通过引用计数保证多策略安全）
    auto* exchangeMgr = _handle->GetExchangeManager();
    if (exchangeMgr) {
        Set<contract_type> requiredSources = GetRequiredSources(strategy);
        // 先移除行情订阅，再停止 Exchange
        exchangeMgr->UnsubscribeSymbols(strategy, requiredSources);
        exchangeMgr->StopRequiredExchanges(requiredSources);
    }
}

void FlowSubsystem::Release() {
    for (auto& item : _flows) {
        if (item.second._worker) {
            item.second._running = false;
            if (item.second._worker->joinable()) item.second._worker->join();
            delete item.second._worker;
        }
        joinDailyWorkerSync(item.second, item.first);
        // NotifyNodesDone 已由各 worker 线程内的 DoneGuard 保证
        for (auto node: item.second._graph) {
            delete node;
        }
    }
    _flows.clear();
}

run_id_t FlowSubsystem::Start(const String& strategy, const Set<symbol_t>& symbols, double initialCapital) {
    Stop(strategy);

    // 日终策略（ManualTiming）不走 Realtime/Backtest，由日终管线 EnsureDailyReady → StartDaily 驱动
    if (HasManualExecuteNode(strategy)) {
        auto it = _flows.find(strategy);
        if (it != _flows.end()) {
            it->second._running = true;
        }
        INFO("[Start] Strategy '{}' has Manual ExecuteNode, skip StartRealtime — registered for daily execution", strategy);
        return 0;
    }

    RuningType mode = _handle->GetRunningMode();
    if (mode == RuningType::Backtest) {
        return StartBacktest(strategy, symbols, initialCapital);
    } else {
        return StartRealtime(strategy, symbols, initialCapital);
    }
}

run_id_t FlowSubsystem::StartBacktest(const String& strategy, const Set<symbol_t>& symbols, double initialCapital) {
    auto* exchange = dynamic_cast<HistorySimulationBase*>(_handle->GetExchangeManager()->GetExchangeByType(ExchangeType::EX_STOCK_HIST_SIM));
    if (!exchange) {
        WARN("Failed to get stock exchange for backtest");
        return 0;
    }

    run_id_t runId = exchange->createBacktestContext(strategy, symbols, initialCapital);

    auto& flow = _flows.at(strategy);
    flow._running = true;
    flow._backtestRunId = runId;

    flow._worker = new std::thread([strategy, runId, this]() {
        DataContext context(strategy, _handle);
        DoneGuard guard(this, strategy, _flows[strategy]._graph);
        context.setBacktestRunId(runId);

        auto& flow = _flows[strategy];
        // 获取回测上下文
        auto* exchange = dynamic_cast<HistorySimulationBase*>(_handle->GetExchangeManager()->GetExchangeByType(ExchangeType::EX_STOCK_HIST_SIM));
        BacktestContext* btContext = exchange ? exchange->getBacktestContext(runId) : nullptr;

        // 设置 warmup epochs 到 context：
        //   推断值（依赖链累积）与 context 里的交易起点偏移（backtest.start 对应的 bar 数）取 max。
        //   前者保证特征预热完成，后者保证不早于 backtest.start 交易。
        int warmupEpochs = _handle->GetStrategySystem()->GetWarmupEpochs(strategy);
        int tradingStartEpochs = btContext ? btContext->getWarmupEpochsHint() : 0;
        if (tradingStartEpochs > warmupEpochs) {
            warmupEpochs = tradingStartEpochs;
        }
        context.SetWarmupEpochs(warmupEpochs);

        if (warmupEpochs > 0) {
            INFO("[Backtest] Warmup period: {} epochs (inferred={}, tradingStart={})",
                 warmupEpochs, _handle->GetStrategySystem()->GetWarmupEpochs(strategy), tradingStartEpochs);
        }

        try {
            if (IsUseShareMemory(flow)) {
                context.EnableShareMemory(strategy);
            }
            for (auto node : flow._graph) {
                node->Prepare(strategy, context);
            }

            uint64_t epoch = 0;
            bool success = true;
            auto startTick = std::chrono::high_resolution_clock::now();
            // 硬件计数器必须在当前 worker 线程里打开（perf_event_open 绑定线程），
            // 打不开时降级为只做墙钟剖析，绝不影响回测
            [[maybe_unused]] PerfCppCounters* hw = nullptr;
            GRAPH_PERF(
                ResetGraphPerf(flow);
                context.EnablePerfProfile(true);
                context.ResetPerfStat();
                PerfCppCounters hwCounters;
                if (hwCounters.open()) {
                    hwCounters.start();
                    hw = &hwCounters;
                    INFO("[Perf] hardware counters enabled (cycles/instructions/cache-misses/branch-misses)");
                }
                else {
                    WARN("[Perf] hardware counters unavailable: {} — wall-clock only", hwCounters.error());
                }
            )
            // 使用 stepForward 推进回测时间
            while (flow._running && !Server::IsExit()) {
                context.SetEpoch(++epoch);

                // 推进回测时间
                GRAPH_PERF(
                    auto dataStart = std::chrono::steady_clock::now();
                )
                if (btContext && !exchange->stepForward(btContext)) {
                    // 数据用完
                    INFO("Backtest data finished for strategy {}", strategy);
                    break;
                }
                GRAPH_PERF(
                    double dataMs = ms_since(dataStart);
                    flow._perf.dataMs += dataMs;
                    flow._perf.epochDataMs.push_back((float)dataMs);

                    // 数据推进段的硬件计数：这次 read 关掉的是「上一轮最后一个节点 → 现在」
                    // 的区间，也就是 stepForward 本身
                    if (hw) {
                        PerfHwSnapshot hwSnap;
                        hw->read(hwSnap);
                        flow._perf.hwDataCycles += hwSnap.cycles;
                        flow._perf.hwDataInstructions += hwSnap.instructions;
                    }

                    auto graphStart = std::chrono::steady_clock::now();
                )
                bool ok = RunGraph(strategy, flow, context, hw);
                GRAPH_PERF(
                    double graphMs = ms_since(graphStart);
                    flow._perf.graphMs += graphMs;
                    flow._perf.epochGraphMs.push_back((float)graphMs);
                )
                if (!ok) {
                    success = false;
                    break;
                }
                GRAPH_PERF(
                    if (epoch % kGraphPerfLogInterval == 0) LogGraphPerf(strategy, flow, context, false);
                )
            }
            GRAPH_PERF(
                if (hw) hw->stop();
                LogGraphPerf(strategy, flow, context, true);
            )
            auto endTick = std::chrono::high_resolution_clock::now();
            auto duration = std::chrono::duration_cast<std::chrono::duration<double>>(endTick - startTick);
            if (success) {
                DumpLastBarInputs(btContext, epoch);
                if (btContext) DumpLastBarContext("backtest", context, flow._graph, btContext->getSymbols());
                // 统计指标（封装为独立函数）
                ExecuteNode* endNode = nullptr;
                for (auto node: flow._graph) {
                    auto n = dynamic_cast<ExecuteNode*>(node);
                    if (n) {
                        endNode = n;
                        break;
                    }
                }
                if (endNode) {
                    ComputeBacktestMetrics(strategy, flow, btContext, _handle->GetExchangeManager());
                }
                guard.dismiss();
                NotifyNodesDone(strategy, flow._graph);
            }

            // 回测结束后登出
            if (_handle->GetRunningMode() == RuningType::Backtest) {
                auto broker = _handle->GetExchangeManager()->GetExchangeByType(ExchangeType::EX_HX);
                broker->Logout();
            }

            auto info = fmt::format("backtest finish, cost {}s, {}ms/per datum", duration.count(), (epoch == 0? 0:duration.count()*1000.0/epoch));
            strategy_log(strategy, info);
        } catch (const std::invalid_argument& e) {
            WARN("invalid argument error: {}", e.what());
        } catch (const std::exception& e) {
            // 兜底:FormulaParser 等组件可能抛 std::runtime_error 等其他 std::exception,
            // 不接住会逃出 std::thread lambda 触发 std::terminate,导致整个服务进程崩溃。
            FATAL("[Backtest] strategy={} fatal error: {}", strategy, e.what());
        }

        // 清理回测上下文前，提取每日收益数据供 BackTestHandler 使用
        INFO("[Backtest] Extracting daily returns: snapshotCount={}, returnsSize={}",
             btContext ? btContext->dailySnapshotCount() : 0,
             btContext ? btContext->getDailyReturns().size() : 0);
        if (btContext && btContext->dailySnapshotCount() > 0 && btContext->getDailyReturns().size() > 0) {
            flow._returnDates = btContext->getReturnDates();
            flow._dailyReturns = btContext->getDailyReturns();
            INFO("[Backtest] Extracted {} daily returns to flow", flow._dailyReturns.size());
        } else {
            WARN("[Backtest] No daily returns to extract from context");
        }

        // 清理回测上下文
        if (exchange) {
            exchange->destroyBacktestContext(runId);
        }
        flow._running = false;
    });
    return runId;
}

/**
 * @brief 启动实盘策略（K-bar 聚合驱动）
 *
 * 流程：
 * 1. 订阅 NNG 原始行情
 * 2. 逐 tick 送入 KBarBuilder 聚合
 * 3. 当多标的 bar 对齐时，拉动策略图执行
 */
void FlowSubsystem::StartBacktestWithExchangeMgr(const String& strategy, run_id_t runId, ExchangeManager* exchangeMgr) {
    Stop(strategy);
    auto& flow = _flows.at(strategy);
    flow._running = true;
    flow._backtestRunId = runId;

    flow._worker = new std::thread([strategy, runId, this, exchangeMgr]() {
        DataContext context(strategy, _handle);
        DoneGuard guard(this, strategy, _flows[strategy]._graph);
        context.setBacktestRunId(runId);

        auto& flow = _flows[strategy];

        // 获取主 Exchange 的 BacktestContext（用于快照数据 + 交易起点偏移）
        auto* stockExch = dynamic_cast<HistorySimulationBase*>(
            exchangeMgr->GetExchangeByType(ExchangeType::EX_STOCK_HIST_SIM));
        BacktestContext* btContext = stockExch ? stockExch->getBacktestContext(runId) : nullptr;

        // 如果没有股票 Exchange，尝试 ETF
        if (!btContext) {
            auto* etfExch = dynamic_cast<HistorySimulationBase*>(
                exchangeMgr->GetExchangeByType(ExchangeType::EX_ETF_HIST_SIM));
            btContext = etfExch ? etfExch->getBacktestContext(runId) : nullptr;
        }

        // warmup 取「推断值」与「backtest.start 交易起点偏移」的 max（与 StartDaily 同口径）：
        //   推断值保证特征预热完成，偏移保证不早于 backtest.start 交易。
        //   只用推断值会让回测在 backtest.start 之前就下单，OOS 窗口被样本内持仓污染。
        int inferredWarmup = _handle->GetStrategySystem()->GetWarmupEpochs(strategy);
        int tradingStartEpochs = btContext ? btContext->getWarmupEpochsHint() : 0;
        int warmupEpochs = std::max(inferredWarmup, tradingStartEpochs);
        context.SetWarmupEpochs(warmupEpochs);

        if (warmupEpochs > 0) {
            INFO("[Backtest] Warmup period: {} epochs (inferred={}, tradingStart={})",
                 warmupEpochs, inferredWarmup, tradingStartEpochs);
        }

        try {
            if (IsUseShareMemory(flow)) {
                context.EnableShareMemory(strategy);
            }
            for (auto node : flow._graph) {
                node->Prepare(strategy, context);
            }

            bool success = true;
            auto startTick = std::chrono::high_resolution_clock::now();
            // 同 StartBacktest：计数器必须在当前 worker 线程内打开
            [[maybe_unused]] PerfCppCounters* hw = nullptr;
            GRAPH_PERF(
                ResetGraphPerf(flow);
                context.EnablePerfProfile(true);
                context.ResetPerfStat();
                PerfCppCounters hwCounters;
                if (hwCounters.open()) {
                    hwCounters.start();
                    hw = &hwCounters;
                    INFO("[Perf] hardware counters enabled (cycles/instructions/cache-misses/branch-misses)");
                }
                else {
                    WARN("[Perf] hardware counters unavailable: {} — wall-clock only", hwCounters.error());
                }
            )
            // 使用 exchangeMgr 协调多 Exchange stepForward
            while (flow._running || !Server::IsExit()) {
                flow._lastHeartbeat = context.Current();
                context.SetEpoch(++flow._epochCount);

                // 推进 Exchange 的回测时间
                GRAPH_PERF(
                    auto dataStart = std::chrono::steady_clock::now();
                )
                if (!exchangeMgr->StepAllHistoryExchanges(runId)) {
                    INFO("Backtest data finished for strategy {}, epoch={}", strategy, flow._epochCount);
                    break;
                }
                GRAPH_PERF(
                    double dataMs = ms_since(dataStart);
                    flow._perf.dataMs += dataMs;
                    flow._perf.epochDataMs.push_back((float)dataMs);

                    // 数据推进段的硬件计数（同 StartBacktest）
                    if (hw) {
                        PerfHwSnapshot hwSnap;
                        hw->read(hwSnap);
                        flow._perf.hwDataCycles += hwSnap.cycles;
                        flow._perf.hwDataInstructions += hwSnap.instructions;
                    }

                    auto graphStart = std::chrono::steady_clock::now();
                )
                bool ok = RunGraph(strategy, flow, context, hw);
                GRAPH_PERF(
                    double graphMs = ms_since(graphStart);
                    flow._perf.graphMs += graphMs;
                    flow._perf.epochGraphMs.push_back((float)graphMs);
                )
                if (!ok) {
                    INFO("RunGraph failed at epoch {}", flow._epochCount);
                    success = false;
                    break;
                }
                GRAPH_PERF(
                    if (flow._epochCount % kGraphPerfLogInterval == 0) LogGraphPerf(strategy, flow, context, false);
                )
            }
            GRAPH_PERF(
                if (hw) hw->stop();
                LogGraphPerf(strategy, flow, context, true);
            )
            auto endTick = std::chrono::high_resolution_clock::now();
            auto duration = std::chrono::duration_cast<std::chrono::duration<double>>(endTick - startTick);
            GRAPH_PERF(
                INFO("[Backtest] Loop exited: epochs={}, duration={:.3f}s, success={}", flow._epochCount, duration.count(), success);
            )
            if (success) {
                DumpLastBarInputs(btContext, flow._epochCount);
                if (btContext) DumpLastBarContext("backtest", context, flow._graph, btContext->getSymbols());
                // 统计指标（封装为独立函数）
                ExecuteNode* endNode = nullptr;
                for (auto node: flow._graph) {
                    auto n = dynamic_cast<ExecuteNode*>(node);
                    if (n) {
                        endNode = n;
                        break;
                    }
                }
                if (endNode) {
                    // ── 信号 / 计划 / 成交 三方对账 ──
                    // 单位统一为"腿"：一个配对开仓会写两条 signal、生成两个 plan item、
                    // 产生两笔成交。三者不等说明有信号在中途被丢弃 —— 这类问题过去只能
                    // 靠"少了一笔成交"反推，因为丢单分支全是 DEBUG_INFO（Release 下展开为空）。
                    // .signal 是目标方向（状态），按状态变化计数；反手（+1 ↔ -1）在
                    // two_bar 策略下拆成两笔委托。
                    int64_t nSignal = 0;
                    int64_t nPlanned = 0;
                    int64_t nFilled = 0;
                    if (btContext) {
                        auto* broker = _handle->GetBrokerSubSystem();
                        for (const auto& sym : btContext->getSymbols()) {
                            const String base = get_symbol(sym);

                            const String sigKey = base + ".signal";
                            if (context.exist(sigKey)) {
                                double prev = 0.0;
                                for (double v : context.get<Vector<double>>(sigKey)) {
                                    if (v != prev) {
                                        nSignal += (prev != 0.0 && v != 0.0) ? 2 : 1;
                                    }
                                    prev = v;
                                }
                            }

                            const String planKey = base + ".plan_action";
                            if (context.exist(planKey)) {
                                for (double v : context.get<Vector<double>>(planKey)) {
                                    if (v != 0.0) ++nPlanned;
                                }
                            }

                            if (broker) {
                                for (const auto& trans : broker->GetHistoryTrades(runId, sym)) {
                                    nFilled += static_cast<int64_t>(trans._deal._reports.size());
                                }
                            }
                        }
                    }
                    if (nSignal != nFilled) {
                        WARN("[Backtest] {} 信号/计划/成交不一致: signals={} planned={} filled={} "
                             "（差额 {} 条腿，查 [PortfolioNode]/[ExecuteNode] 的 dropped 日志）",
                             strategy, nSignal, nPlanned, nFilled, nSignal - nFilled);
                    } else {
                        INFO("[Backtest] {} 信号/计划/成交对账通过: signals={} planned={} filled={}",
                             strategy, nSignal, nPlanned, nFilled);
                    }

                    ComputeBacktestMetrics(strategy, flow, btContext, exchangeMgr);
                }
                guard.dismiss();
                NotifyNodesDone(strategy, flow._graph);
            }

            auto info = fmt::format("backtest finish, cost {}s, {:.2f}ms/per datum", duration.count(), (flow._epochCount == 0? 0:duration.count()*1000.0/flow._epochCount));
            strategy_log(strategy, info);
        } catch (const std::invalid_argument& e) {
            WARN("invalid argument error: {}", e.what());
        } catch (const std::exception& e) {
            // 兜底:FormulaParser 等组件可能抛 std::runtime_error 等其他 std::exception,
            // 不接住会逃出 std::thread lambda 触发 std::terminate,导致整个服务进程崩溃。
            FATAL("[Backtest] strategy={} fatal error: {}", strategy, e.what());
        }

        // 清理回测上下文前，提取每日收益数据
        if (btContext && btContext->dailySnapshotCount() > 0 && btContext->getDailyReturns().size() > 0) {
            flow._returnDates = btContext->getReturnDates();
            flow._dailyReturns = btContext->getDailyReturns();
            INFO("[Backtest] Extracted {} daily returns to flow", flow._dailyReturns.size());
        }

        // 清理回测上下文
        auto* exch = stockExch ? stockExch : dynamic_cast<HistorySimulationBase*>(
            exchangeMgr->GetExchangeByType(ExchangeType::EX_ETF_HIST_SIM));
        if (exch) {
            exch->destroyBacktestContext(runId);
        }

        // 停止该策略启动的 Exchange（通过引用计数保证多策略安全）
        Set<contract_type> requiredSources = GetRequiredSources(strategy);
        exchangeMgr->StopRequiredExchanges(requiredSources);

        flow._running = false;
    });
}

/**
 * @brief 计算回测指标和 MonteCarlo 模拟，结果写入 flow._collections 和 flow._mcPaths
 */
void FlowSubsystem::ComputeBacktestMetrics(
    const String& strategy,
    StrategyFlowInfo& flow,
    BacktestContext* btContext,
    ExchangeManager* exchangeMgr
) {
    Vector<double> portfolio_values;
    INFO("[Backtest][RSS] ComputeBacktestMetrics enter: {:.1f} MB", getProcessRSS());

    if (btContext && btContext->dailySnapshotCount() > 0) {
        portfolio_values = btContext->takePortfolioValues();
        INFO("[Backtest] Using BacktestContext snapshots: {} days", portfolio_values.size());
    }

    // 交易窗口截断：backtest.start 之前的 bar 只做特征预热；
    // 窗口前最后一根 bar 留作基准权益，窗口内第一天的收益率才不会丢。
    size_t windowBegin = 0;
    if (btContext) {
        const int warmupBars = btContext->getWarmupEpochsHint();
        if (warmupBars > 0) {
            windowBegin = static_cast<size_t>(warmupBars);
            if (windowBegin > portfolio_values.size()) {
                windowBegin = portfolio_values.size();
            }
        }
    }
    if (windowBegin > 0 && windowBegin <= portfolio_values.size()) {
        Vector<double> windowed;
        windowed.reserve(portfolio_values.size() - windowBegin + 1);
        windowed.push_back(portfolio_values[windowBegin - 1]);
        for (size_t i = windowBegin; i < portfolio_values.size(); ++i) {
            windowed.push_back(portfolio_values[i]);
        }
        portfolio_values.swap(windowed);
    }

    auto daily_returns = simple_daily_return(portfolio_values);
    std::vector<double> portfolio_values_std(portfolio_values.begin(), portfolio_values.end());
    double initial_capital = portfolio_values_std.empty() ? BACKTEST_INITIAL_CAPITAL : portfolio_values_std[0];
    auto total_return = simple_total_return(portfolio_values_std, initial_capital);
    flow._collections[StatisticIndicator::TotalReturn] = (float)total_return;

    if (btContext && btContext->dailySnapshotCount() > 0) {
        auto datesCopy = btContext->getDates();
        // 日期与 portfolio_values 用同一个窗口切点：windowed[j] ↔ datesCopy[dateBegin + j]
        // daily_returns[i] = windowed[i+1] / windowed[i] - 1，收益归属于 windowed[i+1] 那一根 bar，
        // 故日期从 windowed[1] 对应的下标（dateBegin + 1）开始取，长度与收益数严格相等。
        size_t dateBegin = windowBegin > 0 ? windowBegin - 1 : 0;
        const size_t dateStart = dateBegin + 1;
        Vector<time_t> windowedDates;
        if (dateStart < datesCopy.size()) {
            const size_t avail = std::min(daily_returns.size(), datesCopy.size() - dateStart);
            windowedDates.reserve(avail);
            for (size_t i = 0; i < avail; ++i) {
                windowedDates.push_back(datesCopy[dateStart + i]);
            }
        }
        // 日期与收益一一对应：长度取两者较小值，避免长度漂移
        const size_t alignedCount = std::min(daily_returns.size(), windowedDates.size());
        windowedDates.resize(alignedCount);
        Vector<double> alignedReturns(daily_returns.begin(), daily_returns.begin() + alignedCount);
        btContext->setDailyReturns(std::move(windowedDates), std::move(alignedReturns));
    }

    int count = static_cast<int>(daily_returns.size());
    auto annual_return = compute_annualized_return(total_return, count);
    flow._collections[StatisticIndicator::AnualReturn] = annual_return;
    double annual_vol = compute_annualized_volatility(daily_returns);
    flow._collections[StatisticIndicator::AnnualVol] = static_cast<float>(annual_vol);
    double risk_free_rate = 0.0;
    float sharp = compute_sharp_ratio(annual_return, annual_vol, risk_free_rate);
    flow._collections[StatisticIndicator::Sharp] = sharp;
    auto max_dd = max_drawdown_ratio(portfolio_values);
    flow._collections[StatisticIndicator::MaxDrawDown] = max_dd;
    flow._collections[StatisticIndicator::WinRate] = win_rate(daily_returns);
    flow._collections[StatisticIndicator::Calmar] = calmar_ratio(annual_return, max_dd);
    flow._collections[StatisticIndicator::R2] = static_cast<float>(compute_r_squared(portfolio_values_std));
    // 尾部风险指标
    std::vector<double> daily_returns_std(daily_returns.begin(), daily_returns.end());

    // === CUSUM 变点检测 + 自适应 VaR ===
    // 在回测中，CUSUMDetector 已经在 stepForward 中每日更新
    // 这里读取检测结果并计算自适应 VaR
    if (btContext) {
        const auto& cusum = btContext->getCUSUMDetector();

        // CUSUM 诊断指标
        flow._collections[StatisticIndicator::CUSUMChangePoints] =
            static_cast<float>(cusum.get_total_change_points());
        flow._collections[StatisticIndicator::CUSUMMaxDrift] =
            static_cast<float>(cusum.get_max_drift());
        flow._collections[StatisticIndicator::CUSUMLastChangeIndex] =
            static_cast<float>(cusum.get_last_change_index());

        // 自适应 VaR（基于 CUSUM 检测结果）
        flow._collections[StatisticIndicator::AdaptiveVaR] =
            compute_adaptive_var(daily_returns_std, cusum);

        // EWMA VaR（对比基准）
        flow._collections[StatisticIndicator::EWMA_VaR] =
            compute_ewma_var(daily_returns_std, 0.95);

        // 如果 CUSUM 检测到变点，输出诊断日志
        if (cusum.get_total_change_points() > 0) {
            INFO("[CUSUM] Detected {} change point(s), max_drift={:.4f}, last_change_index={}",
                 cusum.get_total_change_points(), cusum.get_max_drift(), cusum.get_last_change_index());
        }
    } else {
        // 无 BacktestContext 时的降级方案
        CUSUMDetector fallback_detector;
        auto cusum_result = fallback_detector.detect_batch(daily_returns_std);

        flow._collections[StatisticIndicator::CUSUMChangePoints] =
            static_cast<float>(cusum_result._total_change_points);
        flow._collections[StatisticIndicator::CUSUMMaxDrift] =
            static_cast<float>(cusum_result._max_drift);
        flow._collections[StatisticIndicator::CUSUMLastChangeIndex] =
            static_cast<float>(cusum_result._last_change_index);
        flow._collections[StatisticIndicator::AdaptiveVaR] =
            compute_adaptive_var(daily_returns_std, fallback_detector);
        flow._collections[StatisticIndicator::EWMA_VaR] =
            compute_ewma_var(daily_returns_std, 0.95);
    }

    // 保留传统 VaR/CVaR 用于对比
    flow._collections[StatisticIndicator::VaR] = compute_var(daily_returns_std, 0.95);
    flow._collections[StatisticIndicator::ES]  = compute_cvar(daily_returns_std, 0.95);

    // === 零成交自检 ===
    // 零成交 → 组合日收益恒为 0 → VAR/ES/EWMA/自适应 VaR/组合口径凸性 全是 0。
    // 这些 0 表示"没交易"而不是"没风险"，必须在指标层显式暴露，
    // 否则下游（前端、测试、日报）会把"零成交"误读成"零风险"。
    const size_t fillCount = btContext ? btContext->getFillCount() : 0;
    if (btContext) {
        flow._collections[StatisticIndicator::TradeCount] = static_cast<float>(fillCount);
        flow._collections[StatisticIndicator::ZeroTrade]  = fillCount == 0 ? 1.0f : 0.0f;
        if (fillCount == 0) {
            WARN("[Backtest] strategy='{}' 零成交：0 fills，{} 个组合收益点。"
                 " VAR/ES/EWMA/adaptive_var/var_convexity_portfolio 全部为 0 —— "
                 "这是「无交易」而非「无风险」，请检查资金分配（capital 是否真正落进账本）与信号触发。",
                 strategy, daily_returns_std.size());
        }
    }

    // === 凸性 VaR：组合口径 / 资产口径分别计算 ===
    // 两条序列口径不同，必须各算一次、各存一个字段，禁止跨序列比较：
    //   - 组合口径 daily_returns_std：与 VAR/ES/EWMA_VaR/adaptive_var 同源
    //   - 资产口径 cusum_returns    ：与 cusum_drift_ratio/excess_kurtosis 同源
    // 漂移与峰度统一取资产口径（CUSUM 在标的价格上运行），此处只切换收益序列。
    {
        const auto& cusum = btContext ? btContext->getCUSUMDetector()
                                       : CUSUMDetector{};
        std::vector<double> cusum_returns;
        if (btContext && !btContext->getCUSUMReturns().empty()) {
            const auto& cr = btContext->getCUSUMReturns();
            cusum_returns.assign(cr.begin(), cr.end());
        } else {
            cusum_returns = daily_returns_std;
        }

        // 资产口径
        const auto cv_asset = compute_convexity_var(cusum_returns, cusum);
        flow._collections[StatisticIndicator::VaRConvexityAsset] =
            static_cast<float>(cv_asset.var_convexity);
        flow._collections[StatisticIndicator::CUSUMDriftRatio] =
            static_cast<float>(cv_asset.drift_ratio);
        flow._collections[StatisticIndicator::ExcessKurtosis] =
            static_cast<float>(cv_asset.kurtosis);

        // 组合口径：与 VAR 完全同一条序列，恒有 var_convexity_portfolio >= VAR
        const auto cv_portfolio = compute_convexity_var(daily_returns_std, cusum);
        flow._collections[StatisticIndicator::VaRConvexityPortfolio] =
            static_cast<float>(cv_portfolio.var_convexity);
    }

    // 平均盈亏比（前端策略类型推断用）
    {
        double sumWin = 0.0, sumLoss = 0.0;
        int nWin = 0, nLoss = 0;
        for (double r : daily_returns_std) {
            if (r > 0) { sumWin += r; ++nWin; }
            else if (r < 0) { sumLoss += std::abs(r); ++nLoss; }
        }
        double avgWin = nWin > 0 ? sumWin / nWin : 0.0;
        double avgLoss = nLoss > 0 ? sumLoss / nLoss : 1e-10;
        flow._collections[StatisticIndicator::AvgWinLossRatio] =
            static_cast<float>(avgWin / avgLoss);
    }

    // MonteCarlo 分析
    if constexpr (kEnableMonteCarlo) {
        auto* stockExch = dynamic_cast<HistorySimulationBase*>(
            exchangeMgr->GetExchangeByType(ExchangeType::EX_STOCK_HIST_SIM));
        auto* exch = stockExch ? stockExch : dynamic_cast<HistorySimulationBase*>(
            exchangeMgr->GetExchangeByType(ExchangeType::EX_ETF_HIST_SIM));
        TradingMode trading_mode = exch ? exch->GetTradingMode() : TradingMode::T1;
        int bars_per_year = (trading_mode == TradingMode::T1) ? 252 : 60480;

        McSimConfig mcConfig;
        mcConfig.trading_mode = trading_mode;
        mcConfig.bars_per_year = bars_per_year;
        mcConfig.n_simulations = 20000;
        mcConfig.save_worst_paths_count = 10;   // 只保存 10 条最差路径
        mcConfig.save_best_paths_count = 10;    // 只保存 10 条最好路径

        MonteCarloSimulator mc;
        mc.Init(mcConfig);
        mc.FeedReturns(daily_returns_std);
        auto mcResult = mc.Run();

        flow._collections[StatisticIndicator::BootRuinProb50]       = mcResult.ruin_prob_high;
        flow._collections[StatisticIndicator::BootRuinProb30]       = mcResult.ruin_prob_low;
        flow._collections[StatisticIndicator::BootReturnP5]         = mcResult.return_p5;
        flow._collections[StatisticIndicator::BootReturnP50]        = mcResult.return_p50;
        flow._collections[StatisticIndicator::BootReturnP95]        = mcResult.return_p95;
        flow._collections[StatisticIndicator::BootMaxDDP50]         = mcResult.max_dd_p50;
        flow._collections[StatisticIndicator::BootMaxDDP95]         = mcResult.max_dd_p95;
        flow._collections[StatisticIndicator::BootMedianAnnualRet]  = mcResult.median_annual_ret;
        flow._collections[StatisticIndicator::BootTail1PctAvgDD]    = mcResult.tail_1pct_avg_dd;
        flow._collections[StatisticIndicator::BootMethod]           = static_cast<float>(mcResult.method);
        flow._collections[StatisticIndicator::BootBlockSize]        = static_cast<float>(mcResult.block_size);
        flow._collections[StatisticIndicator::BootAutocorrelation]  = mcResult.autocorrelation;
        flow._collections[StatisticIndicator::BootNSimulations]     = static_cast<float>(mcResult.n_simulations);
        flow._collections[StatisticIndicator::BootStressRuinProb50] = mcResult.stress_ruin_prob_high;
        flow._collections[StatisticIndicator::BootStressRuinProb30] = mcResult.stress_ruin_prob_low;
        flow._collections[StatisticIndicator::BootStressReturnP5]   = mcResult.stress_return_p5;
        flow._collections[StatisticIndicator::BootStressReturnP50]  = mcResult.stress_return_p50;
        flow._collections[StatisticIndicator::BootStressMaxDDP50]   = mcResult.stress_max_dd_p50;
        flow._collections[StatisticIndicator::BootLiqStressRuinProb50] = mcResult.liq_stress_ruin_prob_high;
        flow._collections[StatisticIndicator::BootLiqStressReturnP5]   = mcResult.liq_stress_return_p5;
        flow._collections[StatisticIndicator::BootLiqStressMaxDDP50]   = mcResult.liq_stress_max_dd_p50;
        flow._collections[StatisticIndicator::BootVolClusterStressRuinProb50] = mcResult.vol_cluster_stress_ruin_prob_high;
        flow._collections[StatisticIndicator::BootVolClusterStressReturnP5]   = mcResult.vol_cluster_stress_return_p5;
        flow._collections[StatisticIndicator::BootVolClusterStressMaxDDP50]   = mcResult.vol_cluster_stress_max_dd_p50;

        INFO("MonteCarlo Analysis:\n{}", mcResult.toString());
        INFO("[Backtest][RSS] after MonteCarlo: {:.1f} MB", getProcessRSS());

        auto& mcPaths = flow._mcPaths;
        for (const auto& p : mcResult.worst_paths) {
            FlowSubsystem::McPathDetail d;
            d.total_return = p.total_return;
            d.max_drawdown = p.max_drawdown;
            d.win_rate = p.win_rate;
            d.longest_win_streak = p.longest_win_streak;
            d.longest_loss_streak = p.longest_loss_streak;
            d.max_dd_bar_index = p.max_dd_bar_index;
            d.vol_ratio = p.vol_ratio;
            d.equity_curve.assign(p.equity_curve.begin(), p.equity_curve.end());
            mcPaths.worst_paths.push_back(d);
        }
        for (const auto& p : mcResult.best_paths) {
            FlowSubsystem::McPathDetail d;
            d.total_return = p.total_return;
            d.max_drawdown = p.max_drawdown;
            d.win_rate = p.win_rate;
            d.longest_win_streak = p.longest_win_streak;
            d.longest_loss_streak = p.longest_loss_streak;
            d.max_dd_bar_index = p.max_dd_bar_index;
            d.vol_ratio = p.vol_ratio;
            d.equity_curve.assign(p.equity_curve.begin(), p.equity_curve.end());
            mcPaths.best_paths.push_back(d);
        }
        auto convertPathDetail = [](const PathDetail& p) -> FlowSubsystem::McPathDetail {
            FlowSubsystem::McPathDetail d;
            d.total_return = p.total_return;
            d.max_drawdown = p.max_drawdown;
            d.win_rate = p.win_rate;
            d.longest_win_streak = p.longest_win_streak;
            d.longest_loss_streak = p.longest_loss_streak;
            d.max_dd_bar_index = p.max_dd_bar_index;
            d.vol_ratio = p.vol_ratio;
            d.equity_curve.assign(p.equity_curve.begin(), p.equity_curve.end());
            return d;
        };
        mcPaths.median_path = convertPathDetail(mcResult.median_path);
        mcPaths.p10_path = convertPathDetail(mcResult.p10_path);
        mcPaths.p90_path = convertPathDetail(mcResult.p90_path);
    }

    // 协方差诊断（多资产时）
    if (btContext && btContext->assetSnapshotCount() > 0) {
        const auto& symbols = btContext->getSymbols();
        int nAssets = static_cast<int>(symbols.size());
        if (nAssets > 1) {
            const auto& assetDates = btContext->getAssetSnapshotDates();
            const auto& assetValues = btContext->getAssetValues();
            int T = static_cast<int>(assetDates.size());

            INFO("[ComputeBacktestMetrics] Covariance: nAssets={}, T={}, assetValues.size()={}, assetSnapshotCount={}",
                 nAssets, T, assetValues.size(), btContext->assetSnapshotCount());

            if (T < 2 || assetValues.size() < static_cast<size_t>(T)) {
                WARN("[ComputeBacktestMetrics] Skipping covariance: insufficient data (T={}, assetValues.size()={})",
                     T, assetValues.size());
            } else {
                std::vector<std::vector<double>> assetReturns(nAssets);
                for (int j = 0; j < nAssets; j++) {
                    auto it = symbols.begin();
                    std::advance(it, j);
                    symbol_t sym = *it;
                    assetReturns[j].reserve(T - 1);

                    for (int i = 1; i < T; i++) {
                        double prevVal = assetValues[i - 1].count(sym) ? assetValues[i - 1].at(sym) : 0.0;
                        double currVal = assetValues[i].count(sym) ? assetValues[i].at(sym) : 0.0;
                        // 空头仓位的资产值为负（负债）。用 |prevVal| 做分母判定，
                        // 收益率符号自动正确：空头市值 -50 → -45（标的价格涨 10%）
                        // 得 (-45+50)/(-50) = -10%，即空头腿亏损 10%。
                        // 早前用 prevVal > 0 判定会把空头腿整段记 0，
                        // Monte Carlo 的波动估计因此丢掉空头腿的信息。
                        if (std::abs(prevVal) > 0.0) {
                            assetReturns[j].push_back((currVal - prevVal) / prevVal);
                        } else {
                            assetReturns[j].push_back(0.0);
                        }
                    }
                }

                INFO("[ComputeBacktestMetrics] Covariance: assetReturns[0].size()={}, computing...",
                     assetReturns[0].size());

                // 计算协方差和质量评估
                auto cov = compute_covariance(assetReturns);
            if (cov.n_assets > 1) {
                auto quality = evaluate_covariance_quality(cov);
                flow._collections[StatisticIndicator::CovConditionNumber] = static_cast<float>(quality.conditionNumber);
                flow._collections[StatisticIndicator::CovMinCorr] = static_cast<float>(cov.minCorrelation);
                flow._collections[StatisticIndicator::CovMaxCorr] = static_cast<float>(cov.maxCorrelation);
                flow._collections[StatisticIndicator::CovPositiveDefinite] = quality.isPositiveDefinite ? 1.0f : 0.0f;
                flow._collections[StatisticIndicator::CovObservations] = static_cast<float>(cov.n_observations);
                flow._collections[StatisticIndicator::CovNAzets] = static_cast<float>(cov.n_assets);
                flow._collections[StatisticIndicator::CovNearCollinear] = static_cast<float>(cov.nearCollinearPairs);
            }
            }
        }
    }

    // === 摩擦成本指标 ===
    const double totalFrictionCost = btContext ? btContext->getTotalFrictionCost() : 0.0;
    const double commissionCost = btContext ? btContext->getFrictionCost(CostKind::Commission) : 0.0;
    const double stampDutyCost  = btContext ? btContext->getFrictionCost(CostKind::StampDuty) : 0.0;
    const double slippageCost   = btContext ? btContext->getFrictionCost(CostKind::Slippage) : 0.0;

    const double frictionRatio = (initial_capital > 0.0) ? totalFrictionCost / initial_capital : 0.0;
    double dragCostToReturn = 0.0;
    if (std::abs(total_return) > 1e-6) {
        dragCostToReturn = frictionRatio / std::abs(total_return);
    }
    const double frictionPerTrade = (fillCount > 0)
        ? totalFrictionCost / static_cast<double>(fillCount) : 0.0;

    flow._collections[StatisticIndicator::FrictionTotal]      = static_cast<float>(totalFrictionCost);
    flow._collections[StatisticIndicator::FrictionCommission] = static_cast<float>(commissionCost);
    flow._collections[StatisticIndicator::FrictionStampDuty]  = static_cast<float>(stampDutyCost);
    flow._collections[StatisticIndicator::FrictionSlippage]   = static_cast<float>(slippageCost);
    flow._collections[StatisticIndicator::FrictionRatio]      = static_cast<float>(frictionRatio);
    flow._collections[StatisticIndicator::FrictionPerTrade]   = static_cast<float>(frictionPerTrade);
    flow._collections[StatisticIndicator::DragCostToReturn]    = static_cast<float>(dragCostToReturn);

    // === 两融持有成本指标 ===
    const double totalHoldingCost = btContext ? btContext->getTotalHoldingCost() : 0.0;
    const double holdingCostRatio = (initial_capital > 0.0) ? totalHoldingCost / initial_capital : 0.0;
    double holdingCostToReturn = 0.0;
    if (std::abs(total_return) > 1e-6) {
        holdingCostToReturn = holdingCostRatio / std::abs(total_return);
    }
    flow._collections[StatisticIndicator::HoldingCostTotal]    = static_cast<float>(totalHoldingCost);
    flow._collections[StatisticIndicator::HoldingCostRatio]    = static_cast<float>(holdingCostRatio);
    flow._collections[StatisticIndicator::HoldingCostToReturn] = static_cast<float>(holdingCostToReturn);
}

/**
 * @brief 启动实盘策略（K-bar 聚合驱动）
 *
 * 流程：
 * 1. 订阅 NNG 原始行情
 * 2. 逐 tick 送入 KBarBuilder 聚合
 * 3. 当多标的 bar 对齐时，拉动策略图执行
 */
run_id_t FlowSubsystem::StartRealtime(const String& strategy, const Set<symbol_t>& symbols, double initialCapital) {
    auto& flow = _flows.at(strategy);
    //if (flow._graph.size() == 0)
    //    return 0;

    flow._running = true;

    // 启动需要的 Exchange
    auto* exchangeMgr = _handle->GetExchangeManager();
    if (exchangeMgr) {
        Set<contract_type> requiredSources = GetRequiredSources(strategy);
        exchangeMgr->StartRequiredExchanges(requiredSources);
        // 将策略标的注入 Exchange（策略驱动行情订阅）
        exchangeMgr->SubscribeSymbols(strategy, requiredSources, symbols);
    }

    // 从 QuoteInputNode 配置中读取频率
    BarFreq freq = BarFreq::Day;
    for (auto* node : flow._graph) {
        if (auto* qn = dynamic_cast<QuoteInputNode*>(node)) {
            DataFrequencyType dft = qn->GetFreq();
            switch (dft) {
                case DataFrequencyType::Min1: freq = BarFreq::Min1; break;
                case DataFrequencyType::Min5: freq = BarFreq::Min5; break;
                default: freq = BarFreq::Day; break;
            }
            break;
        }
    }

    auto kbarBuilder = std::make_shared<KBarBuilder>(freq, 5);
    kbarBuilder->SetSymbols(symbols);
    flow._kbarBuilder = kbarBuilder;

    bool shadowMode = flow.isShadowMode;
    STRATEGY_INFO(strategy, "[Realtime] KBarBuilder: freq={}, symbols={}, tolerance=5s, shadow={}",
            KBarBuilder::FreqToString(freq), symbols.size(), shadowMode);

    flow._worker = new std::thread([strategy, symbols, kbarBuilder, shadowMode, this]() {
        // ★ 影子模式：临时设置全局运行模式（仅在当前 worker 线程生命周期内有效）
        RuningType originalMode = _handle->GetRunningMode();
        if (shadowMode) {
            _handle->SetRunningMode(RuningType::Shadow);
            STRATEGY_INFO(strategy, "[Realtime] Shadow mode activated");
        }

        DataContext context(strategy, _handle);

        // 设置 warmup epochs 到 context（与回测路径 222-224 行保持一致）
        // 实盘模式下若不设，IsInWarmup() 恒为 false，warmup 形同虚设，
        // SignalNode/PortfolioNode/ExecuteNode 在早期 epoch 会被错误地求值，
        // 此时 MA 等函数节点尚未填满数据，产出的"信号"毫无意义。
        int warmupEpochs = _handle->GetStrategySystem()->GetWarmupEpochs(strategy);
        context.SetWarmupEpochs(warmupEpochs);
        if (warmupEpochs > 0) {
            STRATEGY_INFO(strategy, "[Realtime] Warmup period: {} epochs", warmupEpochs);
        }

        auto& flow = _flows[strategy];
        DoneGuard guard(this, strategy, flow._graph);

        // 订阅原始行情
        nng_socket recvSock;
        if (!Subscribe(URI_RAW_QUOTE, recvSock)) {
            STRATEGY_WARN(strategy, "[Realtime] Failed to subscribe to raw quote channel");
            flow._running = false;
            return;
        }
        STRATEGY_INFO(strategy, "[Realtime] Subscribed to raw quote, watching symbols: {}",
            [&]() { String s; for (auto& sym : symbols) { if (!s.empty()) s += ","; s += get_symbol(sym); } return s; }());

        flow._lastHeartbeat = time(nullptr);
        try {
            // Prepare 阶段
            for (auto node : flow._graph) {
                node->Prepare(strategy, context);
            }

            Map<symbol_t, QuoteInfo> snapshot;
            uint64_t tickCount = 0, filteredCount = 0;

            while (flow._running && !Server::IsExit()) {
                // 阻塞读取 tick（Subscribe 默认 5s 超时）
                QuoteInfo tick;
                if (!ReadQuote(recvSock, tick)) continue;

                tickCount++;
                if (tickCount <= 3 || tickCount % 100 == 0) {
                    STRATEGY_INFO(strategy, "[Realtime] ReadQuote #{}: symbol={}, time={}", tickCount, get_symbol(tick._symbol), tick._time);
                }

                flow._lastHeartbeat = time(nullptr);
                // 只处理策略涉及的标的
                if (!symbols.count(tick._symbol)) {
                    if (++filteredCount <= 3) {
                        STRATEGY_WARN(strategy, "[Realtime] Symbol filtered: got={}, not in watch set", get_symbol(tick._symbol));
                    }
                    continue;
                }

                // 聚合 tick
                kbarBuilder->OnTick(tick);

                // // 拉动检查：是否有新的 bar 对齐快照
                if (!kbarBuilder->GetSnapshot(snapshot)) continue;

                // 将快照写入 context
                context.SetEpoch(++flow._epochCount);
                flow._lastEvoke = time(nullptr);
                for (auto& [symbol, quote] : snapshot) {
                    context.SetQuote(symbol, quote);
                }
                time_t barTime = snapshot.begin()->second._time;
                context.SetTime(barTime);

                // 执行策略图
                if (!RunGraph(strategy, flow, context)) {
                    STRATEGY_WARN(strategy, "[Realtime] RunGraph failed");
                    break;
                }
            }
        } catch (const std::invalid_argument& e) {
            STRATEGY_WARN(strategy, "invalid argument error: {}", e.what());
        } catch (const std::out_of_range& e) {
            // EMDNode / DataContext 在 partial bar epoch 上访问缺失 key 触发
            // 线程走下方 cleanup 路径优雅退出，不让 std::terminate 触发崩溃邮件
            STRATEGY_WARN(strategy, "[Realtime] out_of_range (partial data this epoch): {}", e.what());
        } catch (const std::exception& e) {
            // 兜底：捕获所有节点异常防止 std::terminate；线程走 cleanup 路径退出
            STRATEGY_ERROR(strategy, "[Realtime] unexpected exception: {}", e.what());
        }

        nng_close(recvSock);
        flow._running = false;

        // 停止该策略启动的 Exchange
        auto* exchMgr = _handle->GetExchangeManager();
        if (exchMgr) {
            Set<contract_type> requiredSources = GetRequiredSources(strategy);
            exchMgr->StopRequiredExchanges(requiredSources);
        }

        // ★ 恢复原始运行模式
        if (shadowMode) {
            _handle->SetRunningMode(originalMode);
            STRATEGY_INFO(strategy, "[Realtime] Shadow mode deactivated, restored to {}", (int)originalMode);
        }
    });

    return 0;  // 实盘无 runId
}

Set<contract_type> FlowSubsystem::GetRequiredSources(const String& strategy) const {
    Set<contract_type> sources;
    auto itr = _flows.find(strategy);
    if (itr == _flows.end()) {
        sources.insert(contract_type::stock);  // 默认
        return sources;
    }

    auto& flow = itr->second;
    for (auto* node : flow._graph) {
        auto* quoteNode = dynamic_cast<QuoteInputNode*>(node);
        if (quoteNode) {
            auto& s = quoteNode->GetSource();
            sources.insert(s.begin(), s.end());
        }
    }

    if (sources.empty()) {
        sources.insert(contract_type::stock);  // 默认
    }
    return sources;
}

bool FlowSubsystem::IsUseShareMemory(const StrategyFlowInfo& flow) {
    auto& graph = flow._graph;
    for (auto node: graph) {
        if (dynamic_cast<ScriptNode*>(node)) {
            return true;
        }
    }
    return false;
}

void FlowSubsystem::NotifyNodesDone(const String& strategy, const List<QNode*>& graph) {
    for (auto node : graph) {
        node->Done(strategy);
    }
}

bool FlowSubsystem::IsRunning(const String& strategy) const {
    auto itr = _flows.find(strategy);
    if (itr == _flows.end()) {
        return false;
    }
    const auto& flow = itr->second;
    // 日终策略（Manual ExecuteNode）由日终管线驱动，没有 worker 线程，
    // 运行状态只能取 _running——否则启动后仍被报成“已停止”
    if (!flow._worker)
        return flow._running.load();
    if (!flow._running.load()) {
        if (flow._worker && flow._worker->joinable()) {
            flow._worker->join();
            return false;
        }
    }
    return true;
}

List<String> FlowSubsystem::GetFlowNames() const {
    List<String> names;
    for (auto& [name, flow] : _flows) {
        names.push_back(name);
    }
    return names;
}

bool FlowSubsystem::HasManualExecuteNode(const String& strategy) const {
    auto it = _flows.find(strategy);
    if (it == _flows.end()) return false;
    for (auto* node : it->second._graph) {
        if (auto* exec = dynamic_cast<ExecuteNode*>(node)) {
            if (exec->GetExecType() == ExecuteType::Manual) return true;
        }
    }
    return false;
}

ExecuteType FlowSubsystem::GetExecType(const String& strategy) const {
    auto it = _flows.find(strategy);
    if (it == _flows.end()) return ExecuteType::Shadow;
    for (auto* node : it->second._graph) {
        if (auto* exec = dynamic_cast<ExecuteNode*>(node)) {
            return exec->GetExecType();
        }
    }
    return ExecuteType::Shadow;
}

uint64_t FlowSubsystem::GetEpochCount(const String& strategy) const {
    auto it = _flows.find(strategy);
    if (it == _flows.end()) return 0;
    return it->second._epochCount;
}

time_t FlowSubsystem::GetLastHeartbeat(const String& strategy) const {
    auto it = _flows.find(strategy);
    if (it == _flows.end()) return 0;
    return it->second._lastHeartbeat;
}

time_t FlowSubsystem::GetLastEvoke(const String& strategy) const {
    auto it = _flows.find(strategy);
    if (it == _flows.end()) return 0;
    return it->second._lastEvoke;
}

Set<symbol_t> FlowSubsystem::GetPools(const String& strategy) {
    auto& flow = _flows[strategy];
    Set<symbol_t> allSymbols;
    
    // 从所有 QuoteInputNode 收集标的（数据源是标的的单一真实来源）
    for (auto& node: flow._graph) {
        if (auto* quoteNode = dynamic_cast<QuoteInputNode*>(node)) {
            const auto& symbols = quoteNode->GetSymbols();
            allSymbols.insert(symbols.begin(), symbols.end());
        }
    }
    
    return allSymbols;
}

FlowSubsystem::BacktestDailyReturns FlowSubsystem::GetBacktestDailyReturns(const String& strategy) const {
    auto it = _flows.find(strategy);
    if (it == _flows.end()) {
        return {};
    }
    return { it->second._returnDates, it->second._dailyReturns };
}

Vector<ProtectionNode::ProtectionEvent> FlowSubsystem::GetProtectionEvents(const String& strategy) const {
    auto it = _flows.find(strategy);
    if (it == _flows.end()) {
        return {};
    }
    for (auto* node : it->second._graph) {
        if (auto* prot = dynamic_cast<ProtectionNode*>(node)) {
            return prot->GetProtectionEvents();
        }
    }
    return {};
}

FlowSubsystem::BacktestMcPaths FlowSubsystem::GetBacktestMcPaths(const String& strategy) const {
    auto it = _flows.find(strategy);
    if (it == _flows.end()) {
        return {};
    }
    return it->second._mcPaths;
}

GRAPH_PERF(
void FlowSubsystem::ResetGraphPerf(StrategyFlowInfo& flow) {
    flow._perf.epochs = 0;
    flow._perf.graphMs = 0;
    flow._perf.dataMs = 0;
    flow._perf.hwDataCycles = 0;
    flow._perf.hwDataInstructions = 0;
    flow._perf.epochGraphMs.clear();
    flow._perf.epochDataMs.clear();
    flow._perf.nodes.clear();
}

void FlowSubsystem::LogGraphPerf(const String& strategy, const StrategyFlowInfo& flow, DataContext& context, bool final) const {
    const auto& perf = flow._perf;
    if (perf.nodes.empty()) return;

    const auto& ctxPerf = context.GetPerfStat();
    double ctxMs = ctxPerf.totalMs();

    // 按累计耗时降序，瓶颈节点排最前
    Vector<Pair<uint32_t, const StrategyFlowInfo::NodePerfStat*>> ranked;
    ranked.reserve(perf.nodes.size());
    for (const auto& [id, stat] : perf.nodes) {
        ranked.emplace_back(id, &stat);
    }
    std::sort(ranked.begin(), ranked.end(),
              [](const auto& a, const auto& b) { return a.second->totalMs > b.second->totalMs; });

    double nodesMs = 0;
    for (const auto& [id, stat] : ranked) nodesMs += stat->totalMs;

    double avgGraphMs = perf.epochs ? perf.graphMs / perf.epochs : 0.0;

    if (!final) {
        // 运行中快照：只报 top3 + context 占比，避免长回测日志刷屏
        String top;
        for (size_t i = 0; i < ranked.size() && i < 3; ++i) {
            const auto& [id, stat] = ranked[i];
            double share = nodesMs > 0 ? stat->totalMs * 100.0 / nodesMs : 0.0;
            top += fmt::format("{}{}(id={}) {:.1f}% {:.2f}s", i ? ", " : "", stat->type, id, share, stat->totalMs / 1000.0);
        }
        INFO("[Perf] strategy={} epoch={} avg={:.2f}ms/epoch, nodes={:.2f}s, data={:.2f}s, ctx={:.2f}s({:.0f}%) | top: {}",
             strategy, perf.epochs, avgGraphMs, nodesMs / 1000.0, perf.dataMs / 1000.0,
             ctxMs / 1000.0, perf.graphMs > 0 ? ctxMs * 100.0 / perf.graphMs : 0.0, top);
        return;
    }

    // 回测结束总结：整段日志一次性输出，避免多策略并行回测时行间交错
    String msg = fmt::format("[Perf] ===== strategy graph profile: {} =====", strategy);
    msg += fmt::format("\n[Perf] epochs={} graph_total={:.3f}s (avg {:.2f}ms/epoch) nodes_total={:.3f}s data_total={:.3f}s",
                       perf.epochs, perf.graphMs / 1000.0, avgGraphMs, nodesMs / 1000.0, perf.dataMs / 1000.0);
    for (size_t i = 0; i < ranked.size(); ++i) {
        const auto& [id, stat] = ranked[i];
        double share = nodesMs > 0 ? stat->totalMs * 100.0 / nodesMs : 0.0;
        msg += fmt::format("\n[Perf]   #{} {} id={} calls={} total={:.3f}s avg={:.3f}ms max={:.3f}ms share={:.1f}%",
                           i + 1, stat->type, id, stat->calls, stat->totalMs / 1000.0,
                           stat->calls ? stat->totalMs / stat->calls : 0.0, stat->maxMs, share);
        // 硬件计数器可用时补微架构指标：IPC 低 = 访存/分支受限，cmiss 高 = 吃内存带宽
        if (stat->hwCycles > 0) {
            const double ipc = stat->hwInstructions / stat->hwCycles;
            const double cmiss = stat->hwInstructions > 0
                ? stat->hwCacheMisses * 1000.0 / stat->hwInstructions : 0.0;
            const double bmiss = stat->hwInstructions > 0
                ? stat->hwBranchMisses * 1000.0 / stat->hwInstructions : 0.0;
            msg += fmt::format(" ipc={:.2f} cmiss/ki={:.2f} bmiss/ki={:.2f} cycles={:.3f}G",
                               ipc, cmiss, bmiss, stat->hwCycles / 1e9);
        }
    }
    // graph_overhead = RunGraph 总耗时 - 各节点累计，反映图内的调度开销；
    // data_advance 是回测数据推进（stepForward）耗时，用于判断瓶颈在策略图还是数据侧
    double overheadMs = perf.graphMs - nodesMs;
    msg += fmt::format("\n[Perf] graph_overhead={:.3f}s ({:.3f}ms/epoch), data_advance={:.3f}s ({:.3f}ms/epoch)",
                       overheadMs / 1000.0, perf.epochs ? overheadMs / perf.epochs : 0.0,
                       perf.dataMs / 1000.0, perf.epochs ? perf.dataMs / perf.epochs : 0.0);

    // ── 硬件计数器汇总：判断数据推进段和图调度段的微架构特征 ──
    if (perf.hwDataCycles > 0) {
        msg += fmt::format("\n[Perf] hw: data_advance cycles={:.3f}G ipc={:.2f}",
                           perf.hwDataCycles / 1e9,
                           perf.hwDataCycles > 0 ? perf.hwDataInstructions / perf.hwDataCycles : 0.0);
    }

    // ── DataContext 原语开销：辨别节点的耗时是"算得慢"还是"取值慢" ──
    // share_of_graph 是 context 累计耗时占 RunGraph 的比例；注意节点的 Process 内调用会同时
    // 计入节点 total 与该桶，两者是"包含"关系而非并列，不要相加。
    //
    // total 含插桩自身读时钟的成本，net 是扣掉之后的值，overhead 就是插桩污染。
    // overhead 占比过高（>20%）说明这一轮 ctx 数字不可信，要么降采样要么分轮测。
    msg += "\n[Perf] ── DataContext ──";
    const double ctxOverMs = ctxPerf.overheadMs();
    const double ctxNetMs = ctxPerf.netMs();
    msg += fmt::format("\n[Perf] ops={} total={:.3f}s net={:.3f}s overhead={:.3f}s({:.1f}%) avg={:.3f}us/op net_share_of_graph={:.1f}% keys={} bytes={:.2f}MB",
                       ctxPerf.ops(), ctxMs / 1000.0, ctxNetMs / 1000.0, ctxOverMs / 1000.0,
                       ctxMs > 0 ? ctxOverMs * 100.0 / ctxMs : 0.0,
                       ctxPerf.ops() ? ctxNetMs * 1000.0 / ctxPerf.ops() : 0.0,
                       perf.graphMs > 0 ? ctxNetMs * 100.0 / perf.graphMs : 0.0,
                       ctxPerf.keys, ctxPerf.bytes / 1048576.0);
    auto bucketLine = [](const char* name, const DataContext::PerfCounter& c) {
        return fmt::format("\n[Perf]   {} calls={} total={:.3f}s net={:.3f}s avg={:.3f}us max={:.3f}ms",
                           name, c.calls, c.totalMs / 1000.0, c.netMs() / 1000.0,
                           c.calls ? c.netMs() * 1000.0 / c.calls : 0.0, c.maxMs);
    };
    msg += bucketLine("get  ", ctxPerf.get);
    msg += bucketLine("set  ", ctxPerf.set);
    msg += bucketLine("add  ", ctxPerf.add);
    msg += bucketLine("exist", ctxPerf.exist);

    // ── 未命中：以前完全不可见 ──
    // _outputs.at() 抛 std::out_of_range 把控制流打断，miss 既不计时也不计数。
    // 实时路径上 partial bar epoch 访问未就绪 key 是常态，异常展开比一次正常 get
    // 贵几个数量级 —— 这个数字高就该把调用方改成先 exist() 再 get()。
    if (ctxPerf.getMiss > 0 || ctxPerf.getBadType > 0) {
        msg += fmt::format("\n[Perf]   miss: key_absent={} type_mismatch={} rate={:.1f}% of gets",
                           ctxPerf.getMiss, ctxPerf.getBadType,
                           ctxPerf.get.calls ? ctxPerf.getMiss * 100.0 / ctxPerf.get.calls : 0.0);
        if (!ctxPerf.missKeys.empty()) {
            Vector<Pair<String, uint64_t>> missRanked(ctxPerf.missKeys.begin(), ctxPerf.missKeys.end());
            std::sort(missRanked.begin(), missRanked.end(),
                      [](const auto& a, const auto& b) { return a.second > b.second; });
            String line;
            for (size_t i = 0; i < missRanked.size() && i < 5; ++i) {
                line += fmt::format("{}{}({})", i ? " " : "", missRanked[i].first, missRanked[i].second);
            }
            msg += fmt::format("\n[Perf]   miss keys: {}", line);
        }
    }

    // ── 写热点：set/add 按 key 的调用次数 ──
    // 写路径是 context 开销的主要来源（读一次几十纳秒，写一次几微秒），
    // 这个列表回答"是谁在反复写"。
    if (!ctxPerf.keyWrites.empty()) {
        Vector<Pair<String, uint64_t>> writeRanked(ctxPerf.keyWrites.begin(), ctxPerf.keyWrites.end());
        std::sort(writeRanked.begin(), writeRanked.end(),
                  [](const auto& a, const auto& b) { return a.second > b.second; });
        String line;
        for (size_t i = 0; i < writeRanked.size() && i < 5; ++i) {
            line += fmt::format("{}{}({})", i ? " " : "", writeRanked[i].first, writeRanked[i].second);
        }
        msg += fmt::format("\n[Perf]   top writes: {}", line);
    }

    // ── 最大的序列：定位 O(n²) 的元凶 ──
    // 每 epoch append 的 Vector<double> 随 epoch 线性增长，扩容拷贝摊还 O(n)。
    // 只看总 bytes 不知道是哪个 key 在膨胀，这个列表直接回答。
    auto largest = context.TopKeysBySize(5);
    if (!largest.empty()) {
        String line;
        for (size_t i = 0; i < largest.size(); ++i) {
            line += fmt::format("{}{}({:.2f}MB)", i ? " " : "", largest[i].first,
                                largest[i].second / 1048576.0);
        }
        msg += fmt::format("\n[Perf]   largest series: {}", line);
    }

    // ── 逐 epoch 分布：drift >> 1 说明成本随序列长度增长（O(n²) 症状），<< 1 说明前置开销大 ──
    msg += "\n[Perf] ── per-epoch ──";
    msg += fmt::format("\n[Perf]   graph p50={:.3f}ms p95={:.3f}ms max={:.3f}ms drift={:.2f}x",
                       epoch_percentile(perf.epochGraphMs, 0.50), epoch_percentile(perf.epochGraphMs, 0.95),
                       epoch_max(perf.epochGraphMs), epoch_drift(perf.epochGraphMs));
    msg += fmt::format("\n[Perf]   data  p50={:.3f}ms p95={:.3f}ms max={:.3f}ms drift={:.2f}x",
                       epoch_percentile(perf.epochDataMs, 0.50), epoch_percentile(perf.epochDataMs, 0.95),
                       epoch_max(perf.epochDataMs), epoch_drift(perf.epochDataMs));
    INFO("{}", msg);
}
)

bool FlowSubsystem::RunGraph(const String& strategy, const StrategyFlowInfo& flow, DataContext& context,
                             PerfCppCounters* hw) {
    bool shouldSkipEpoch = false;

    // 回测模式下，预热期内跳过 Signal、Execution、Portfolio 节点
    bool inWarmup = context.IsInWarmup();
    auto epch = context.GetEpoch();
    GRAPH_PERF(flow._perf.epochs++;)
    // 硬件计数器可用时按节点采集 cycles / instructions / cache-misses / branch-misses。
    // read() 拿到的是「自上次读以来」的增量，所以每个节点读一次即可归因到节点。
    const bool hwOn = hw != nullptr && hw->available();
    // 根据策略图生成信号
    for (auto node: flow._graph) {
        String nodeType = "unknown";
        if (dynamic_cast<QuoteInputNode*>(node)) nodeType = "QuoteInputNode";
        else if (dynamic_cast<SignalNodeBase*>(node)) nodeType = "SignalNodeBase";
        else if (dynamic_cast<PortfolioNode*>(node)) nodeType = "PortfolioNode";
        else if (dynamic_cast<ExecuteNode*>(node)) nodeType = "ExecuteNode";
        else if (dynamic_cast<FunctionNode*>(node)) nodeType = "FunctionNode";
        else if (dynamic_cast<DebugNode*>(node)) nodeType = "DebugNode";
        else nodeType = typeid(*node).name();

        // 跳过预热期的信号、执行和投资组合节点
        // 信号节点按基类 SignalNodeBase 判定：PairNode 继承的是 SignalNodeBase 而非
        // SignalNode，用 SignalNode 判定会漏掉它 —— 预热期 PairNode 照样执行，
        // 而它的输出序列没有 warmup 占位符，signal/strength 会与时间序列错位。
        if (inWarmup) {
            if (dynamic_cast<SignalNodeBase*>(node) ||
                dynamic_cast<ExecuteNode*>(node) ||
                dynamic_cast<PortfolioNode*>(node)) {
                if (epch % 50 == 0) {
                    DEBUG_INFO("[RunGraph] Epoch {} warmup: skip {} (id={}, type={})",
                        epch, node->id(), node->id(), nodeType);
                }
                continue;
            }
        }

        GRAPH_PERF(
            auto nodeStart = std::chrono::steady_clock::now();
        )
        auto result = node->Process(strategy, context);
        GRAPH_PERF(
            double nodeMs = ms_since(nodeStart);
            // 累计节点耗时，供回测结束后的瓶颈分析（mutable：RunGraph 持 const flow 引用）
            auto& perfStat = flow._perf.nodes[node->id()];
            perfStat.type = nodeType;
            perfStat.calls++;
            perfStat.totalMs += nodeMs;
            if (nodeMs > perfStat.maxMs) perfStat.maxMs = nodeMs;
            // 硬件计数器：本次读数 = 自上次读以来的增量 ≈ 本节点的执行成本
            if (hwOn) {
                PerfHwSnapshot hwSnap;
                hw->read(hwSnap);
                perfStat.hwCycles += hwSnap.cycles;
                perfStat.hwInstructions += hwSnap.instructions;
                perfStat.hwCacheMisses += hwSnap.cacheMisses;
                perfStat.hwBranchMisses += hwSnap.branchMisses;
                if (hwSnap.cycles > perfStat.hwMaxCycles) perfStat.hwMaxCycles = hwSnap.cycles;
            }
            if (epch % 200 == 0) {
                DEBUG_INFO("[RunGraph] Epoch {} node id={} ({}) returned {} in {:.3f}ms",
                        epch, node->id(), nodeType, (int)result, nodeMs);
            }
        )

        switch (result) {
            case NodeProcessResult::Success:
                // 继续下一个节点
                break;

            case NodeProcessResult::Skip:
                // 时间不对齐等场景，跳过本轮
                shouldSkipEpoch = true;
                WARN("[RunGraph] Epoch {} node id={} ({}) returned Skip → epoch skipped, remaining nodes NOT executed",
                    epch, node->id(), nodeType);
                break;

            case NodeProcessResult::Finished:
                // 回测模式下，QuoteInputNode 数据正常结束
                if (_handle->GetRunningMode() == RuningType::Backtest) {
                    if (dynamic_cast<QuoteInputNode*>(node)) {
                        INFO("{} data finished, backtest completed normally", node->id());
                        context.SetEpoch(0);
                        return true;
                    }
                }
                // 其他情况视为错误
                INFO("{} process finished unexpectedly", node->id());
                return false;

            case NodeProcessResult::Error: {
                String errMsg = fmt::format("Node id={} ({}) failed at epoch {}",
                                            node->id(), nodeType, context.GetEpoch());
                FATAL("[RunGraph] {}", errMsg);
                flow._lastError = errMsg;
                return false;
            }
        }

        // 如果标记为跳过，提前终止后续节点执行
        if (shouldSkipEpoch) break;
    }

    if (shouldSkipEpoch) {
        return true;  // 返回 true 继续运行，但不执行风控
    }
    
    // 仅在本轮未跳过时执行风控检查
    auto risk = _handle->GetRiskSubSystem();
    if (risk) {
        //risk->Metric(context);
    }
    return true;
}

void FlowSubsystem::RegistIndicator(const String& strategy) {
    auto broker = _handle->GetBrokerSubSystem();
    broker->CleanAllIndicators(strategy);
    broker->RegistIndicator(strategy, StatisticIndicator::VaR);
    broker->RegistIndicator(strategy, StatisticIndicator::Sharp);
}

bool FlowSubsystem::IsNearClose(symbol_t symb) {
    auto current = Now();
    auto final_time = *_stock_working_range.rbegin();
    if (current == final_time && final_time.near_end(current)) {
        INFO("force buy because near trade end.");
        return true;
    }
    return false;
}

const Map<StatisticIndicator, std::variant<float, List<float>>>& FlowSubsystem::GetCollection(const String& strategy) const {
    auto itr = _flows.find(strategy);
    if (itr == _flows.end()) {
        WARN("strategy {} not exist", strategy);
    }
    // 等待对应线程完成
    auto& flow = itr->second;
    if (flow._worker && flow._worker->joinable()) {
        flow._worker->join();
    }
    return flow._collections;
}

// void FlowSubsystem::Create(const String& strategy, SignalGeneratorType type, const nlohmann::json& params) {
//     if (_flows.count(strategy)) {
//         return;
//     }
//     // 默认为模拟盘
//     auto& pipeline = _flows[strategy];
//     switch (type) {
//     case SignalGeneratorType::XGBoost:
//         // pipeline._agent = new XGBoostAgent(params, "");
//     break;
//     default:
//     break;
//     }
// }

bool FlowSubsystem::RunTrainingCollect(
    const String& strategy,
    const List<QNode*>& upstreamGraph,
    const Set<contract_type>& requiredSources,
    const Set<symbol_t>& symbols,
    double initialCapital,
    Map<String, Vector<double>>& outCollected,
    Vector<String>& outDates,
    std::function<void(uint64_t epoch, uint64_t totalBars)> onProgress,
    const String& startDate,
    const String& endDate
) {
    auto* exchangeMgr = _handle->GetExchangeManager();
    if (!exchangeMgr) {
        WARN("[TrainingCollect] ExchangeManager is null");
        return false;
    }

    auto* exchange = dynamic_cast<HistorySimulationBase*>(
        exchangeMgr->GetExchangeByType(ExchangeType::EX_STOCK_HIST_SIM));
    if (!exchange) {
        WARN("[TrainingCollect] No stock backtest exchange available");
        return false;
    }
    INFO("[TrainingCollect] Creating backtest context: strategy='{}', symbols={}", strategy, symbols.size());
    // 训练集收集跑的是自己的数据窗（startDate/endDate 是加载范围），
    // 不继承 exchange 上残留的 backtest.start/end
    run_id_t runId = exchange->createBacktestContext(strategy, symbols, initialCapital, startDate, endDate,
                                                      /*forceReload=*/false, /*inheritTimeRange=*/false);
    if (runId == 0) {
        WARN("[TrainingCollect] Failed to create backtest context");
        return false;
    }
    INFO("[TrainingCollect] Backtest context created: runId={}", runId);

    bool success = false;
    std::thread worker([strategy, runId, &upstreamGraph, this, exchange, &outCollected, &outDates, &success, onProgress]() {
        DataContext context(strategy, _handle);
        context.setBacktestRunId(runId);

        auto* btContext = exchange->getBacktestContext(runId);
        if (!btContext) {
            WARN("[TrainingCollect] btContext is null");
            return;
        }

        try {
            INFO("[TrainingCollect] Prepare: {} nodes", upstreamGraph.size());
            for (auto node : upstreamGraph) {
                node->Prepare(strategy, context);
            }
            INFO("[TrainingCollect] Prepare done, starting epoch loop");

            uint64_t epoch = 0;
            bool running = true;
            // 估算总 bar 数（取第一个 symbol 的数据长度作为参考）
            uint64_t totalBars = btContext ? btContext->getTotalBars() : 0;
            while (running && !Server::IsExit()) {
                if (!exchange->stepForward(btContext)) {
                    INFO("[TrainingCollect] Data finished at epoch {}", epoch);
                    break;
                }
                context.SetEpoch(++epoch);
                bool skipLoop = false;
                for (auto node : upstreamGraph) {
                    auto result = node->Process(strategy, context);
                    switch (result) {
                    case NodeProcessResult::Finished:
                        INFO("[TrainingCollect] Node {} returned Finished at epoch {}", node->id(), epoch);
                        running = false;
                        skipLoop = true;
                        break;
                    case NodeProcessResult::Error:
                        WARN("[TrainingCollect] Node {} error at epoch {}", node->id(), epoch);
                        running = false;
                        skipLoop = true;
                        break;
                    case NodeProcessResult::Skip:
                        skipLoop = true;
                        break;
                    default:
                    break;
                    }
                    if (skipLoop) break;
                }
                // 每 50 个 epoch 回调一次进度（避免锁开销）
                if (onProgress && epoch % 50 == 0) {
                    onProgress(epoch, totalBars);
                }
                if (epoch % 500 == 0) {
                    INFO("[TrainingCollect] ... epoch {} running", epoch);
                }
            }
            // 最终进度回调
            if (onProgress) {
                onProgress(epoch, totalBars);
            }

            context.CollectNumericOutputs(outCollected);
            // 收集日期序列（time_t → String）
            if (btContext) {
                const auto& timestamps = btContext->getDates();
                outDates.clear();
                outDates.reserve(timestamps.size());
                for (auto ts : timestamps) {
                    outDates.push_back(ToString(static_cast<time_t>(ts), "%Y-%m-%d"));
                }
            }
            INFO("[TrainingCollect] Collected {} numeric outputs, {} dates ({} epochs)",
                 outCollected.size(), outDates.size(), epoch);
            success = !outCollected.empty();
        } catch (const std::exception& e) {
            WARN("[TrainingCollect] Exception: {}", e.what());
        }

        NotifyNodesDone(strategy, upstreamGraph);
        exchange->destroyBacktestContext(runId);
    });
    worker.join();

    return success;
}

// ═══════════════════════════════════════════════════════════
//  日级策略执行（异步模式，方案A：完整回测到最新）
// ═══════════════════════════════════════════════════════════

void FlowSubsystem::StartDaily(const String& strategy, const Set<symbol_t>& symbols,
                                std::function<void(const DecisionSet&)> onComplete,
                                const String& simDate,
                                bool forceReload) {
    // 异步执行，不阻塞调用线程；线程句柄保存到 flow，Stop/ClearFlow 时 join，
    // 避免线程执行期间 flow 内对象（ExecuteNode/ManualTiming 被并发释放导致悬空崩溃
    auto it = _flows.find(strategy);
    if (it == _flows.end()) {
        WARN("[StartDaily] Strategy not found: {}", strategy);
        return;
    }
    auto& flow = it->second;
    // 同一策略的日终回放必须串行。
    // 两次回放驱动的是同一个 flow._graph（长生命周期），ManualTiming 的
    // _positions / _positionSnapshots / _decisions 是无锁成员：先前那轮还在
    // push 快照，本轮结尾的 ClearRun() 就会把它清掉，两次持仓序列互相污染
    // （实测同一窗口 Day1 写 31 条、Day2 写 63 条就是这么来的）。
    // 同步 join 只阻塞发起线程（MarkSymbolReady 起的 detached 线程），
    // 不阻塞 HTTP 请求线程。
    joinDailyWorkerSync(flow, strategy);
    // Stop() 可能在 detach 线程调度期间被调用，检查 _running 避免创建孤儿线程
    if (!flow._running) {
        WARN("[StartDaily] Strategy '{}' stopped before StartDaily, skipping", strategy);
        if (onComplete) {
            onComplete(DecisionSetBuilder::Error(strategy, simDate, "strategy stopped before StartDaily"));
        }
        return;
    }
    {
        std::lock_guard<std::mutex> lock(flow._flowMtx);
        // 双重检查：持锁后再验 _running，防止与 Stop() 交叉
        if (!flow._running) {
            WARN("[StartDaily] Strategy '{}' stopped during lock, skipping", strategy);
            if (onComplete) {
                onComplete(DecisionSetBuilder::Error(strategy, simDate, "strategy stopped during StartDaily lock"));
            }
            return;
        }
        flow._dailyWorker = std::make_unique<std::thread>([this, strategy, symbols, simDate, forceReload, onComplete = std::move(onComplete)]() {
        SetCurrentThreadName(("Daily_" + strategy).c_str());
        INFO("[StartDaily] === Started for strategy '{}', {} symbols ===", strategy, symbols.size());

        // 归属日：回放日优先（simDate），空则取今天。
        // 这一个日期会随 DecisionSet 传到日报、附件目录、DuckDB，
        // 各下游不再各自取系统时钟。
        const String asOf = simDate.empty() ? ToString(Now(), "%Y-%m-%d") : simDate;

        auto it = _flows.find(strategy);
        if (it == _flows.end()) {
            WARN("[StartDaily] Strategy not found: {}", strategy);
            if (onComplete) onComplete(DecisionSetBuilder::Error(strategy, asOf, "strategy not found"));
            return;
        }

        auto& flow = it->second;
        if (flow._graph.empty()) {
            WARN("[StartDaily] Strategy graph is empty: {}", strategy);
            if (onComplete) onComplete(DecisionSetBuilder::Error(strategy, asOf, "empty graph"));
            return;
        }

        // 获取 Exchange
        auto* exchangeMgr = _handle->GetExchangeManager();
        if (!exchangeMgr) {
            if (onComplete) onComplete(DecisionSetBuilder::Error(strategy, asOf, "no exchange manager"));
            return;
        }

        // 启动所需的 Exchange
        Set<contract_type> requiredSources = GetRequiredSources(strategy);
        exchangeMgr->StartRequiredExchanges(requiredSources);
        exchangeMgr->SubscribeSymbols(strategy, requiredSources, symbols);

        // 判断运行模式：回测走 simulation exchange，实盘走 QuoteDB 数据回放
        RuningType runningMode = _handle->GetRunningMode();
        auto* simExchange = dynamic_cast<HistorySimulationBase*>(
            exchangeMgr->GetExchangeByType(ExchangeType::EX_STOCK_HIST_SIM));

        // 执行策略图
        DataContext context(strategy, _handle);
        DoneGuard guard(this, strategy, flow._graph);
        run_id_t runId = 0;
        bool useSimulation = (simExchange != nullptr && runningMode == RuningType::Backtest);

        if (useSimulation) {
            // ── 回测路径：simulation exchange + BacktestContext ──
            // 申请额度按策略自身配置的资金（JSON "capital"），而不是写死 1,000,000：
            // 写死会在资金池被其他活跃策略占用一部分时必然分配失败，日终回放
            // 全程 0 预算（买单全部 qty=0 被丢弃，只剩 HOLD）。
            // 策略未配置资金时传 0，交给账本按剩余资金自动均分。
            // 日终回放跑的是自己的数据窗（全历史回放 + 预热门控），
            // 不继承 exchange 上残留的 backtest.start/end ——
            // 否则上一次 HTTP 回测的结束日会把回放截断在半路
            runId = simExchange->createBacktestContext(strategy, symbols, flow._capital,
                                                       String(), String(), forceReload,
                                                       /*inheritTimeRange=*/false);
            BacktestContext* btContext = simExchange->getBacktestContext(runId);
            if (!btContext) {
                exchangeMgr->UnsubscribeSymbols(strategy, requiredSources);
                exchangeMgr->StopRequiredExchanges(requiredSources);
                if (onComplete) onComplete(DecisionSetBuilder::Error(strategy, asOf, "failed to create context"));
                return;
            }
            context.setBacktestRunId(runId);

            try {
                for (auto node : flow._graph) node->Prepare(strategy, context);

                uint64_t epoch = 0;
                bool success = true;
                while (!Server::IsExit()) {
                    context.SetEpoch(++epoch);
                    if (!simExchange->stepForward(btContext)) {
                        INFO("[StartDaily] Data finished for {} at epoch {}", strategy, epoch);
                        break;
                    }
                    // 日终逐日模拟：只处理 simDate 当天及之前的 bar。
                    // stepForward 已把当前 bar 写入 btContext，遇到更晚日期的 bar 立即截止，
                    // 使决策落在 simDate 那根 bar 上（而非数据窗最后一根）。
                    // 按日期字符串比较（"YYYY-MM-DD" 字典序 == 时间序），日线与盘中 bar 均适用。
                    if (!simDate.empty()) {
                        time_t barTs = 0;
                        for (auto sym : symbols) {
                            const QuoteInfo* q = btContext->getQuote(sym);
                            if (q && q->_time > 0) { barTs = q->_time; break; }
                        }
                        if (barTs > 0 && ToString(barTs, "%Y-%m-%d") > simDate) {
                            INFO("[StartDaily] Replay truncated to simDate {} at epoch {} (next bar {})",
                                 simDate, epoch, ToString(barTs, "%Y-%m-%d"));
                            break;
                        }
                    }
                    if (!RunGraph(strategy, flow, context)) {
                        WARN("[StartDaily] RunGraph failed at epoch {}", epoch);
                        success = false;
                        break;
                    }
                }

                if (success) {
                    // 查找 ManualTiming（决策由它累积，SignalNode 信号在 ExecuteNode 阶段已被 ConsumeSignals 消费）
                    ManualTiming* manualTiming = nullptr;
                    for (auto& node : flow._graph) {
                        if (auto* execNode = dynamic_cast<ExecuteNode*>(node)) {
                            if (execNode->GetExecType() == ExecuteType::Manual) {
                                manualTiming = dynamic_cast<ManualTiming*>(execNode->GetTiming());
                                break;
                            }
                        }
                    }

                    DecisionSet set;
                    if (manualTiming) {
                        INFO("[StartDaily] ManualTiming found, building DecisionSet for {}", strategy);

                        // 风控事件按本轮裁剪：ProtectionNode 挂在长期存活的 flow._graph 上，
                        // 事件此前只 push_back 从不清空，跨运行累积。
                        // 这里在取走本轮事件后显式清空，避免下一轮邮件里"今日风控事件"
                        // 区块重放进程启动以来的全部历史。
                        Vector<ProtectionNode::ProtectionEvent> riskEvents;
                        for (auto* node : flow._graph) {
                            if (auto* protNode = dynamic_cast<ProtectionNode*>(node)) {
                                riskEvents = protNode->GetProtectionEvents();
                                protNode->ClearProtectionEvents();
                                break;
                            }
                        }

                        // 预算快照：回测路径走 BacktestContext，没有 StrategyCapital 账本。
                        // 标记 _budgetKnown=false，邮件据此降级而不是显示 ¥0。
                        // 费率档案来自策略配置，邮件的摩擦成本按它算。
                        // 两融配置来自策略 margin 段，但回测路径没有信用账本，所以信用状态为空。
                        MarginConfig marginCfg = GetStrategyMarginConfig(strategy);
                        DecisionSetBuilder::BuildForBacktest(
                            strategy, asOf, manualTiming->getDecisions(),
                            std::move(riskEvents), set,
                            manualTiming->getPositionSnapshots(),
                            GetStrategyCostProfile(strategy),
                            StrategyCreditState{},  // 回测路径没有信用账本
                            marginCfg._initialMarginRatio,
                            marginCfg._maintenanceMarginRatio,
                            marginCfg._warningRatio,
                            marginCfg._liquidationRatio);

                        // 构建调试报告 + 发送邮件/SSE
                        EodDebugSpec debugSpec;
                        Set<symbol_t> universe;
                        for (auto* node : flow._graph) {
                            if (auto* signalNode = dynamic_cast<SignalNode*>(node)) {
                                universe = signalNode->GetPool();
                                break;
                            }
                        }
                        EodDebugReport debugReport = BuildEodDebugReport(
                            _handle, strategy, flow._graph, context, universe,
                            set, debugSpec);

                        manualTiming->SendSummaryEmail(set, &debugReport);
                        manualTiming->ClearRun();
                    } else {
                        WARN("[StartDaily] No ManualTiming found for strategy {}", strategy);
                        set = DecisionSetBuilder::Error(strategy, asOf, "no ManualTiming node");
                    }
                    INFO("[StartDaily] Strategy {} completed: {} epochs, {} decisions", strategy, epoch, set._items.size());
                    if (onComplete) onComplete(set);
                } else {
                    if (onComplete) {
                        onComplete(DecisionSetBuilder::Error(strategy, asOf,
                            flow._lastError.empty() ? "graph execution failed" : String(flow._lastError)));
                    }
                }
                guard.dismiss();
                NotifyNodesDone(strategy, flow._graph);
            } catch (const std::exception& e) {
                WARN("[StartDaily] Exception: {}", e.what());
                if (onComplete) {
                    onComplete(DecisionSetBuilder::Error(strategy, asOf, e.what()));
                }
            }
            simExchange->destroyBacktestContext(runId);

        } else {
        // ── 实盘路径：QuoteDB 数据回放 ──
            // 从 QuoteDB 加载所有 symbol 的历史日线
            auto& quoteDB = QuoteDB::instance();
            if (!quoteDB.isInitialized()) {
                WARN("[StartDaily] QuoteDB not initialized");
                exchangeMgr->UnsubscribeSymbols(strategy, requiredSources);
                exchangeMgr->StopRequiredExchanges(requiredSources);
                if (onComplete) onComplete(DecisionSetBuilder::Error(strategy, asOf, "QuoteDB not initialized"));
                return;
            }

            // 收集每个 symbol 的历史 bars
            Vector<symbol_t> symbolVec(symbols.begin(), symbols.end());
            Map<symbol_t, Vector<QuoteBar>> allBars;
            size_t maxBars = 0;

            // 回溯根数必须覆盖 warmup,避免有效
            // 特征不足直接跳过推理，整轮回放前段全部没有预测。
            //
            // 单位：**bar**。InferWarmupEpochsFromConfig 累计的是各节点的
            // range / windowSize / warmup_period，本身就是 bar 口径、与频率无关。
            constexpr size_t extraBars = 5;           // 预热后额外留几根供信号/组合/执行
            constexpr size_t kFallbackLookback = 160; // warmup 推断失败时的兜底（bar）

            int warmupEpochs = 0;
            if (auto* strategySys = _handle->GetStrategySystem()) {
                warmupEpochs = strategySys->GetWarmupEpochs(strategy);
            }
            // 纯 bar 口径：lookback = warmup + extraBars；推断失败才退回兜底值
            const size_t lookback = warmupEpochs > 0
                ? static_cast<size_t>(warmupEpochs) + extraBars
                : kFallbackLookback;
            if (warmupEpochs > 0 && lookback > kFallbackLookback) {
                INFO("[StartDaily] Lookback = warmup({} bar) + {} extra = {} bar",
                     warmupEpochs, extraBars, lookback);
            }

            for (auto sym : symbolVec) {
                String symStr = get_symbol(sym);
                // 实盘输入由 WriteCloseData 保证最后一根即当日 bar，无需按 simDate 截断
                auto bars = quoteDB.query("stock_1d", symStr, "", "", 0);
                if (bars.size() > lookback) {
                    bars.erase(bars.begin(), bars.end() - lookback);
                }
                INFO("[StartDaily] Loaded {} bars (window {}) for symbol {}",
                     bars.size(), lookback, symStr);
                if (bars.empty()) {
                    WARN("[StartDaily] No historical data for {}", symStr);
                }
                allBars[sym] = std::move(bars);
                maxBars = std::max(maxBars, allBars[sym].size());
            }

            if (maxBars == 0) {
                WARN("[StartDaily] No historical data for any symbol in strategy {}", strategy);
                String syms;
                for (auto sym : symbolVec) {
                    if (!syms.empty()) syms += ", ";
                    syms += get_symbol(sym);
                }
                exchangeMgr->UnsubscribeSymbols(strategy, requiredSources);
                exchangeMgr->StopRequiredExchanges(requiredSources);
                if (onComplete) onComplete(DecisionSetBuilder::Error(strategy, asOf, "no historical data in QuoteDB: " + syms));
                return;
            }

            INFO("[StartDaily] Live mode: {} bars max across {} symbols for {}",
                 maxBars, symbolVec.size(), strategy);

            // 历史兼容：此分支原会在 getAvailableCapital<=0 时用 flow._capital 覆写 _capital，
            // 导致 PortfolioNode 第二天仍按 ¥1,000,000 算仓位，忽略 Broker 真实剩余。
            // DataContext::getAvailableCapital 优先读取账本，此处不再覆写
            // 且会污染 _capital。保留 INFO 日志用于资金口径对账监控。
            //
            // 负余额也会照实打出来：2026-10-22 就是账本可用资金 = −318.84
            // 被 `> 0` 判据吞掉、伪装成 0 预算，3 笔买单静默变成 qty=0。
            INFO("[StartDaily] flow._capital={}, getAvailableCapital={} (ledger authoritative, sign preserved)",
                 flow._capital, context.getAvailableCapital());

            try {
                for (auto node : flow._graph) node->Prepare(strategy, context);

                // 日终策略优化：数据已窗口化（最近 lookback 根，见上），只需回放
                // warmup + extraBars 根即可让状态型节点（EMD 滚动分解/CUSUM/MA）
                // 在最后一根 bar 完成预热，无需全量回放历史。
                //
                // warmup 由 InferWarmupEpochsFromConfig 按 DAG 最长路径推断，已覆盖
                // function(range) / emd(windowSize) / hmm(warmup_period) 三类节点。
                // 上一步已用同一个值决定 lookback，这里只做回放起点计算。
                const int warmup = warmupEpochs;
                size_t startBar = 0;
                if (warmup > 0) {
                    size_t feedBars = static_cast<size_t>(warmup) + extraBars;
                    if (maxBars > feedBars) startBar = maxBars - feedBars;
                }

                // 预热门控：未预热完的 epoch 不产出 BUY/SELL（RunGraph 会跳过
                // Signal/Portfolio/Execution 节点）。
                //
                // 这里此前一直漏调，导致 _warmupEpochs 恒为 0、IsInWarmup() 恒 false ——
                // 日终回放在特征不足（xgb_probs = NaN）的前 139 个 epoch 照样产出决策，
                // 与 StartBacktest / StartRealtime 的行为不一致。
                // epoch 从 startBar+1 开始递增，因此 startBar == 0 时 epoch 1..warmup
                // 正好落在预热期。
                context.SetWarmupEpochs(warmup);

                INFO("[StartDaily] warmup={} epochs, maxBars={}, startBar={}, replaying {} bar(s)",
                     warmup, maxBars, startBar, maxBars - startBar);
                if (warmup <= 0) {
                    WARN("[StartDaily] warmup inference unavailable, falling back to full replay "
                         "of {} bars", maxBars);
                } else if (maxBars <= static_cast<size_t>(warmup)) {
                    WARN("[StartDaily] history too short for warmup: maxBars={} <= warmup={}; "
                         "决策 bar 的特征可能不完整（stock_1d 至少需要 {} 根）",
                         maxBars, warmup, warmup + extraBars);
                }

                uint64_t epoch = startBar;
                bool success = true;

                for (size_t i = startBar; i < maxBars && !Server::IsExit(); ++i) {
                    context.SetEpoch(++epoch);
                    // 决策锁定：仅最后一根 bar 产出 BUY/SELL；前置 epoch 用于节点 warmup
                    context.SetDecisionBar(i + 1 == maxBars);

                    // 决策 bar 的输入快照：逐标的落盘真正喂进策略图的 OHLCV。
                    // 回测与 live 的成交量口径曾不一致（VMD/EMD 吃的是 volume），
                    // 同一根 bar 会算出不同特征、甚至相反的信号，没有这份快照只能猜。
                    // 只有最后一根 bar 打，不影响日志量（33 行/天）。
                    if (i + 1 == maxBars) {
                        String firstBarDate = "-", lastBarDate = "-";
                        for (auto sym : symbolVec) {
                            auto& bars = allBars[sym];
                            if (bars.empty()) continue;
                            firstBarDate = bars.front().datetime;
                            lastBarDate = (i < bars.size()) ? bars[i].datetime : bars.back().datetime;
                            break;   // 窗口按标的对齐，取第一只有数据的即可
                        }
                        INFO("[BarDump][live] decision_bar={} window_first={} window_bars={} "
                             "warmup={} startBar={}",
                             lastBarDate, firstBarDate, maxBars, warmup, startBar);
                        for (auto sym : symbolVec) {
                            auto& bars = allBars[sym];
                            if (i >= bars.size()) continue;
                            const auto& bar = bars[i];
                            INFO("[BarDump][live] {} {} close={:.4f} adj_close={:.4f} open={:.4f} "
                                 "high={:.4f} low={:.4f} vol={} amount={:.2f} vwap={:.4f} adjf={:.6f}",
                                 get_symbol(sym), bar.datetime,
                                 bar.close, bar.adj_close, bar.open, bar.high, bar.low,
                                 static_cast<long long>(bar.volume), bar.amount,
                                 bar.volume > 0 ? bar.amount / static_cast<double>(bar.volume) : 0.0,
                                 bar.close > 0 ? bar.adj_close / bar.close : 0.0);
                        }
                    }

                    // 为每个 symbol 构建 QuoteInfo 写入 context
                    for (auto sym : symbolVec) {
                        auto& bars = allBars[sym];
                        if (i >= bars.size()) continue;

                        const auto& bar = bars[i];
                        QuoteInfo quote{};
                        quote._symbol = sym;
                        quote._time = FromStr(bar.datetime, "%Y-%m-%d %H:%M:%S");
                        quote._open = bar.open;
                        quote._close = bar.close;
                        quote._high = bar.high;
                        quote._low = bar.low;
                        quote._volume = bar.volume;
                        quote._amount = bar.amount;
                        // 后复权价格
                        quote._adj_open = bar.adj_open > 0 ? bar.adj_open : bar.open;
                        quote._adj_close = bar.adj_close > 0 ? bar.adj_close : bar.close;
                        quote._adj_high = bar.adj_high > 0 ? bar.adj_high : bar.high;
                        quote._adj_low = bar.adj_low > 0 ? bar.adj_low : bar.low;
                        quote._source = 'D';  // Daily replay
                        quote._confidence = 100;

                        context.SetQuote(sym, quote);
                    }

                    // 设置时间为当前 bar 的时间
                    for (auto sym : symbolVec) {
                        auto& bars = allBars[sym];
                        if (i < bars.size()) {
                            context.SetTime(FromStr(bars[i].datetime, "%Y-%m-%d %H:%M:%S"));
                            break;
                        }
                    }

                    if (!RunGraph(strategy, flow, context)) {
                        WARN("[StartDaily] RunGraph failed at epoch {}", epoch);
                        success = false;
                        break;
                    }
                    INFO("[StartDaily] RunGraph ok at epoch {}, bar {}/{}", epoch, i, maxBars);
                }

                // 决策 bar 的完整输入快照（行情/基本面/特征/预测），与回测的
                // [BarDump][backtest] 同格式，复盘时逐值 diff。
                if (success) {
                    DumpLastBarContext("live", context, flow._graph, symbolVec);
                }

                // 查找 ManualTiming（无论成功失败都需要）
                ManualTiming* manualTiming = nullptr;
                for (auto& node : flow._graph) {
                    if (auto* execNode = dynamic_cast<ExecuteNode*>(node)) {
                        INFO("[StartDaily] Found ExecuteNode: execType={}", static_cast<int>(execNode->GetExecType()));
                        if (execNode->GetExecType() == ExecuteType::Manual) {
                            manualTiming = dynamic_cast<ManualTiming*>(execNode->GetTiming());
                            break;
                        }
                    }
                }

                INFO("[StartDaily] success={}, manualTiming={}", success, manualTiming != nullptr);

                if (success) {
                    // 当日收盘价：取各标的最新一根 bar 的收盘价
                    Map<symbol_t, double> closePrices;
                    for (auto sym : symbols) {
                        auto barIt = allBars.find(sym);
                        if (barIt != allBars.end() && !barIt->second.empty()) {
                            closePrices[sym] = barIt->second.back().close;
                        }
                    }

                    // 两融持有成本计提：在读取资金快照之前从账本可用资金扣除
                    MarginConfig marginCfg = GetStrategyMarginConfig(strategy);
                    const time_t curDay = DateOnly(FromStr(asOf));
                    double accrualDays = 1.0;
                    {
                        auto* broker = _handle->GetBrokerSubSystem();
                        auto* ledger = broker ? broker->GetLedger() : nullptr;
                        if (ledger) {
                            const double days = MarginAccrualDays(
                                ledger->GetCreditState(strategy)._lastAccrualDay, curDay);
                            if (days > 0.0) accrualDays = days;
                        }
                    }
                    AccrueLiveMarginHoldingCost(strategy, closePrices, marginCfg, curDay);

                    // 计算今日组合市值（broker 持仓 + 今日决策 → 最新收盘价估值）
                    // 同时记下今日买卖金额，供后面推演"决策后现金/总资产"——
                    // 卖出不是把钱烧掉，是把持仓市值转成现金。此前只报市值不报现金，
                    // 读者会把回款凭空蒸发，误以为账对不上。
                    double portfolioValue = 0.0;
                    double tradeBuyValue = 0.0;
                    double tradeSellValue = 0.0;
                    if (manualTiming) {
                        auto* broker = _handle->GetBrokerSubSystem();
                        if (broker) {
                            const auto& holdings = broker->GetLedger()->GetPositions(strategy);
                            // 应用今日决策后的持仓
                            Map<symbol_t, int64_t> updatedPositions;
                            for (const auto& [sym, pos] : holdings) {
                                if (pos._quantity > 0) updatedPositions[sym] = pos._quantity;
                            }
                            for (const auto& [sym, d] : manualTiming->getDecisions()) {
                                if (d._action == TradeAction::BUY) {
                                    updatedPositions[sym] += d._quantity;
                                    tradeBuyValue += d._quantity * d._price;
                                } else if (d._action == TradeAction::SELL) {
                                    updatedPositions[sym] = 0;
                                    tradeSellValue += d._quantity * d._price;
                                }
                            }
                            // 用最新收盘价估值
                            for (const auto& [sym, pos] : updatedPositions) {
                                if (pos <= 0) continue;
                                auto it = allBars.find(sym);
                                if (it != allBars.end() && !it->second.empty()) {
                                    portfolioValue += pos * it->second.back().close;
                                }
                            }
                        }
                    }

                    // 成功 → 构建 DecisionSet，发送邮件/SSE
                    DecisionSet set;
                    if (manualTiming) {
                        INFO("[StartDaily] ManualTiming found, building DecisionSet for {}", strategy);

                        // 风控事件按本轮裁剪：ProtectionNode 挂在长期存活的 flow._graph 上，
                        // 事件此前只 push_back 从不清空，跨运行累积。
                        // 这里在取走本轮事件后显式清空，避免下一轮邮件里"今日风控事件"
                        // 区块重放进程启动以来的全部历史。
                        Vector<ProtectionNode::ProtectionEvent> riskEvents;
                        for (auto* node : flow._graph) {
                            if (auto* protNode = dynamic_cast<ProtectionNode*>(node)) {
                                riskEvents = protNode->GetProtectionEvents();
                                protNode->ClearProtectionEvents();
                                break;
                            }
                        }

                        // 预算快照：实盘路径走 StrategyCapital 账本
                        double allocated = 0.0, available = 0.0, equity = 0.0;
                        bool budgetKnown = false;
                        // 持仓成本：同一本账本里的加权平均成本。
                        // SELL 行要显示成本价与 P&L，口径必须与 Broker 持仓一致
                        // （SyncDailyPositionsFromBroker 已把 Broker 的分批持仓
                        //   摊成 Position._avgPrice）。
                        Map<symbol_t, double> costPrices;
                        // 两融敞口：从账本读取（成交回写后持久化，跨进程存活）
                        StrategyCreditState creditState;
                        if (auto* broker = _handle->GetBrokerSubSystem()) {
                            if (auto* capital = broker->GetStrategyCapital(strategy)) {
                                allocated = capital->getAllocated();
                                available = capital->getAvailable();
                                equity = capital->getEquity();
                                budgetKnown = true;
                                for (const auto& [sym, pos] : capital->getPositions().getAll()) {
                                    if (pos._quantity > 0 && pos._avgPrice > 0.0) {
                                        costPrices[sym] = pos._avgPrice;
                                    }
                                }
                            }
                            // 从账本读取两融敞口
                            creditState = broker->GetLedger()->GetCreditState(strategy);
                        }

                        // 账本盯市：用今天的收盘价重估持仓，并立刻落盘。
                        // 不做这一步，账本里的 current_price / equity 会一直停在上一次
                        // 写盘时的价格（实测：11-09 的账本仍用 11-06 的 44.37 / 86.60 / 32.53，
                        // 与当日收盘差 9096 元），于是"权益"和邮件里的持仓市值对不上。
                        if (auto* broker = _handle->GetBrokerSubSystem()) {
                            if (auto* capital = broker->GetStrategyCapital(strategy)) {
                                int marked = 0;
                                Vector<String> unmarked;
                                for (const auto& [sym, pos] : capital->getPositions().getAll()) {
                                    if (pos._quantity == 0) continue;
                                    auto it = closePrices.find(sym);
                                    if (it == closePrices.end() || it->second <= 0.0) {
                                        // 持仓不在策略池内或当日没有收盘价：
                                        // 保持旧标记价不动，但必须说出来，
                                        // 否则账本里这一项的权益是过期的、无人知晓
                                        unmarked.push_back(get_symbol(sym));
                                        continue;
                                    }
                                    capital->updatePrice(sym, it->second);
                                    ++marked;
                                }
                                if (!unmarked.empty()) {
                                    String names;
                                    for (const auto& s : unmarked) {
                                        if (!names.empty()) names += ",";
                                        names += s;
                                    }
                                    WARN("[StartDaily] {} position(s) have no today's close price, "
                                         "kept stale mark: {}", unmarked.size(), names);
                                }
                                if (marked > 0) {
                                    // 盯市后重读权益：getEquity() 用最新 current_price 重算
                                    equity = capital->getEquity();
                                    available = capital->getAvailable();
                                    broker->PersistLedger();
                                    INFO("[StartDaily] Re-marked {} position(s) at today's close; "
                                         "equity={:.2} cash={:.2}", marked, equity, available);
                                }
                            }
                        }

                        // 当前持仓（决策前口径）：ManualTiming 只产意图不下单，
                        // 邮件要展示的是读者执行指令时的起点 —— 账上现在有什么、
                        // 账上还剩多少钱。必须取在盯市之后，否则 _currentPrice
                        // 是上一交易日的旧价，邮件里的持仓市值会偏低。
                        //
                        // 门槛是"账本里确实有这个策略的账户"，不是"有 StrategyCapital
                        // 投影"：没有账户时账本返回空持仓 + 零现金，那种情况下报 ¥0
                        // 会让读者以为钱被清空了，而不是"这个策略没分配资金"。
                        Map<symbol_t, Position> currentPositions;
                        bool holdingsKnown = false;
                        if (auto* broker = _handle->GetBrokerSubSystem()) {
                            if (broker->GetLedger()->HasStrategy(strategy)) {
                                currentPositions = broker->GetLedger()->GetPositions(strategy);
                                holdingsKnown = true;
                            }
                        }

                        // 决策后的现金与总资产：账本可用资金 + 卖出回款 − 买入支出。
                        // 与 portfolioValue（决策后持仓市值）同一时点、同一套价格。
                        double projectedCash = 0.0;
                        double projectedEquity = 0.0;
                        bool projectedKnown = false;
                        if (budgetKnown) {
                            projectedCash = available + tradeSellValue - tradeBuyValue;
                            projectedEquity = portfolioValue + projectedCash;
                            projectedKnown = true;
                        }

                        // 两融配置：从策略 margin 段读取
                        set = BuildDecisionSet(
                            strategy, asOf, fmt::format("live-{}", asOf),
                            manualTiming->getDecisions(), std::move(riskEvents),
                            allocated, available, equity, budgetKnown,
                            portfolioValue, closePrices, costPrices,
                            GetStrategyCostProfile(strategy).WithHoldingRates(
                                marginCfg._financingRate, marginCfg._securitiesLendingRate),
                            DecisionStatus::Completed, "",
                            creditState,
                            marginCfg._initialMarginRatio,
                            marginCfg._maintenanceMarginRatio,
                            marginCfg._warningRatio,
                            marginCfg._liquidationRatio,
                            accrualDays,
                            projectedCash, projectedEquity, projectedKnown,
                            currentPositions, holdingsKnown);

                        // 构建调试报告 + 发送邮件/SSE
                        EodDebugSpec debugSpec;
                        Set<symbol_t> universe;
                        for (auto* node : flow._graph) {
                            if (auto* signalNode = dynamic_cast<SignalNode*>(node)) {
                                universe = signalNode->GetPool();
                                break;
                            }
                        }
                        EodDebugReport debugReport = BuildEodDebugReport(
                            _handle, strategy, flow._graph, context, universe,
                            set, debugSpec);

                        manualTiming->SendSummaryEmail(set, &debugReport);
                        manualTiming->ClearRun();
                    } else {
                        WARN("[StartDaily] No ManualTiming found for strategy {}", strategy);
                        set = DecisionSetBuilder::Error(strategy, asOf, "no ManualTiming node");
                    }
                    INFO("[StartDaily] Live mode: {} completed {} epochs, {} decisions",
                         strategy, epoch, set._items.size());

                    // ── 日终自检：决策 bar 上的推理有效性 ──
                    // 特征链断一环（历史不足 / 成交量单位错 / 基本面缺期）时，XGBoost 会
                    // 因有效特征不足直接跳过推理，xgb_probs 保持 NaN，而下游信号节点照样
                    // 可以基于 NaN 产出决策 —— 静默失败。这里在每轮收尾显式统计一次，
                    // 有缺失就 WARN（并随邮件/Syslog 暴露），不再依赖人工翻日志。
                    {
                        int nPredicted = 0, nMissing = 0;
                        String missingSyms;
                        for (auto sym : symbolVec) {
                            String prefix = get_symbol(sym) + ".";
                            bool hasPrediction = false;
                            for (int c = 0; c < 3; ++c) {
                                String key = prefix + "xgb_probs_" + std::to_string(c);
                                if (!context.exist(key)) continue;
                                const auto& series = context.get<Vector<double>>(key);
                                if (!series.empty() && std::isfinite(series.back())) {
                                    hasPrediction = true;
                                    break;
                                }
                            }
                            if (hasPrediction) {
                                ++nPredicted;
                            } else {
                                ++nMissing;
                                missingSyms += get_symbol(sym) + " ";
                            }
                        }
                        const int nTotal = nPredicted + nMissing;
                        if (nMissing > 0) {
                            WARN("[StartDaily][SelfCheck] {}: 决策 bar 上 {}/{} 个标的无有效预测"
                                 "（特征不足），缺失: {}",
                                 strategy, nMissing, nTotal, missingSyms.c_str());
                        } else {
                            INFO("[StartDaily][SelfCheck] {}: 全部 {} 个标的在决策 bar 上均有有效预测",
                                 strategy, nTotal);
                        }
                    }

                    if (onComplete) onComplete(set);
                } else {
                    String errDetail = flow._lastError.empty() ? "graph execution failed" : String(flow._lastError);
                    // 失败 → 发送错误邮件
                    if (_handle) {
                        String body = "[日终策略执行失败]\n\n";
                        body += "策略: " + strategy + "\n";
                        body += "错误: " + errDetail + "\n";
                        _handle->SendEmail(body);
                    }
                    if (onComplete) {
                        onComplete(DecisionSetBuilder::Error(strategy, asOf, errDetail));
                    }
                }
                guard.dismiss();
                NotifyNodesDone(strategy, flow._graph);
            } catch (const std::exception& e) {
                WARN("[StartDaily] Live mode exception: {}", e.what());
                // 异常 → 发送错误邮件
                if (_handle) {
                    String body = "[日终策略执行异常]\n\n";
                    body += "策略: " + strategy + "\n";
                    body += "异常: " + String(e.what()) + "\n";
                    _handle->SendEmail(body);
                }
                if (onComplete) {
                    onComplete(DecisionSetBuilder::Error(strategy, asOf, e.what()));
                }
            }
        }

        // 停止 Exchange
        exchangeMgr->UnsubscribeSymbols(strategy, requiredSources);
        exchangeMgr->StopRequiredExchanges(requiredSources);
    });
    } // _flowMtx scope
}
