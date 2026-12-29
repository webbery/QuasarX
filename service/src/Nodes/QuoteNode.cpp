#include "Nodes/QuoteNode.h"
#include "ExchangeManager.h"
#include "StrategyNode.h"
#include "Util/string_algorithm.h"
#include "Util/datetime.h"
#include "Util/log.h"
#include "Bridge/ETFOptionSymbol.h"
#include "Bridge/SIM/StockHistorySimulation.h"
#include "Bridge/SIM/HistorySimulationBase.h"
#include "Bridge/SIM/ETFHistorySimulation.h"
#include "Bridge/SIM/OptionHistorySimulation.h"
#include "Util/system.h"
#include <ctime>
#include <limits>
#include <stdexcept>
#include "server.h"
#include "Bridge/SIM/StockHistorySimulation.h"
#include "Bridge/SIM/HistorySimulationBase.h"

QuoteInputNode::QuoteInputNode(Server* server): _server(server) {
}

namespace {
    // 降频视图键后缀：周频视图的序列（close_w 等）只在与定稿周线对应的
    // 节奏上取值，日线 tick 上不存在对应值。
    constexpr const char* kViewSuffix = "_w";

    bool IsViewKey(const String& name) {
        return name.size() > 2 && name.compare(name.size() - 2, 2, kViewSuffix) == 0;
    }

    // 去掉可能存在的 _w 后缀：前端把 handle 拖成 "1-close_w" 时，属性名本身
    // 就带后缀，直接用会叠加出 close_w_w 这种不存在的键。
    String ViewBaseProp(const String& property) {
        return IsViewKey(property) ? property.substr(0, property.size() - 2) : property;
    }
}

/**
 * @brief 从 QuoteInfo 提取指定属性值
 */
double QuoteInputNode::getProp(const QuoteInfo& quote, const String& property) const {
    if (property == "open") return quote._open;
    if (property == "close") return quote._close;
    if (property == "high") return quote._high;
    if (property == "low") return quote._low;
    if (property == "volume") return (double)quote._volume;
    // amount = 成交额
    if (property == "amount") return (double)quote._amount;
    return 0.0;
}

/**
 * @brief 将单个 symbol 的行情数据写入 context
 *
 * 默认语义: close/open/high/low = 后复权价格（指标/XGBoost 与训练数据一致），
 * 原始价格另存 org_close/org_open/org_high/org_low（撮合等需要原始价的场景用）。
 * 后复权数据缺失（=0）时回退写原始价，避免空值污染下游。
 */
void QuoteInputNode::writeQuote(DataContext& context, const QuoteInfo& quote) {
    auto name = get_symbol(quote._symbol);
    auto baseKey = name + ".";
    for (auto& property : _properties[name]) {
        // 降频视图键（*_w）不在日线 tick 上取值：它们由 writeView 在定稿 bar 上
        // 写入。这里若按日线 tick 写入（getProp 对未知属性返回 0.0），会把整条
        // 视图序列污染成 0 与真实值交替出现。
        if (IsViewKey(property)) continue;
        if (property == "open") {
            addQuoteProperty(context, baseKey + property, quote._adj_open > 0.0 ? quote._adj_open : quote._open);
            addQuoteProperty(context, baseKey + "org_open", quote._open);
        } else if (property == "close") {
            addQuoteProperty(context, baseKey + property, quote._adj_close > 0.0 ? quote._adj_close : quote._close);
            addQuoteProperty(context, baseKey + "org_close", quote._close);
        } else if (property == "high") {
            addQuoteProperty(context, baseKey + property, quote._adj_high > 0.0 ? quote._adj_high : quote._high);
            addQuoteProperty(context, baseKey + "org_high", quote._high);
        } else if (property == "low") {
            addQuoteProperty(context, baseKey + property, quote._adj_low > 0.0 ? quote._adj_low : quote._low);
            addQuoteProperty(context, baseKey + "org_low", quote._low);
        } else {
            // volume 无复权概念，其他属性原样写
            addQuoteProperty(context, baseKey + property, getProp(quote, property));
        }
    }
    // 同步到 QuoteInfo 缓存，供其他模块通过 context.GetQuote() 获取
    context.SetQuote(quote._symbol, quote);
}

void QuoteInputNode::addQuoteProperty(DataContext& context, const String& key, double val) {
    if (context.exist(key)) {
        context.add(key, val);
    } else {
        context.add(key, Vector<double>{val});
    }
}

#ifdef _DEBUG
/**
 * @brief 记录本 epoch 里没有自己 bar 的标的（Debug 专用）
 *
 * 触发条件：多标的节点内有标的的 quote 时间 != min_t。正常行情下完全不会进入；
 * 出现就说明该标的在这段时间缺 bar（停牌 / 数据缺口）。
 *
 * 这里只负责「让问题可见 + 说明后果」，不改变行为 —— 实际跳过由填充策略完成。
 * 每个标的每次运行只打一条，避免停牌 10 天刷 10 行。
 */
void QuoteInputNode::warnMisaligned(time_t minTime) {
    for (auto& [symbol, quote] : _curQuotes) {
        if (quote._time == minTime) continue;
        if (!_warnedMisaligned.insert(symbol).second) continue;

        const char* mode = "Skip";
        switch (_missingHandle) {
            case MissingHandleType::ForwardFill:  mode = "ForwardFill"; break;
            case MissingHandleType::Linear:       mode = "Linear"; break;
            case MissingHandleType::BackwardFill: mode = "BackwardFill"; break;
            default: break;
        }
        DEBUG_INFO("[QuoteNode:{}] {} 在 {} 没有 bar（下一根是 {}），本 bar 按 "
                   "missingHandle={} 处理；后续同类缺口不再逐条提示",
                   _id, get_symbol(symbol),
                   ToString(minTime, "%Y-%m-%d"),
                   ToString(quote._time, "%Y-%m-%d"),
                   mode);
    }
}
#endif  // _DEBUG

bool QuoteInputNode::Init(const nlohmann::json& config) {
    auto& codes = config["params"]["code"]["value"];
    QuoteFilter filer;
    for (String code: codes) {
        // TODO: ALL_STOCK / ALL_ETF — 从 TickFlow API 获取全市场标的列表后展开
        if (code == "ALL_STOCK" || code == "ALL_ETF") {
            WARN("QuoteInputNode: {} not yet implemented (requires TickFlow full market symbol list)", code);
            continue;
        }
        auto symbol = to_symbol(code);
        if (is_null(symbol)) {
            WARN("QuoteInputNode: invalid symbol code '{}'", code);
            continue;
        }
        // 排查用：确认输入代码是否带交易所前缀，以及解析出的 symbol_t 是否带 exchange
        // symbol_t 的字段是位域，fmt 不能直接绑定，必须转成普通整数
        DEBUG_INFO("[QuoteInputNode:{}] code='{}' -> get_symbol='{}' exchange={} numeric={}",
                   _id, code, get_symbol(symbol), (int)symbol._exchange, (uint32_t)symbol._symbol);
        _symbols.insert(symbol);
        filer._symbols.emplace(code);
    }

    // 默认输出字段：当前节点输出的所有行情属性
    // 注：_outs 的 key 是 sourceHandle（前端生成 "output"），不是字段名；
    //     单纯依赖 _outs 解析字段名会让 _properties 为空导致 out_elements() 返回 0。
    //     这里默认填充标准字段（open/close/high/low/volume/amount），覆盖前端单 output handle 场景。
    static const Set<String> default_props = {
        "open", "close", "high", "low", "volume", "amount"
    };

    Set<String> visited_propers;
    bool has_prop_spec = false;
    for (auto& item: _outs) {
        auto& handle = item.first;
        if (visited_propers.count(handle)) continue;
        visited_propers.insert(handle);
        Vector<String> froms;
        split(handle, froms, "-");
        if (froms.size() == 2) {
            // prop-spec 格式 handle（如 "output-close"）— 提取字段名
            for (auto itr = _symbols.begin(); itr != _symbols.end(); ++itr) {
                _properties[get_symbol(*itr)].insert(froms[1]);
            }
            has_prop_spec = true;
        }
    }

    // 默认字段填充（prop-spec 缺失或 _outs 为空时）
    if (!has_prop_spec) {
        for (auto itr = _symbols.begin(); itr != _symbols.end(); ++itr) {
            _properties[get_symbol(*itr)].insert(default_props.begin(), default_props.end());
        }
    }

    // 读取频率设置（回测和实盘模式都需要）
    //
    // freq 有两层含义：
    // - 基础频率：决定交易所加载哪种原始数据（日线 / 分钟线）
    // - 视图频率：决定本节点对外输出的 bar 节奏（周频 = 从日线聚合出的周线视图）
    // 两者目前只支持「周频视图 + 日线基础数据」，故 1w 的基础频率仍是日线。
    String freqStr = "1d";
    if (config["params"].contains("freq")) {
        freqStr = (String)config["params"]["freq"]["value"];
        // 未知频率不能静默落成 Day——那会让「配错了却跑出日线结果」。
        static const Set<String> known = {"1d", "1w", "1m", "5m", "15m", "30m", "1h"};
        if (!known.count(freqStr)) {
            WARN("[QuoteInputNode:{}] unknown freq '{}', fallback to 1d. Supported: 1d/1w/1m/5m/15m/30m/1h",
                 _id, freqStr);
        }
        _loadFreq = DataFrequencyTypeFromString(freqStr.c_str());
        _viewFreq = (freqStr == "1w") ? DataFrequencyType::Week : _loadFreq;
    }

    // 回测模式专属逻辑
    if (_server->GetRunningMode() == RuningType::Backtest) {
        // 解析数据源（前端 multiselect 传数组）
        _sources.insert(contract_type::stock); // 默认股票
        if (config["params"].contains("source")) {
            _sources.clear();
            auto& srcVal = config["params"]["source"]["value"];
            for (auto& s : srcVal) {
                String type = (String)s;
                if (type == "股票") _sources.insert(contract_type::stock);
                else if (type == "ETF") _sources.insert(contract_type::exchange_traded_fund);
                else if (type == "期权") _sources.insert(contract_type::option);
                else if (type == "期货") _sources.insert(contract_type::future);
            }
        }
        if (_sources.empty()) _sources.insert(contract_type::stock);

        auto* exchangeMgr = _server->GetExchangeManager();

        // 基础数据频率：周频视图仍需加载日线，由本节点聚合出周线
        String loadFreqStr = (freqStr == "1w") ? String("1d") : freqStr;

        // 按 source 类型初始化对应 Exchange
        if (_sources.count(contract_type::exchange_traded_fund) && exchangeMgr) {
            exchangeMgr->EnsureExchangeByType(ExchangeType::EX_ETF_HIST_SIM);

            auto* etfExchange = dynamic_cast<HistorySimulationBase*>(
                exchangeMgr->GetExchangeByType(ExchangeType::EX_ETF_HIST_SIM));
            if (etfExchange) {
                etfExchange->SetFilter(filer);
                auto* etfHist = dynamic_cast<ETFHistorySimulation*>(etfExchange);
                if (etfHist) etfHist->UseFreq(loadFreqStr);
            }
        }
        if (_sources.count(contract_type::stock) && exchangeMgr) {
            exchangeMgr->EnsureExchangeByType(ExchangeType::EX_STOCK_HIST_SIM);

            auto* exchange = dynamic_cast<HistorySimulationBase*>(
                _server->GetExchange(ExchangeType::EX_STOCK_HIST_SIM));
            if (exchange) {
                exchange->SetFilter(filer);
                auto* stockHist = dynamic_cast<StockHistorySimulation*>(exchange);
                if (stockHist) {
                    if (loadFreqStr == "1d") {
                        stockHist->UseLevel(TradingMode::T1);
                    } else {
                        stockHist->UseLevel(TradingMode::T0);
                        stockHist->SetT0Freq(loadFreqStr);
                    }
                }
            }
        }
        if (_sources.count(contract_type::option) && exchangeMgr) {
            exchangeMgr->EnsureExchangeByType(ExchangeType::EX_OPTION_HIST_SIM);

            auto* optExchange = dynamic_cast<HistorySimulationBase*>(
                exchangeMgr->GetExchangeByType(ExchangeType::EX_OPTION_HIST_SIM));
            if (optExchange) {
                optExchange->SetFilter(filer);
            }
        }
    }

    // 读取缺失数据处理方式并创建对应策略
    if (config["params"].contains("missingHandle")) {
        String mode = config["params"]["missingHandle"]["value"];
        if (mode == "linear") {
            _missingHandle = MissingHandleType::Linear;
        } else if (mode == "forward") {
            _missingHandle = MissingHandleType::ForwardFill;
        } else if (mode == "backward") {
            _missingHandle = MissingHandleType::BackwardFill;
        } else {
            _missingHandle = MissingHandleType::Skip;
        }
    }
    _fillStrategy = CreateFillStrategy(_missingHandle);
    
    return true;
}

void QuoteInputNode::Prepare(const String& strategy, DataContext& context) {
    // 根据数据源注册 Exchange 类型，供 PortfolioNode/ExecuteNode 后续使用
    if (_sources.count(contract_type::exchange_traded_fund)) {
        context.addExchangeType(ExchangeType::EX_ETF_HIST_SIM);
    }
    if (_sources.count(contract_type::stock)) {
        context.addExchangeType(ExchangeType::EX_STOCK_HIST_SIM);
    }
    if (_sources.count(contract_type::option)) {
        context.addExchangeType(ExchangeType::EX_OPTION_HIST_SIM);
    }

    _curQuotes.clear();
    _lastQuotes.clear();
    _lastViewSnapshot.clear();
    _viewVersions.clear();
#ifdef _DEBUG
    _warnedMisaligned.clear();
#endif

    // 降频视图：初始化聚合器。
    // Bar 模式（SetAggregateOhlc(true)）使 OHLC 取自输入日线 bar 本身，
    // 而不是像 tick 模式那样全部由 _close 推导。
    if (_viewFreq == DataFrequencyType::Week) {
        if (!_kbarBuilder) {
            _kbarBuilder = std::make_shared<KBarBuilder>(BarFreq::Week, 0);
        }
        _kbarBuilder->SetAggregateOhlc(true);
        _kbarBuilder->SetSymbols(_symbols);
    }
}

/**
 * @brief 把定稿的周线快照写入 context（key 带 _w 后缀隔离命名空间）
 *
 * 仅在 KBarBuilder 报告「有新的定稿周线」时调用。快照来自 _lastQuotes，
 * 天然滞后一根（本周走完后才可见），周内不写即等价于前向填充。
 *
 * writeNaN=true 时对全部 symbol 写 NaN 占位（尚无定稿 bar 的 epoch）：
 * 视图列必须从第一个 epoch 起逐行对齐，中途才开始 append 会让整列相对
 * 时间轴前移（DebugNode 导出按行号对齐）。
 */
void QuoteInputNode::writeView(DataContext& context, const QuoteMap& snapshot,
                               bool writeNaN) {
    auto writeSymbol = [&](const String& name, const QuoteInfo* q) {
        auto baseKey = name + ".";
        for (auto& property : _properties[name]) {
            String prop = ViewBaseProp(property);
            double val = std::numeric_limits<double>::quiet_NaN();
            if (q) {
                if (prop == "open") val = q->_adj_open > 0.0 ? q->_adj_open : q->_open;
                else if (prop == "close") val = q->_adj_close > 0.0 ? q->_adj_close : q->_close;
                else if (prop == "high") val = q->_adj_high > 0.0 ? q->_adj_high : q->_high;
                else if (prop == "low") val = q->_adj_low > 0.0 ? q->_adj_low : q->_low;
                else val = getProp(*q, prop);
            }
            if (prop == "open") {
                addQuoteProperty(context, baseKey + "open_w", val);
                addQuoteProperty(context, baseKey + "org_open_w", q ? q->_open : val);
            } else if (prop == "close") {
                addQuoteProperty(context, baseKey + "close_w", val);
                addQuoteProperty(context, baseKey + "org_close_w", q ? q->_close : val);
            } else if (prop == "high") {
                addQuoteProperty(context, baseKey + "high_w", val);
                addQuoteProperty(context, baseKey + "org_high_w", q ? q->_high : val);
            } else if (prop == "low") {
                addQuoteProperty(context, baseKey + "low_w", val);
                addQuoteProperty(context, baseKey + "org_low_w", q ? q->_low : val);
            } else if (prop == "volume") {
                addQuoteProperty(context, baseKey + "volume_w", q ? (double)q->_volume : val);
            } else {
                addQuoteProperty(context, baseKey + prop + "_w", val);
            }
        }
    };

    if (writeNaN) {
        for (auto& symbol : _symbols) {
            writeSymbol(get_symbol(symbol), nullptr);
        }
        return;
    }
    for (auto& [symbol, q] : snapshot) {
        writeSymbol(get_symbol(symbol), &q);
    }
}

NodeProcessResult QuoteInputNode::Process(const String& strategy, DataContext& context) {
    // 实盘模式：QuoteInfo 已由引擎通过 KBarBuilder 写入 context
    if (_server->GetRunningMode() != RuningType::Backtest) {
        bool anyQuote = false;
        time_t min_t = std::numeric_limits<time_t>::max();
        _curQuotes.clear();
        for (auto& symbol : _symbols) {
            const QuoteInfo* q = context.GetQuote(symbol);
            if (q && q->_time > 0) {
                _curQuotes[symbol] = *q;
                writeQuote(context, *q);
                _lastQuotes[symbol] = *q;
                if (q->_time < min_t) min_t = q->_time;
                anyQuote = true;
            }
        }
        if (anyQuote) {
            // 降频视图同样生效：实盘引擎的 KBarBuilder 按 _loadFreq（日线）产 bar，
            // 这里再聚合一层得到周线，语义与回测完全一致
            feedView(context, _curQuotes);
            context.SetTime(min_t);

            // 实盘模式：本轮行情摘要写入策略日志（仅 spdlog）
            // 只记符号/时间/写入的字段名；逐笔 OHLCV 由行情落库负责，避免日志表膨胀
            if (_server->GetRunningMode() != RuningType::Backtest) {
                nlohmann::json ctx;
                ctx["node_type"] = "input";
                ctx["node_id"] = std::to_string(_id);
                ctx["epoch"] = context.GetEpoch();
                ctx["bar_time"] = static_cast<int64_t>(min_t);
                nlohmann::json symbols = nlohmann::json::array();
                for (auto& [sym, q] : _curQuotes) {
                    symbols.push_back(get_symbol(sym));
                }
                ctx["symbols"] = symbols;
                nlohmann::json keys = nlohmann::json::array();
                for (auto& [sym, props] : _properties) {
                    for (auto& p : props) {
                        keys.push_back(sym + "." + p);
                    }
                }
                ctx["keys_written"] = keys;
                STRATEGY_LOG_WITH_CTX(context.CurrentStrategy(), "INFO", ctx.dump(),
                    "[node:input:{}] epoch={} quotes={} bar_time={}",
                    _id, context.GetEpoch(), _curQuotes.size(), static_cast<int64_t>(min_t));
            }

            return NodeProcessResult::Success;
        }
        return NodeProcessResult::Skip;
    }

    // 回测模式：按 symbol 类型路由到对应 Exchange
    run_id_t runId = context.getBacktestRunId();
    auto* exchangeMgr = _server->GetExchangeManager();

    // 必须先清空：下面是「取到就 return Finished」的早退路径，
    // 上一轮残留的半填充 _curQuotes 会污染本轮的对齐判断。
    _curQuotes.clear();

    // 第一步：收集所有 symbol 当前 bar 的 quote，同时找出最小时间戳
    time_t min_t = std::numeric_limits<time_t>::max();
    for (auto& symbol : _symbols) {
        auto* exch = dynamic_cast<HistorySimulationBase*>(
            exchangeMgr->ResolveExchange(symbol));
        if (!exch) return NodeProcessResult::Skip;

        QuoteInfo quote = exch->GetQuote(symbol, runId);
        // time == 0 表示该 symbol 数据已用完
        if (quote._time == 0) return NodeProcessResult::Finished;

        _curQuotes[symbol] = quote;
        if (quote._time < min_t) min_t = quote._time;
    }
    // 第二步：检查是否所有 symbol 时间戳一致
    bool allAligned = true;
    for (auto& [symbol, quote] : _curQuotes) {
        if (quote._time != min_t) {
            allAligned = false;
            break;
        }
    }

    // 第三步：对齐则直接写入，返回 Success
    if (allAligned) {
        for (auto& [symbol, quote] : _curQuotes) {
            writeQuote(context, quote);
            _lastQuotes[symbol] = quote;
        }
        feedView(context, _curQuotes);
        context.SetTime(min_t);
        return NodeProcessResult::Success;
    }

    // 第四步：不对齐则使用填充策略处理
    //
    // 不对齐 = 某条腿在这个 epoch 没有自己的 bar（停牌 / 缺数据）：
    // HistorySimulationBase::stepForward 只推进「日期 == minTime」的标的，
    // 缺 bar 的标的游标停在它的**下一根** bar 上。若直接把那根 bar 当当根行情
    // 写进去，就是错日数据 —— 价差/β 会用两个不同日期的价格，epoch 时间戳
    // 也会被这根未来 bar 覆盖（DataContext::SetTime 同一 epoch 内后写者覆盖）。
    // 这里把这类标的交给填充策略处理（Skip 模式下其当根价格全部置 NaN）。
#ifdef _DEBUG
    warnMisaligned(min_t);
#endif

    bool success = _fillStrategy->alignAndWrite(
        _curQuotes,
        min_t,
        _lastQuotes,
        context,
        [this, &context](const QuoteInfo& q) {
            writeQuote(context, q);
        }
    );

    if (success) {
        for (auto& [symbol, quote] : _curQuotes) {
            _lastQuotes[symbol] = quote;
        }
        feedView(context, _curQuotes);
        context.SetTime(min_t);
        return NodeProcessResult::Success;
    }

    // Skip 策略返回 false，跳过本轮
    return NodeProcessResult::Skip;
}

/**
 * @brief 把当前 bar 喂给降频聚合器，并在有定稿周线时写入 _w 序列
 *
 * 非降频视图时为空操作，日线路径行为完全不变。
 * 
 * 实现"完成周滞后"语义：
 * - 当进入新一周时（GetSnapshot 返回 true），保存定稿快照并输出
 * - 在周内其他交易日，输出上一个定稿快照（前向填充）
 * - 首个定稿周完成之前，输出 NaN 占位（保持视图列与时间轴逐行对齐）
 */
void QuoteInputNode::feedView(DataContext& context, const QuoteMap& quotes) {
    if (_viewFreq != DataFrequencyType::Week || !_kbarBuilder) return;

    for (auto& [symbol, q] : quotes) {
        // 填充策略在多标的时间不对齐时会写 NaN close（QuoteFillStrategy.cpp），
        // 那样会污染周内 high/low 极值，故直接跳过该 bar。
        if (q._time <= 0) continue;
        if (std::isnan(q._close) || std::isnan(q._high) || std::isnan(q._low) ||
            std::isnan(q._open)) {
            continue;
        }
        _kbarBuilder->OnTick(q);
    }

    Map<symbol_t, QuoteInfo> snapshot;
    if (_kbarBuilder->GetSnapshot(snapshot)) {
        // 进入新一周：保存定稿快照，并推进定稿计数（下游据此推进窗口）
        _lastViewSnapshot = snapshot;
        for (auto& [sym, q] : snapshot) {
            ++_viewVersions[sym];
        }
        writeView(context, snapshot);
    } else if (!_lastViewSnapshot.empty()) {
        // 周内其他交易日：输出上一个定稿快照（前向填充）
        writeView(context, _lastViewSnapshot);
    } else {
        // 还没有任何定稿周线：写 NaN 占位，保证视图列从第一个 epoch 起
        // 就与时间轴逐行对齐（否则整列相对行号前移，导出/比对全部错位）
        writeView(context, snapshot, /*writeNaN=*/true);
    }
}

Map<String, ArgType> QuoteInputNode::out_elements() {
    Map<String, ArgType> names;

    for (auto itr = _symbols.begin(); itr != _symbols.end(); ++itr) {
        auto name = get_symbol(*itr);
        auto baseKey = name + ".";

        for (auto& item: _properties[name]) {
            if (item == "volume") {
                names[baseKey + item] = ArgType::Integer_TimeSeries;
            } else {
                names[baseKey + item] = ArgType::Double_TimeSeries;   // 默认后复权
                names[baseKey + "org_" + item] = ArgType::Double_TimeSeries;  // 原始价
            }

            // 周频视图额外输出 _w 后缀序列，供下游按周频节奏计算指标
            if (_viewFreq == DataFrequencyType::Week) {
                if (item == "volume") {
                    names[baseKey + "volume_w"] = ArgType::Double_TimeSeries;
                } else {
                    names[baseKey + item + "_w"] = ArgType::Double_TimeSeries;
                    names[baseKey + "org_" + item + "_w"] = ArgType::Double_TimeSeries;
                }
            }
        }
    }

    return names;
}

const nlohmann::json QuoteInputNode::getParams() {
    return {"code", "freq", "missingHandle"};
}
