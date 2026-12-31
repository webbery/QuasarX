#include "StrategySubSystem.h"
#include "BrokerSubSystem.h"
#include "ExchangeManager.h"
#include "AgentSubSystem.h"
#include "Nodes/QuoteNode.h"
#include "Strategy.h"
#include "json.hpp"
#include "server.h"
#include <filesystem>
#include <fstream>
#include <variant>
#include "Util/string_algorithm.h"
#include "Util/DailyDecision.h"
#include "Util/DecisionDB.h"
#include "Util/datetime.h"
#include "Util/system.h"
#include "Util/TradingCost.h"

namespace {
    // 从策略配置推断预热期 epoch 数（依赖链累积）
    //
    // 不能只取单节点 range 的最大值——链路是累加的。例如
    //   input → MA(120) → Return(20) → ZScore(20)
    // 真实预热约 160 个 bar，而单节点 max 只有 120。
    // 因此按 DAG 最长路径累加：warmup[node] = own[node] + max(warmup[parent])。
    //
    // range 的单位是 bar，与频率无关，所以这里不再做「时间 → bar」换算。
    // 兼容旧的 "Nd" 写法：按日线基准换算（1 交易日 = 240 分钟），保证迁移前
    // 存量日线策略的预热推断结果不变。
    int InferWarmupEpochsFromConfig(const nlohmann::json& config) {
        if (!config.contains("nodes")) return 0;

        auto jsonScalarInt = [](const nlohmann::json& v) -> int {
            if (v.is_number_integer()) return v.get<int>();
            if (v.is_number()) return (int)v.get<double>();
            if (v.is_string()) {
                try { return std::stoi(v.get<std::string>()); } catch (...) { return 0; }
            }
            return 0;
        };

        // 节点自身预热（bar 数）
        auto ownBars = [&](const nlohmann::json& node) -> int {
            if (!node.contains("data")) return 0;
            const auto& data = node["data"];
            if (!data.contains("params")) return 0;
            const auto& params = data["params"];
            String nodeType = data.value("nodeType", "");

            // FunctionNode：range 单位即 bar 数，前端 type:'number' 保证为 JSON 数字
            if (nodeType == "function" && params.contains("range")) {
                auto& rv = params["range"];
                const auto& v = rv.is_object() ? rv["value"] : rv;
                if (!v.is_number()) {
                    WARN("[InferWarmup] function node range must be a number, got: {}", v.type_name());
                    return 0;
                }
                int bars = v.is_number_integer() ? static_cast<int>(v.get<long long>())
                                                 : static_cast<int>(v.get<double>());
                return std::max(0, bars);
            }
            // EMD/VMD 滚动窗口：windowSize 已是 bar 数
            if (nodeType == "emd" && params.contains("windowSize")) {
                auto& wv = params["windowSize"];
                return wv.is_object() ? jsonScalarInt(wv["value"]) : jsonScalarInt(wv);
            }
            // HMM 预热期
            if (nodeType == "hmm" && params.contains("warmup_period")) {
                auto& wv = params["warmup_period"];
                return wv.is_object() ? jsonScalarInt(wv["value"]) : jsonScalarInt(wv);
            }
            return 0;
        };

        // 2. 建图
        Map<String, int> own;                    // node id -> 自身预热
        Map<String, int> indeg;                  // node id -> 入度
        Map<String, Vector<String>> children;    // node id -> 下游
        for (auto& node : config["nodes"]) {
            JSON_SKIP_IF_MISSING(node, "id");
            String id = node["id"].get<std::string>();
            own[id] = ownBars(node);
            indeg[id] = 0;
        }
        if (config.contains("edges")) {
            for (auto& e : config["edges"]) {
                if (!e.contains("source") || !e.contains("target")) continue;
                String s = e["source"].get<std::string>();
                String t = e["target"].get<std::string>();
                if (!own.count(s) || !own.count(t)) continue;
                children[s].push_back(t);
                indeg[t]++;
            }
        }

        // 3. Kahn 拓扑 + 最长路径累积
        Map<String, int> warmup;
        Vector<String> queue;
        for (auto& [id, d] : indeg) {
            if (d == 0) {
                queue.push_back(id);
                warmup[id] = own[id];
            }
        }
        int maxWarmup = 0;
        for (size_t i = 0; i < queue.size(); ++i) {
            // 必须按值取，不能用 const String&：循环体里的 queue.push_back 会触发
            // vector 扩容，指向 queue 元素的引用随之失效，后续 children[id] / warmup[id]
            // 就解引用了野指针。表现为 std::bad_alloc（堆被写坏后分配器失控），
            // 独立复现时是 SIGSEGV。仅当某节点有 >=2 个下游时才会踩到——单子节点时
            // 扩容后不再解引用，侥幸不炸，所以很难复现。
            const String id = queue[i];
            maxWarmup = std::max(maxWarmup, warmup[id]);
            for (auto& c : children[id]) {
                warmup[c] = std::max(warmup[c], own[c] + warmup[id]);
                if (--indeg[c] == 0) queue.push_back(c);
            }
        }
        return maxWarmup;
    }
}

#define INIT_STRATEGY(classname) {\
    auto strategy = new classname();\
    _strategies[strategy->Name()] = strategy;\
}

StrategySubSystem::StrategySubSystem(Server* server)
:_agentSystem(nullptr), _handle(server) {
    _agentSystem = new FlowSubsystem(server);
}

StrategySubSystem::~StrategySubSystem() {
    Release();
}

void StrategySubSystem::Init() {
    // load scripts
    auto cur_path = std::filesystem::current_path();
    if (!std::filesystem::exists(SCRIPTS_DIR)) {
        std::filesystem::create_directories(SCRIPTS_DIR);
    }
    if (_handle->GetRunningMode() != RuningType::Backtest) {
        // 非回测模式加载当前路径下的策略
        int loadedCount = 0;
        int failedCount = 0;
        for (const auto& entry : std::filesystem::directory_iterator(SCRIPTS_DIR)) {
            if (!entry.is_regular_file())
                continue;

            String strategy_path = entry.path().string();
            String strategyName = entry.path().filename().string();

            if (InstallStrategy(strategyName)) {
                Run(strategyName);
                ++loadedCount;
            } else {
                ++failedCount;
            }
        }
        INFO("[StrategySubSystem] Strategy loading complete: {} succeeded, {} failed", loadedCount, failedCount);
    }
}

bool StrategySubSystem::Run(const String& strategy) {
    auto strategySys = _handle->GetStrategySystem();
    auto symbols = strategySys->GetPools(strategy);
    _agentSystem->Start(strategy, symbols);
    return true;
}

Set<symbol_t> StrategySubSystem::GetPools(const String& strategy) {
    return _agentSystem->GetPools(strategy);
}

void StrategySubSystem::Release() {
    if (_handle->GetRunningMode() != RuningType::Backtest) {
        for (auto& strategyName: _strategies) {
            UninstallStrategy(strategyName);
        }
    }
    _strategies.clear();
    _agentSystem->Release();
}

void StrategySubSystem::ReleaseStrategy(const String& strategy) {
    _agentSystem->ClearFlow(strategy);
}

List<String> StrategySubSystem::GetStrategyNames() {
    List<String> names{ _strategies.begin(), _strategies.end() };
    for (auto& n: _virtualStrategies) {
        names.emplace_back(n.data());
    }
    return  names;
}

List<String> StrategySubSystem::GetDailyStrategyNames() {
    List<String> names;
    for (auto& name: _strategies) {
    }
    return names;
}

void StrategySubSystem::SetupSimulation(const String& name) {
    _virtualStrategies.insert(name);
}

bool StrategySubSystem::HasStrategy(const String& name) {
    return _strategies.count(name);
}

Map<StatisticIndicator, std::variant<float, List<float>>>  StrategySubSystem::GetIndicators(const String& strategy) {
    return _agentSystem->GetCollection(strategy);
}

int StrategySubSystem::GetWarmupEpochs(const String& strategy) const {
    auto it = _strategyWarmupEpochs.find(strategy);
    return it != _strategyWarmupEpochs.end() ? it->second : 0;
}

// AgentStrategyInfo StrategySubSystem::ParseJsonScript(const String& content) {
//     AgentStrategyInfo info;
//     nlohmann::json script_content = nlohmann::json::parse(content);
//     if (script_content.is_discarded()) {
//         WARN("script parse fail.");
//         return info;
//     }
//     return info;
// }

bool StrategySubSystem::CreateStrategy(const String& name, const nlohmann::json& params) {
    // auto& features = params["feature"];
    // auto& agent = params["agent"];
    _strategies.insert(name);
    return true;
}

bool StrategySubSystem::InstallStrategy(const String& strategyName) {
    std::ifstream ifs;
    String path(SCRIPTS_DIR);
    ifs.open(path + "/" + strategyName);
    if (!ifs) {
        StrategyStatus result;
        result._errorMessage = "Failed to open strategy file";
        result._state = StrategyState::Failed;
        std::lock_guard<std::mutex> lock(_failureMtx);
        _strategyStatusMap[strategyName] = result;
        return false;
    }

    StrategyStatus result;
    try {
        nlohmann::json script;
        ifs >> script;

        // 版本检查：如果 version 字段不存在或低于最低兼容版本，则拒绝加载
        if (!script.contains("version") || !script["version"].is_number()) {
            WARN("[StrategySubSystem] Strategy '{}' rejected: missing 'version' field", strategyName);
            ifs.close();
            result._errorMessage = "missing 'version' field";
            result._state = StrategyState::Failed;
            std::lock_guard<std::mutex> lock(_failureMtx);
            _strategyStatusMap[strategyName] = result;
            return false;
        }

        int version = script["version"].get<int>();
        if (version < MIN_STRATEGY_VERSION) {
            WARN("[StrategySubSystem] Strategy '{}' rejected: version {} is below minimum required ({})",
                 strategyName, version, MIN_STRATEGY_VERSION);
            ifs.close();
            result._errorMessage = fmt::format("version {} is below minimum required ({})",
                                               version, MIN_STRATEGY_VERSION);
            result._state = StrategyState::Failed;
            std::lock_guard<std::mutex> lock(_failureMtx);
            _strategyStatusMap[strategyName] = result;
            return false;
        }

        ifs.close();
        result = InitStrategy(strategyName, script);
    } catch (const std::exception& e) {
        ifs.close();
        WARN("[InstallStrategy] Unexpected exception for '{}': {}", strategyName, e.what());
        result._errorMessage = fmt::format("Unexpected exception: {}", e.what());
    } catch (...) {
        ifs.close();
        WARN("[InstallStrategy] Unknown exception for '{}'", strategyName);
        result._errorMessage = "Unknown exception during strategy install";
    }

    if (!result._success) {
        result._state = StrategyState::Failed;
        std::lock_guard<std::mutex> lock(_failureMtx);
        _strategyStatusMap[strategyName] = result;
        return false;
    }

    return true;
}

bool StrategySubSystem::UninstallStrategy(const String& strategy) {
    if (HasStrategy(strategy)) {
        DeleteStrategy(strategy);
    }
    _agentSystem->Stop(strategy);
    return true;
}

void StrategySubSystem::Stop(const String& strategy) {
    _agentSystem->Stop(strategy);
    // 标记为 Stopped，避免 EnsureDailyReady 重新注册
    {
        std::lock_guard<std::mutex> lock(_failureMtx);
        auto it = _strategyStatusMap.find(strategy);
        if (it != _strategyStatusMap.end()) {
            it->second._state = StrategyState::Stopped;
        } else {
            StrategyStatus status;
            status._state = StrategyState::Stopped;
            _strategyStatusMap[strategy] = status;
        }
    }
    // 从日终管线中移除，避免 Stop 后仍被 MarkSymbolReady 触发 StartDaily
    std::lock_guard<std::mutex> lock(_dailyMtx);
    _dailyStrategySymbols.erase(strategy);
}

void StrategySubSystem::Train(const String& name, const Vector<symbol_t>& history, DataFrequencyType freq) {
    // auto data = _handle->PrepareData({history.begin(), history.end()}, freq);
}

void StrategySubSystem::DeleteStrategy(const String& name) {
    _strategies.erase(name);
    _strategyWarmupEpochs.erase(name);
    // 清理策略状态
    {
        std::lock_guard<std::mutex> lock(_failureMtx);
        _strategyStatusMap.erase(name);
    }
    // 清理日级执行状态，避免同一进程内重新加载策略时残留已执行标记
    {
        std::lock_guard<std::mutex> lock(_dailyMtx);
        _dailyStrategySymbols.erase(name);
    }
    // 回收策略资金
    if (_handle) {
        auto* broker = _handle->GetBrokerSubSystem();
        if (broker) {
            double reclaimed = broker->GetLedger()->Reclaim(name);
            if (reclaimed > 0) {
                INFO("[StrategySubSystem] Reclaimed {:.0f} capital from deleted strategy '{}'", reclaimed, name);
            }
        }
    }
}

void StrategySubSystem::InitStrategy(const String& strategy, const List<QNode*>& flow) {
    _agentSystem->LoadFlow(strategy, flow);
}

StrategyStatus StrategySubSystem::InitStrategy(const String& strategyName, const nlohmann::json& script) {
    StrategyStatus result;

    // 版本检查
    if (!script.contains("version") || !script["version"].is_number()) {
        result._errorMessage = "missing 'version' field";
        WARN("[StrategySubSystem] Strategy '{}' rejected: missing 'version' field", to_utf8(strategyName));
        return result;
    }
    int version = script["version"].get<int>();
    if (version < MIN_STRATEGY_VERSION) {
        result._errorMessage = fmt::format("version {} is below minimum required ({})", version, MIN_STRATEGY_VERSION);
        WARN("[StrategySubSystem] Strategy '{}' rejected: version {} is below minimum required ({})",
             strategyName, version, MIN_STRATEGY_VERSION);
        return result;
    }

    // 解析策略图，同时收集滑点配置和节点配置
    SlippageConfigInfo slippageConfig;
    std::map<uint32_t, nlohmann::json> nodeConfigMap;
    auto nodes = parse_strategy_script_v2(script, _handle, &slippageConfig, &nodeConfigMap);

    // 注入 margin 配置到 SignalNode 和 PortfolioNode
    // 从策略 JSON 根路径的 "margin.allowShort" 读取，覆盖节点 params 中的 allowShort
    if (script.contains("margin") && script["margin"].is_object()) {
        const auto& margin = script["margin"];
        if (margin.contains("allowShort") && margin["allowShort"].is_boolean()) {
            bool allowShort = margin["allowShort"].get<bool>();
            for (auto& [nodeId, nodeConfig] : nodeConfigMap) {
                String nodeType = nodeConfig.value("nodeType", "");
                if (nodeType == "signal" || nodeType == "portfolio") {
                    if (!nodeConfig.contains("params")) {
                        nodeConfig["params"] = nlohmann::json::object();
                    }
                    nodeConfig["params"]["allowShort"] = {{"value", allowShort}, {"type", "boolean"}};
                    INFO("[StrategySubSystem] Injected margin.allowShort={} into {} node {}",
                         allowShort, nodeType, nodeId);
                }
            }
        }
    }

    // 注入根级 reversal_mode 到 PortfolioNode
    if (script.contains("reversal_mode") && script["reversal_mode"].is_string()) {
        String reversalMode = script["reversal_mode"].get<String>();
        for (auto& [nodeId, nodeConfig] : nodeConfigMap) {
            if (nodeConfig.value("nodeType", "") != "portfolio") continue;
            if (!nodeConfig.contains("params")) {
                nodeConfig["params"] = nlohmann::json::object();
            }
            nodeConfig["params"]["reversal_mode"] = {{"value", reversalMode}, {"type", "string"}};
            INFO("[StrategySubSystem] Injected reversal_mode={} into portfolio node {}",
                 reversalMode, nodeId);
        }
    }

    auto sorted_nodes = topo_sort(nodes);

    // 按拓扑顺序初始化节点（确保数据源节点先于下游节点初始化）
    for (auto* node: sorted_nodes) {
        auto itr = nodeConfigMap.find(node->id());
        if (itr != nodeConfigMap.end()) {
            String label = itr->second.value("label", "unknown");
            String nodeType = itr->second.value("nodeType", "unknown");
            auto failedId = node->id();
            try {
                if (!node->Init(itr->second)) {
                    String errMsg = fmt::format("Node '{}' (id={}, type={}) initialization failed",
                                                label, failedId, nodeType);
                    WARN("[InitStrategy] {}", errMsg);
                    // 清理未接管的节点，避免内存泄漏
                    // TODO: 后续可考虑对已成功 Init 的节点调用清理接口
                    for (auto* n : sorted_nodes) {
                        delete n;
                    }
                    result._errorMessage = errMsg;
                    result._failedNodeLabel = label;
                    result._failedNodeType = nodeType;
                    result._failedNodeId = failedId;
                    return result;
                }
            } catch (const std::exception& e) {
                // 节点 Init 内部抛异常时，原始 e.what() 往往只有 "map::at"
                // 这种毫无线索的信息（BackTestHandler 只能原样透传）。这里补上
                // 节点身份，让失败能直接定位到具体节点与类型。
                String errMsg = fmt::format(
                    "Node '{}' (id={}, type={}) threw during init: {}",
                    label, failedId, nodeType, e.what());
                FATAL("[InitStrategy] {}", errMsg);
                for (auto* n : sorted_nodes) {
                    delete n;
                }
                result._errorMessage = errMsg;
                result._failedNodeLabel = label;
                result._failedNodeType = nodeType;
                result._failedNodeId = failedId;
                return result;
            }
        }
    }

    // 滑点数据源：从已初始化的 QuoteInputNode 收集
    Set<contract_type> slippageSources;
    for (auto* node : sorted_nodes) {
        if (auto* quoteNode = dynamic_cast<QuoteInputNode*>(node)) {
            const auto& s = quoteNode->GetSource();
            slippageSources.insert(s.begin(), s.end());
        }
    }

    InitStrategy(strategyName, sorted_nodes);

    // 根级 trade_mode: Current / NextTrade
    {
        TradeMode tradeMode = TradeMode::Current;
        if (script.contains("trade_mode")) {
            if (script["trade_mode"].is_string()) {
                String raw = script["trade_mode"].get<String>();
                String lowered = to_lower(raw);
                if (lowered == "nexttrade") {
                    tradeMode = TradeMode::NextTrade;
                } else if (lowered == "current") {
                    tradeMode = TradeMode::Current;
                } else {
                    WARN("[StrategySubSystem] Strategy '{}' unknown trade_mode '{}', fallback to Current",
                         to_utf8(strategyName), raw);
                }
            } else {
                WARN("[StrategySubSystem] Strategy '{}' trade_mode is not string, fallback to Current",
                     to_utf8(strategyName));
            }
        }
        _agentSystem->SetStrategyTradeMode(strategyName, tradeMode);
    }

    // 配置滑点模型
    if (!slippageSources.empty() && slippageConfig.modelConfig.is_object()) {
        _handle->GetExchangeManager()->ConfigureSlippageModels(slippageSources, slippageConfig.modelConfig);
    }

    // 解析策略级影子模式标志
    if (script.contains("shadow") && script["shadow"] == true) {
        _agentSystem->SetShadowMode(strategyName);
        INFO("[StrategySubSystem] Strategy '{}' shadow mode enabled", to_utf8(strategyName));
    }

    // ── 注册策略资金到账本 ───────────────────────────────────────────
    // 首次加载时按策略配置的 capital 建立账户；已存在则保留账本里的余额，
    // 不重置为配置值。
    if (script.contains("capital") && script["capital"].is_number()) {
        double scriptCapital = script["capital"].get<double>();
        _agentSystem->SetStrategyCapital(strategyName, scriptCapital);

        auto* broker = _handle->GetBrokerSubSystem();
        if (broker) {
            auto* ledger = broker->GetLedger();
            if (!ledger->HasStrategy(strategyName)) {
                ledger->Allocate(strategyName, scriptCapital);
                INFO("[StrategySubSystem] Ledger registered for '{}': allocated={:.0f}",
                     to_utf8(strategyName), scriptCapital);
                // 立即落盘，让 mid-run 重启也能恢复
                broker->PersistLedger();
            }

            // 建立策略资金视图
            MarginConfig marginConfig;
            if (script.contains("allowShort") && script["allowShort"].is_boolean()) {
                marginConfig._allowShort = script["allowShort"].get<bool>();
            }
            broker->CreateStrategyCapital(strategyName, scriptCapital, marginConfig);

            // 两融配置（margin 段）：保证金比例、融资利率、融券费率、警戒线/平仓线
            // 来源：策略 JSON 根路径的 "margin" 对象。未配置时使用 MarginConfig 默认值。
            if (script.contains("margin") && script["margin"].is_object()) {
                const auto& margin = script["margin"];
                if (margin.contains("allowShort") && margin["allowShort"].is_boolean()) {
                    marginConfig._allowShort = margin["allowShort"].get<bool>();
                }
                if (margin.contains("marginRatio") && margin["marginRatio"].is_number()) {
                    marginConfig._initialMarginRatio = margin["marginRatio"].get<double>();
                }
                if (margin.contains("maintenanceMarginRatio") && margin["maintenanceMarginRatio"].is_number()) {
                    marginConfig._maintenanceMarginRatio = margin["maintenanceMarginRatio"].get<double>();
                }
                if (margin.contains("financingRate") && margin["financingRate"].is_number()) {
                    marginConfig._financingRate = margin["financingRate"].get<double>();
                }
                if (margin.contains("securitiesLendingRate") && margin["securitiesLendingRate"].is_number()) {
                    marginConfig._securitiesLendingRate = margin["securitiesLendingRate"].get<double>();
                }
                // 警戒线 / 平仓线（维持担保比例）。此前从未被读取，策略侧无法调整。
                // TODO(两融风控): 警戒线/平仓线目前只落进 MarginConfig，
                //   尚无任何消费方做追缴/强平判断 —— 接入风控链路后再细化分档逻辑。
                if (margin.contains("warningRatio") && margin["warningRatio"].is_number()) {
                    marginConfig._warningRatio = margin["warningRatio"].get<double>();
                }
                if (margin.contains("liquidationRatio") && margin["liquidationRatio"].is_number()) {
                    marginConfig._liquidationRatio = margin["liquidationRatio"].get<double>();
                }
                // 更新到 StrategyCapital（如果已经创建）
                if (auto* capital = broker->GetStrategyCapital(strategyName)) {
                    capital->setMarginConfig(marginConfig);
                }
                // 存储到 FlowSubsystem 供 BuildDecisionSet 使用
                _agentSystem->SetStrategyMarginConfig(strategyName, marginConfig);
            }
        }
    }

    // 读取 execution 节点的成本参数并存储到 StrategyFlowInfo 的费率档案。
    // commission（费率）/ stampDuty（印花税）/ minFee（最低佣金）/ slippage（滑点）
    // 四项构成邮件里的"预估摩擦成本"；未显式配置的项用缺省值补齐，
    // 缺省值与券商默认佣金一致（万0.9 + 卖出印花税 0.1% + 最低 5 元）。
    if (script.contains("nodes")) {
        for (const auto& node : script["nodes"]) {
            if (node.contains("data") &&
                node["data"].contains("nodeType") &&
                node["data"]["nodeType"] == "execution" &&
                node["data"].contains("params")) {
                const auto& params = node["data"]["params"];
                auto readNum = [&params](const char* key, double& out) -> bool {
                    if (!params.contains(key)) return false;
                    const auto& v = params[key];
                    if (!v.is_object() || !v.contains("value") || !v["value"].is_number()) return false;
                    out = v["value"].get<double>();
                    return true;
                };

                double commissionRate = 0.0, stampDutyRate = 0.0, minFee = 0.0, slippageRate = 0.0;
                bool hasCommission = readNum("commission", commissionRate);
                bool hasStampDuty  = readNum("stampDuty", stampDutyRate);
                bool hasMinFee     = readNum("minFee", minFee);
                bool hasSlippage   = readNum("slippage", slippageRate);

                if (hasCommission || hasStampDuty || hasMinFee || hasSlippage) {
                    // 从 margin 段读取两融费率
                    double financingRate = 0.0, securitiesLendingRate = 0.0;
                    if (script.contains("margin") && script["margin"].is_object()) {
                        const auto& margin = script["margin"];
                        if (margin.contains("financingRate") && margin["financingRate"].is_number()) {
                            financingRate = margin["financingRate"].get<double>();
                        }
                        if (margin.contains("securitiesLendingRate") && margin["securitiesLendingRate"].is_number()) {
                            securitiesLendingRate = margin["securitiesLendingRate"].get<double>();
                        }
                    }
                    CostProfile profile = CostProfile::ForStock(
                        hasCommission ? commissionRate : trading_cost::kDefaultCommissionRate,
                        hasStampDuty  ? stampDutyRate  : trading_cost::kDefaultStampDutyRate,
                        hasMinFee     ? minFee         : trading_cost::kDefaultMinFee,
                        hasSlippage   ? slippageRate   : trading_cost::kDefaultSlippageRate,
                        financingRate,
                        securitiesLendingRate);
                    _agentSystem->SetStrategyCostProfile(strategyName, profile);
                    break;  // 只取第一个 execution 节点的成本配置
                }
            }
        }
    }

    // 推断并保存预热期 epoch 数
    int warmup = InferWarmupEpochsFromConfig(script);
    _strategyWarmupEpochs[strategyName] = warmup;

    _strategies.insert(strategyName);

    // 成功加载：清除之前的失败记录，设置状态为 Active
    {
        std::lock_guard<std::mutex> lock(_failureMtx);
        _strategyStatusMap.erase(strategyName);
    }

    INFO("[StrategySubSystem] Strategy '{}'(version {}) initialized: warmup={} epochs, nodes={}",
        to_utf8(strategyName), version, warmup, sorted_nodes.size());

    result._success = true;
    result._state = StrategyState::Active;
    return result;
}

// ── 策略状态访问接口 ──

List<StrategyStatus> StrategySubSystem::GetFailedStrategies() const {
    std::lock_guard<std::mutex> lock(_failureMtx);
    List<StrategyStatus> result;
    for (auto& kv : _strategyStatusMap) {
        if (kv.second._state != StrategyState::Failed) continue;
        auto item = kv.second;
        item._name = kv.first;
        result.push_back(std::move(item));
    }
    return result;
}

std::optional<String> StrategySubSystem::GetStrategyFailureReason(const String& name) const {
    std::lock_guard<std::mutex> lock(_failureMtx);
    auto it = _strategyStatusMap.find(name);
    if (it == _strategyStatusMap.end()) {
        return std::nullopt;
    }
    return std::optional<String>(it->second._errorMessage);
}

void StrategySubSystem::ClearStrategyFailure(const String& name) {
    std::lock_guard<std::mutex> lock(_failureMtx);
    _strategyStatusMap.erase(name);
}

bool StrategySubSystem::IsStrategyStopped(const String& name) const {
    std::lock_guard<std::mutex> lock(_failureMtx);
    auto it = _strategyStatusMap.find(name);
    return it != _strategyStatusMap.end() && it->second._state == StrategyState::Stopped;
}

// ═══════════════════════════════════════════════════════════
//  日级策略执行（收盘后依赖驱动）
// ═══════════════════════════════════════════════════════════

void StrategySubSystem::EnsureDailyReady() {
    std::unique_lock<std::mutex> lock(_dailyMtx);

    String today = ToString(Now(), "%Y-%m-%d");
    if (today != _lastDailyDate) {
        _dailyReadySymbols.clear();
        // 重置所有策略的 Executed 状态（跨天）
        {
            std::lock_guard<std::mutex> statusLock(_failureMtx);
            for (auto& [name, status] : _strategyStatusMap) {
                if (status._state == StrategyState::Executed) {
                    status._state = StrategyState::Active;
                }
            }
        }
        _dailyErrors.clear();
        _lastDailyDate = today;
        _dailyInitialized = true;
        INFO("[DailyExecution] New trading day: {}, state reset", today);
    }

    // 增量注册：扫描 _strategies 中尚未注册的策略
    INFO("[DailyExecution] EnsureDailyReady: _strategies.size()={}, _dailyStrategySymbols.size()={}",
         _strategies.size(), _dailyStrategySymbols.size());

    // 收集新注册的策略，锁外订阅（避免持 _dailyMtx 调 ExchangeManager）
    Vector<std::pair<String, Set<symbol_t>>> toSubscribe;

    for (auto& name : _strategies) {
        if (_dailyStrategySymbols.count(name)) continue;  // 已注册
        if (!_agentSystem->HasManualExecuteNode(name)) continue;
        // 跳过已停止的策略
        if (IsStrategyStopped(name)) {
            INFO("[DailyExecution] Skipping stopped strategy '{}'", name);
            continue;
        }
        auto pools = GetPools(name);
        Set<symbol_t> symbols;
        for (auto sym : pools) {
            symbols.insert(sym);
        }
        if (!symbols.empty()) {
            _dailyStrategySymbols[name] = symbols;
            String symList;
            for (auto& s : symbols) { if (!symList.empty()) symList += ","; symList += get_symbol(s); }
            INFO("[DailyExecution] Registered strategy '{}': [{}]", name, symList);
            toSubscribe.emplace_back(name, pools);
        }
    }

    // 释放 _dailyMtx 后再订阅，避免锁序问题
    lock.unlock();

    // 将日终策略标的注入 ExchangeManager → TickFlowBridge，
    // 使 WriteCloseData / MarkSymbolReady 能覆盖这些标的，打破依赖死锁
    if (!toSubscribe.empty()) {
        auto* exchangeMgr = _handle ? _handle->GetExchangeManager() : nullptr;
        if (exchangeMgr) {
            for (auto& [strategy, symSet] : toSubscribe) {
                auto sources = _agentSystem->GetRequiredSources(strategy);
                exchangeMgr->SubscribeSymbols(strategy, sources, symSet);
                INFO("[DailyExecution] Subscribed {} symbols for strategy '{}' to exchange",
                     symSet.size(), strategy);
            }
        }
    }
}

void StrategySubSystem::InitDailyExecution() {
    std::lock_guard<std::mutex> lock(_dailyMtx);

    _dailyStrategySymbols.clear();

    // 从所有已加载策略中提取依赖标的（只注册日终策略，含 Manual ExecuteNode）
    for (auto& name : _strategies) {
        if (!_agentSystem->HasManualExecuteNode(name)) continue;
        // 跳过已停止的策略
        if (IsStrategyStopped(name)) continue;
        auto pools = GetPools(name);
        Set<symbol_t> symbols;
        for (auto sym : pools) {
            symbols.insert(sym);
        }
        if (!symbols.empty()) {
            _dailyStrategySymbols[name] = symbols;
        }
    }

    _dailyInitialized = true;
    INFO("[DailyExecution] Initialized: {} strategies with symbols", _dailyStrategySymbols.size());
    for (auto& [strategy, symbols] : _dailyStrategySymbols) {
        String symList;
        for (auto& s : symbols) {
            if (!symList.empty()) symList += ",";
            symList += get_symbol(s);
        }
        INFO("[DailyExecution]   {} → [{}]", strategy, symList);
    }
}

void StrategySubSystem::ResetDaily() {
    std::lock_guard<std::mutex> lock(_dailyMtx);
    _dailyReadySymbols.clear();
    // 重置所有策略的 Executed 状态
    {
        std::lock_guard<std::mutex> statusLock(_failureMtx);
        for (auto& [name, status] : _strategyStatusMap) {
            if (status._state == StrategyState::Executed) {
                status._state = StrategyState::Active;
            }
        }
    }
    _dailyErrors.clear();
    INFO("[DailyExecution] Reset daily state");
}

void StrategySubSystem::MarkSymbolReady(const symbol_t& symbol, const String& simDate) {
    std::unique_lock<std::mutex> lock(_dailyMtx);

    if (!_dailyInitialized) {
        WARN("[DailyExecution] MarkSymbolReady: not initialized, ignoring {}", get_symbol(symbol));
        return;
    }

    _dailyReadySymbols.insert(symbol);

    Vector<std::pair<String, String>> strategiesToRun;

    // 检查是否有策略的所有依赖已就绪
    for (auto& [strategy, symbols] : _dailyStrategySymbols) {
        // 检查策略状态：跳过已执行或已停止的策略
        {
            std::lock_guard<std::mutex> statusLock(_failureMtx);
            auto it = _strategyStatusMap.find(strategy);
            if (it != _strategyStatusMap.end()) {
                if (it->second._state == StrategyState::Executed || it->second._state == StrategyState::Stopped) continue;
            }
        }

        bool allReady = true;
        for (auto& sym : symbols) {
            if (!_dailyReadySymbols.count(sym)) {
                allReady = false;
                INFO("[DailyExecution]   strategy '{}': symbol '{}' not ready yet", strategy, get_symbol(sym));
                break;
            }
        }

        if (allReady) {
            INFO("[DailyExecution] All symbols ready for strategy '{}', executing", strategy);
            // 标记为已执行
            {
                std::lock_guard<std::mutex> statusLock(_failureMtx);
                auto it = _strategyStatusMap.find(strategy);
                if (it != _strategyStatusMap.end()) {
                    it->second._state = StrategyState::Executed;
                } else {
                    StrategyStatus status;
                    status._state = StrategyState::Executed;
                    _strategyStatusMap[strategy] = status;
                }
            }

            // 收集需要执行的策略，在锁外异步启动（StartDaily 是重量级同步操作）
            strategiesToRun.push_back({strategy, simDate});
        }
    }

    if (!strategiesToRun.empty()) {
        lock.unlock();  // 先释放锁，再 detach 线程
        for (auto& [strat, date] : strategiesToRun) {
            std::thread([this, strat, date]() {
                ExecuteDailyStrategy(strat, date);
            }).detach();
        }
    }
}

void StrategySubSystem::ExecuteDailyStrategy(const String& strategy, const String& simDate) {
    INFO("[DailyExecution] Executing strategy: {}", strategy);

    auto pools = GetPools(strategy);
    String dataDir = _handle->GetConfig().GetDatabasePath();
    String today = simDate.empty() ? ToString(Now(), "%Y-%m-%d") : simDate;

    // 异步执行，回调中保存决策。
    // 末参 simDate：把日终重放窗口截止到推送当天（空 = 不截断，保持原有全窗口行为），
    // 否则每次推送都会重放整段固定历史、只对数据窗最后一根 bar 决策。
    // forceReload=true：日终回放必须重读 DB。行情缓存只在首次 Login 填充，
    // 不重载就会一直跑在旧窗口上——新推送的 bar 进不了回放，daily_positions
    // 写的还是历史日期，绩效接口按当天查自然是空的。
    _agentSystem->StartDaily(strategy, pools,
        [this, strategy, dataDir, today](const DecisionSet& set) {
            INFO("[DailyExecution] Callback for '{}': status={}, {} items",
                 strategy, to_string(set._status), set._items.size());

            // 从 DecisionSet 生成日报：status、动作词、HOLD 档都来自同一份产物，
            // 不再由调用方各自拼装（拼装正是 hold_count 与 status 走样的来源）。
            auto report = DailyDecisionJson::Report::FromDecisionSet(set);
            DailyDecisionJson::saveReport(dataDir, today, report);
            INFO("[DailyExecution] Strategy {} completed: {} decisions saved",
                 strategy, report.decisions.size());

            // 记录持仓快照到 DuckDB
            time_t todayTs = FromStr(today, "%Y-%m-%d");
            recordDailyPositions(strategy, set, todayTs);

            // 日终执行不再回收资金：该策略的账本注册归 InitStrategy 所有（长生命周期），
            // 回收会注销其注册导致后续 updateAvailable 静默失效、资金永远扣不下来。
            // 若注册确由本次执行的临时上下文建立，BacktestContext 析构时会自动归还。

            // 收集错误 + 检查是否全部完成，统一发送通知
            std::lock_guard<std::mutex> dailyLock(_dailyMtx);
            if (set._status == DecisionStatus::Error) {
                String errMsg = strategy + ": " + set._error;
                _dailyErrors.push_back(errMsg);
            }

            // 统计已执行的策略数量
            size_t executedCount = 0;
            {
                std::lock_guard<std::mutex> statusLock(_failureMtx);
                for (auto& [name, s] : _strategyStatusMap) {
                    if (s._state == StrategyState::Executed) {
                        executedCount++;
                    }
                }
            }

            if (executedCount >= _dailyStrategySymbols.size() && !_dailyErrors.empty()) {
                String body = "[日终策略执行异常]\n\n";
                for (auto& e : _dailyErrors) {
                    body += "  - " + e + "\n";
                }
                body += "\n请检查行情数据是否已正确导入。";
                if (_handle) _handle->SendEmail(body);
                _dailyErrors.clear();
            }
        }, simDate, /*forceReload=*/true);
}

void StrategySubSystem::ForceExecuteAllDaily() {
    std::lock_guard<std::mutex> lock(_dailyMtx);

    if (!_dailyInitialized) return;

    for (auto& [strategy, symbols] : _dailyStrategySymbols) {
        // 检查策略状态：跳过已执行或已停止的策略
        {
            std::lock_guard<std::mutex> statusLock(_failureMtx);
            auto it = _strategyStatusMap.find(strategy);
            if (it != _strategyStatusMap.end()) {
                if (it->second._state == StrategyState::Executed) continue;
                if (it->second._state == StrategyState::Stopped) continue;
            }
        }

        WARN("[DailyExecution] Force executing strategy '{}' (not all symbols ready)", strategy);
        // 标记为已执行
        {
            std::lock_guard<std::mutex> statusLock(_failureMtx);
            auto it = _strategyStatusMap.find(strategy);
            if (it != _strategyStatusMap.end()) {
                it->second._state = StrategyState::Executed;
            } else {
                StrategyStatus status;
                status._state = StrategyState::Executed;
                _strategyStatusMap[strategy] = status;
            }
        }

        // StartDaily 内部异步执行
        ExecuteDailyStrategy(strategy);
    }
}

nlohmann::json StrategySubSystem::GetDailyStatus() const {
    std::lock_guard<std::mutex> lock(_dailyMtx);

    nlohmann::json status;
    status["initialized"] = _dailyInitialized;
    status["ready_symbols"] = nlohmann::json::array();
    status["executed_strategies"] = nlohmann::json::array();
    status["pending_strategies"] = nlohmann::json::array();

    for (auto& sym : _dailyReadySymbols) {
        status["ready_symbols"].push_back(get_symbol(sym));
    }
    // 从 _strategyStatusMap 获取已执行的策略
    {
        std::lock_guard<std::mutex> statusLock(_failureMtx);
        for (auto& [name, s] : _strategyStatusMap) {
            if (s._state == StrategyState::Executed) {
                status["executed_strategies"].push_back(name);
            }
        }
    }
    for (auto& [strategy, symbols] : _dailyStrategySymbols) {
        // 检查是否已执行
        bool executed = false;
        {
            std::lock_guard<std::mutex> statusLock(_failureMtx);
            auto it = _strategyStatusMap.find(strategy);
            if (it != _strategyStatusMap.end() && it->second._state == StrategyState::Executed) {
                executed = true;
            }
        }
        if (!executed) {
            nlohmann::json pending;
            pending["strategy"] = strategy;
            pending["required_symbols"] = nlohmann::json::array();
            pending["ready_count"] = 0;
            for (auto& sym : symbols) {
                pending["required_symbols"].push_back(get_symbol(sym));
                if (_dailyReadySymbols.count(sym)) {
                    pending["ready_count"] = pending["ready_count"].get<int>() + 1;
                }
            }
            pending["total_count"] = static_cast<int>(symbols.size());
            status["pending_strategies"].push_back(pending);
        }
    }

    return status;
}

void StrategySubSystem::recordDailyPositions(
    const String& strategy,
    const DecisionSet& set,
    time_t date) {

    std::vector<DailyPositionRecord> records;

    if (!set._positionSnapshots.empty()) {
        // 逐 bar 快照：daily_positions 要的是连续的持仓序列。
        // 之前只按最终决策写一条，HOLD 日直接断档，
        // 绩效接口既拿不到数据、也凑不满"至少两个交易日"。
        for (const auto& snap : set._positionSnapshots) {
            if (snap._position <= 0) continue;   // 空仓日不落快照：组合市值 0 会污染净值序列
            if (snap._closePrice <= 0) continue; // 收盘价缺失的行同样会污染序列
            DailyPositionRecord rec;
            rec.strategy = strategy;
            rec.symbol = snap._symbol;
            rec.date = snap._date;
            rec.position = snap._position;
            rec.close_price = snap._closePrice;
            records.push_back(rec);
        }
    } else {
        // 回退：没有快照序列时按最终决策写一条（保持旧行为）
        auto& positions = _strategyPositions[strategy];
        for (const auto& it : set._items) {
            symbol_t sym = it._symbol;

            if (it._action == TradeAction::BUY) {
                // PortfolioNode 产出的 quantity 是目标持仓（绝对量），不是增量
                positions[sym] = it._quantity;
            } else if (it._action == TradeAction::SELL) {
                positions[sym] = 0;
            }
            // HOLD: 持仓不变，不写入 DailyPosition（避免被统计为交易）

            // 只有持仓变化时才写入 DuckDB 快照
            if (it._action == TradeAction::BUY || it._action == TradeAction::SELL) {
                DailyPositionRecord rec;
                rec.strategy = strategy;
                rec.symbol = sym;
                rec.date = date;
                rec.position = positions[sym];
                // 写真实收盘价，不写计划目标价：
                // 此前这里写的是 target_price（决策时定的价格），
                // 下游 StrategyTradeHandler / StrategyRiskHandler 拿它当市价用，
                // 整套风险指标和交易流水 API 建立在"计划目标价"之上。
                rec.close_price = it._closePrice > 0 ? it._closePrice : it._price;
                records.push_back(rec);
            }
        }
    }

    // 批量写入：一次事务 + 分块多行 INSERT。
    // 日终回放一轮要落几十条快照，逐行 INSERT 每行一次执行（实测 63 行 ≈ 0.69s），
    // 这段延迟正好卡在"决策可见到持仓落库"之间。
    DecisionDB::instance().insertDailyPositions(records);
    int written = static_cast<int>(records.size());

    // 落库日期来自每根 bar（snap._date），不是 date 参数（归属日）。
    // 两者只在回放窗口正确时一致；不一致就说明回放跑的是旧数据，
    // 日志必须把真实日期范围打出来，否则"日志说今天、库里写历史"会把问题藏住。
    time_t minDate = 0, maxDate = 0;
    for (const auto& snap : set._positionSnapshots) {
        if (snap._position <= 0 || snap._closePrice <= 0) continue;
        if (minDate == 0 || snap._date < minDate) minDate = snap._date;
        if (snap._date > maxDate) maxDate = snap._date;
    }
    INFO("[DailyExecution] Recorded {} position snapshot(s) for strategy '{}' on {} (bar dates {} .. {})",
         written, strategy, ToString(date, "%Y-%m-%d"),
         minDate ? ToString(minDate, "%Y-%m-%d") : String("-"),
         maxDate ? ToString(maxDate, "%Y-%m-%d") : String("-"));
}
