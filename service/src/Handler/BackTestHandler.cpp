#include "Handler/BackTestHandler.h"
#include "Util/MultipartHelper.h"
#include "AgentSubSystem.h"
#include "Bridge/SIM/StockHistorySimulation.h"
#include "Bridge/SIM/ETFHistorySimulation.h"
#include "Bridge/exchange.h"
#include "BrokerSubSystem.h"
#include "ExchangeManager.h"
#include "Util/system.h"
#include "Util/datetime.h"
#include "Util/provenance.h"
#include "json.hpp"
#include "server.h"
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>
#include <variant>
#include <algorithm>
#include <atomic>
#include "Strategy.h"
#include "Util/string_algorithm.h"
#include "std_header.h"
#include "nng/nng.h"
#include "AgentSubSystem.h"

namespace {

// 资金注册作用域守卫。
// 回测入口在创建回测上下文之前就先向资金池申请资金，而这两步之间还有图验证、
// 策略初始化等多个可能提前 return 的校验；任何一个提前返回都会让资金被永久占用。
// 用法：allocate 成功后 arm()，所有权交给回测上下文后 dismiss()。
class CapitalScopeGuard {
public:
    CapitalScopeGuard() = default;
    ~CapitalScopeGuard() {
        if (_owned && _pool) {
            double reclaimed = _pool->Reclaim(_strategy);
            INFO("[Backtest] Released {:.0f} capital for '{}' (aborted before context creation)",
                 reclaimed, _strategy);
        }
    }
    CapitalScopeGuard(const CapitalScopeGuard&) = delete;
    CapitalScopeGuard& operator=(const CapitalScopeGuard&) = delete;

    // 接管一笔已 allocate 成功的资金注册，作用域退出时归还
    void arm(LedgerStore* pool, const String& strategy) {
        _pool = pool;
        _strategy = strategy;
        _owned = true;
    }

    // 所有权已移交给回测上下文（BacktestContext 析构时归还），本守卫不再处理
    void dismiss() { _owned = false; }

private:
    LedgerStore* _pool = nullptr;
    String _strategy;
    bool _owned = false;
};

// 特征计算节点类型集合（快速模式下会被 CacheFeatureNode 替换）
const Set<String> FEATURE_NODE_TYPES = {
    "emd", "cusum", "function", "formula", "breakout", "hmm"
};

// 从 feature_cache CSV 头部提取 symbol 列表
// CSV 列名格式: date,{exchange}.{code}.{feature},...
// 返回去重的 symbol 集合（如 {"sh.600111", "sz.000100", ...}）
static Set<String> ExtractSymbolsFromCsv(const String& csvPath) {
    Set<String> symbols;
    std::ifstream csvFile(csvPath);
    if (!csvFile.is_open()) return symbols;

    String headerLine;
    if (!std::getline(csvFile, headerLine)) return symbols;

    std::istringstream ss(headerLine);
    String col;
    while (std::getline(ss, col, ',')) {
        auto firstDot = col.find('.');
        if (firstDot == String::npos) continue;
        auto secondDot = col.find('.', firstDot + 1);
        if (secondDot == String::npos) continue;
        String symbol = col.substr(0, secondDot);
        if (symbol.size() > 3 && (symbol.substr(0, 3) == "sh." || symbol.substr(0, 3) == "sz.")) {
            symbols.insert(symbol);
        }
    }
    return symbols;
}

// 从策略图里取 XGBoost 节点的 modelFile（provenance 记录模型身份用）
static String findXgbModelFile(const nlohmann::json& script) {
    if (!script.contains("nodes") || !script["nodes"].is_array()) return String();
    for (const auto& node : script["nodes"]) {
        if (!node.is_object() || !node.contains("data")) continue;
        const auto& data = node["data"];
        if (!data.is_object() || data.value("nodeType", "") != "xgboost") continue;
        if (!data.contains("params") || !data["params"].is_object()) continue;
        const auto& p = data["params"];
        if (!p.contains("modelFile")) continue;
        const auto& mf = p["modelFile"];
        if (mf.is_string()) return mf.get<String>();
        if (mf.is_object() && mf.contains("value") && mf["value"].is_string()) {
            return mf["value"].get<String>();
        }
    }
    return String();
}

// 快速回测模式：重写策略图 JSON
// 1. 找到 XGBoost 节点
// 2. 收集其所有上游特征节点（通过 edges 遍历）
// 3. 从 nodes/edges 中剔除特征节点（保留 QuoteInputNode）
// 4. 插入 CacheFeatureNode，连接到 XGBoost
// 5. 如有 modelPath，覆盖 XGBoost 的 modelFile 参数
void RewriteScriptForFastMode(nlohmann::json& script, const String& cachePath, const String& modelPath) {
    JSON_RETURN_IF_MISSING(script, "nodes");
    JSON_RETURN_IF_MISSING(script, "edges");

    auto& nodes = script["nodes"];
    auto& edges = script["edges"];

    // 1. 找 XGBoost 节点 ID
    String xgbNodeId;
    for (auto& node : nodes) {
        JSON_SKIP_IF_MISSING(node, "id");
        String nodeType = node.contains("data") ? node["data"].value("nodeType", "") : "";
        if (nodeType == "xgboost") {
            xgbNodeId = node["id"].get<std::string>();
            break;
        }
    }
    if (xgbNodeId.empty()) {
        WARN("[RewriteForFastMode] no XGBoost node found, skipping");
        return;
    }

    // 2. 通过 edges 找 XGBoost 的所有上游节点 ID
    Set<String> upstreamIds;
    for (auto& edge : edges) {
        String target = edge.value("target", "");
        if (target == xgbNodeId) {
            upstreamIds.insert(edge.value("source", ""));
        }
    }

    // 3. 标记要删除的节点（只删特征节点，保留 input 节点）
    Set<String> nodesToRemove;
    for (auto& node : nodes) {
        JSON_SKIP_IF_MISSING(node, "id");
        String nodeId = node["id"].get<std::string>();
        String nodeType = node.contains("data") ? node["data"].value("nodeType", "") : "";
        if (upstreamIds.count(nodeId) && FEATURE_NODE_TYPES.count(nodeType)) {
            nodesToRemove.insert(nodeId);
        }
    }
    // 递归向上：特征节点的上游如果也是特征节点，也要删除
    bool changed = true;
    while (changed) {
        changed = false;
        for (auto& edge : edges) {
            String target = edge.value("target", "");
            String source = edge.value("source", "");
            if (nodesToRemove.count(target)) {
                for (auto& n : nodes) {
                    if (!n.contains("id")) continue;
                    String nid = n["id"].get<std::string>();
                    if (nid == source) {
                        String nt = n.contains("data") ? n["data"].value("nodeType", "") : "";
                        if (FEATURE_NODE_TYPES.count(nt) && !nodesToRemove.count(source)) {
                            nodesToRemove.insert(source);
                            changed = true;
                        }
                    }
                }
            }
        }
    }

    // 4. 删除特征节点
    auto newNodesEnd = std::remove_if(nodes.begin(), nodes.end(), [&](const nlohmann::json& n) {
        if (!n.contains("id")) return false;
        return nodesToRemove.count(n["id"].get<std::string>()) > 0;
    });
    nodes.erase(newNodesEnd, nodes.end());

    // 5. 删除涉及被删节点的边
    auto newEdgesEnd = std::remove_if(edges.begin(), edges.end(), [&](const nlohmann::json& e) {
        return nodesToRemove.count(e.value("source", "")) || nodesToRemove.count(e.value("target", ""));
    });
    edges.erase(newEdgesEnd, edges.end());

    // 6. 插入 CacheFeatureNode
    String cacheNodeId = "9999";
    nlohmann::json cacheNode = {
        {"id", cacheNodeId},
        {"type", "custom"},
        {"position", {{"x", 0}, {"y", 0}}},
        {"data", {
            {"nodeType", "cache_feature"},
            {"label", "缓存特征"},
            {"params", {
                {"cache_path", {{"value", cachePath}}}
            }}
        }}
    };
    nodes.push_back(cacheNode);

    // 7. 插入边：CacheFeatureNode → XGBoostNode
    nlohmann::json cacheEdge = {
        {"id", "e" + cacheNodeId + "->" + xgbNodeId},
        {"source", cacheNodeId},
        {"target", xgbNodeId},
        {"sourceHandle", "output"},
        {"targetHandle", "input"}
    };
    edges.push_back(cacheEdge);

    // 8. 覆盖 XGBoost 的 modelFile（如果提供了 modelPath）
    // modelPath 应为逻辑路径（如 experiments/xxx.json），XGBoostNode 内部拼接 {dbPath}/models/ 前缀
    if (!modelPath.empty()) {
        for (auto& node : nodes) {
            if (node["id"].get<std::string>() == xgbNodeId) {
                node["data"]["params"]["modelFile"]["value"] = modelPath;
                break;
            }
        }
    }

    // 9. 从 feature_cache CSV 提取 symbol 列表，注入 XGBoost 节点 params
    //    快速模式下 CacheFeatureNode 替代了整个上游子图，discoverUpstreamSymbols() 无法找到 QuoteInputNode，
    //    需要显式传递 symbol 列表供 XGBoostNode Init 使用
    if (!cachePath.empty()) {
        auto symbols = ExtractSymbolsFromCsv(cachePath);
        if (!symbols.empty()) {
            nlohmann::json symArray = nlohmann::json::array();
            for (auto& s : symbols) symArray.push_back(s);
            for (auto& node : nodes) {
                if (node["id"].get<std::string>() == xgbNodeId) {
                    node["data"]["params"]["fast_mode_symbols"] = symArray;
                    break;
                }
            }
            INFO("[RewriteForFastMode] injected {} symbols from CSV into XGBoost({})", symbols.size(), xgbNodeId);
        }
    }

    INFO("[RewriteForFastMode] removed {} feature nodes, inserted CacheFeatureNode -> XGBoost({})",
         nodesToRemove.size(), xgbNodeId);
}

} // anonymous namespace

BackTestHandler::BackTestHandler(Server* server):HttpHandler(server) {

}

void BackTestHandler::post(const httplib::Request& req, httplib::Response& res) {
    // 1. 解析请求参数（支持 JSON 和 multipart 两种格式）
    nlohmann::json script;
    nlohmann::json params;
    bool useValidate = true;
    bool isMultipart = req.is_multipart_form_data();
    if (isMultipart) {
        String mpName;
        String errMsg;
        if (!ParseMultipartScript(req, script, mpName, errMsg)) {
            WARN("[Backtest] multipart 解析失败: {}", errMsg);
            res.status = 400;
            nlohmann::json err;
            err["message"] = errMsg;
            res.set_content(err.dump(), "application/json");
            return;
        }
        // 上传模型文件到 production 目录
        String strategyNameForModel = script.value("name", "unknown");
        // 尽早打出策略身份：下面几条失败路径都直接 return，走不到 Provenance 那行，
        // 没有这条日志就无法从服务日志判断失败的是哪个脚本。
        INFO("[Backtest] multipart 解析成功: name='{}' id='{}'",
             strategyNameForModel, script.value("id", ""));
        String modelErrMsg;
        if (!ValidateXGBoostModelPaths(script, strategyNameForModel, modelErrMsg)) {
            WARN("[Backtest] XGBoost 模型路径校验失败: {}", modelErrMsg);
            res.status = 400;
            nlohmann::json err;
            err["message"] = modelErrMsg;
            res.set_content(err.dump(), "application/json");
            return;
        }
        String dbPath = _server->GetConfig().GetDatabasePath();
        if (!WriteMultipartModelFiles(req, strategyNameForModel, dbPath, modelErrMsg)) {
            WARN("[Backtest] 模型文件写入失败: {}", modelErrMsg);
            res.status = 500;
            nlohmann::json err;
            err["message"] = modelErrMsg;
            res.set_content(err.dump(), "application/json");
            return;
        }
    } else {
        try {
            params = nlohmann::json::parse(req.body);
        } catch (const nlohmann::json::parse_error& e) {
            WARN("[Backtest] 请求体 JSON 解析失败: {}", e.what());
            res.status = 400;
            res.set_content(R"({"message": "Invalid JSON format"})", "application/json");
            return;
        }

        String strScript = params.value("script", "");
        if (strScript.empty()) {
            WARN("[Backtest] 请求体缺少 script 字段");
            res.status = 400;
            res.set_content(R"({"message": "Script is empty"})", "application/json");
            return;
        }

        try {
            script = nlohmann::json::parse(strScript);
        } catch (const nlohmann::json::parse_error& e) {
            WARN("[Backtest] script 字段 JSON 解析失败: {}", e.what());
            res.status = 400;
            String msg = R"({"message": "Script parse error: )" + String(e.what()) + R"("})";
            res.set_content(msg.c_str(), "application/json");
            return;
        }
        useValidate = params.value("validate", true);
    }

    // === 快速回测模式：检测 feature_cache 字段 ===
    // JSON 模式从 params 读取；multipart 模式从 script 顶层字段读取
    String featureCache = isMultipart ? script.value("feature_cache", "") : params.value("feature_cache", "");
    String modelPath = isMultipart ? script.value("model_path", "") : params.value("model_path", "");

    // 指纹必须在快速模式重写图**之前**算：它标识用户 authored 的那张图。
    // 重写后再算一份 effective_hash，标识实际被执行的图（两者不同即说明走了 cache 路径）。
    const prov::StrategyFingerprint strategyFp = prov::fingerprintStrategy(script);

    // 回测一开始就把策略身份写进日志：翻日志找"某次回测跑的哪一版策略"时，
    // 用这次 hash 与 scripts/.history/{name}/{hash 前 16 位}.json 直接对上原文。
    // hash 是语义值指纹（不含 name/id/排版），因此同名不同版也能区分。
    INFO("[Backtest][Provenance] strategy='{}' id='{}' hash={} shape={} nodes={} edges={} mode={}",
         script.value("name", ""), script.value("id", ""),
         strategyFp.hash, strategyFp.shapeDigest, strategyFp.nodeCount, strategyFp.edgeCount,
         featureCache.empty() ? "compute" : "cache");
    if (!strategyFp.err.empty()) {
        WARN("[Backtest][Provenance] fingerprint unavailable: {}", strategyFp.err);
    }

    if (!featureCache.empty()) {
        INFO("[Backtest] Fast mode: feature_cache='{}', model_path='{}'", featureCache, modelPath);
        RewriteScriptForFastMode(script, featureCache, modelPath);
    }
    const String effectiveHash = prov::fingerprintStrategy(script).hash;
    if (!featureCache.empty()) {
        INFO("[Backtest][Provenance] effective_hash={} (快速模式重写后实际执行的图)", effectiveHash);
    }

    String strategyName = script.value("id", "unknown");
    INFO("[Backtest] Starting backtest for strategy: {}", strategyName);
    double rss_start = getProcessRSS();
    INFO("[Backtest][RSS] start: {:.1f} MB", rss_start);

    // 解析策略资金配置
    // 缺省 / <=0 都表示「自动分配」：必须在进账本之前换算成具体额度。
    // LedgerStore::Allocate 会把账户现金直接覆盖成传入值（传 0 就得到一个 0 现金账户），
    // 之后 PortfolioNode 的买入预算恒为 0 → qty=0 被 `quantity < 100` 丢弃 → 整轮零成交。
    double strategyCapital = 0.0;
    if (script.contains("capital") && script["capital"].is_number()) {
        strategyCapital = script["capital"].get<double>();
    }
    const double effectiveCapital =
        strategyCapital > 0 ? strategyCapital : BACKTEST_INITIAL_CAPITAL;

    // 从资金池分配资金
    auto* broker = _server->GetBrokerSubSystem();
    auto* pool = broker ? broker->GetLedger() : nullptr;
    CapitalScopeGuard capitalGuard;
    if (pool) {
        if (!pool->Allocate(strategyName, effectiveCapital)) {
            WARN("[Backtest] 资金分配失败: strategy='{}' 需要 {:.0f}，可用资金不足",
                 strategyName, effectiveCapital);
            res.status = 400;
            String msg = R"({"message": "资金分配失败，可用资金不足"})";
            res.set_content(msg.c_str(), "application/json");
            return;
        }
        strategyCapital = pool->GetAllocated(strategyName);
        capitalGuard.arm(pool, strategyName);
        INFO("[Backtest] Capital allocated to {}: {:.0f}", strategyName, strategyCapital);
    }

    // 获取 SSE socket 用于推送进度
    nng_socket sse_sock = _server->GetSocket();

    auto strategySys = _server->GetStrategySystem();
    if (!std::filesystem::exists("scripts")) {
        WARN("[Backtest] scripts 目录不存在（cwd={}），无法加载策略", std::filesystem::current_path().string());
        res.status = 404;
        res.set_content(R"({"message": "Strategy directory not found."})", "application/json");
        return;
    }

    // 收集策略图中所有需要的数据源
    Set<contract_type> requiredSources = collectRequiredSources(script);

    // 使用 ExchangeManager 统一协调
    auto exchangeMgr = _server->GetExchangeManager();
    if (!exchangeMgr) {
        WARN("[Backtest] ExchangeManager 不可用");
        res.status = 400;
        res.set_content(R"({"message": "ExchangeManager not available."})", "application/json");
        return;
    }

    // 2.5 验证策略图的完整性（回测前必须验证）
    if (useValidate) {
        auto [validateSuccess, validateErrorMsg] = _server->ValidateStrategyConfig(script);
        if (!validateSuccess) {
            WARN("[Backtest] 策略图验证失败: strategy='{}' {}", strategyName, validateErrorMsg);
            res.status = 400;
            String msg = R"({"message": "策略图验证失败: )" + String(validateErrorMsg) + R"("})";
            res.set_content(msg.c_str(), "application/json");
            return;
        }
    }

    // 2.6 解析回测时间范围（可选）
    //     每次回测都显式设置/重置，避免上一次回测的范围残留到本次（HistorySimulation 是长驻单例）。
    //     语义：backtest.start = 交易起点（数据窗仍保留完整历史用于特征预热），backtest.end = 数据结束。
    if (script.contains("backtest") && script["backtest"].contains("start") && script["backtest"].contains("end")) {
        String startStr = script["backtest"]["start"].get<std::string>();
        String endStr = script["backtest"]["end"].get<std::string>();

        time_t startT = FromStr(startStr, "%Y-%m-%d");
        time_t endT = FromStr(endStr, "%Y-%m-%d");

        if (startT > 0 && endT > 0 && endT > startT) {
            exchangeMgr->SetBacktestTimeRange(startT, endT);
            INFO("[Backtest] Trading range configured: {} ~ {}", startStr, endStr);
        } else {
            exchangeMgr->ClearBacktestTimeRange();
            WARN("[Backtest] Invalid time range: {} ~ {}, using full data range", startStr, endStr);
        }
    } else {
        // 策略未配置范围 → 显式清除，否则会继承上一次回测的残留配置
        exchangeMgr->ClearBacktestTimeRange();
    }

    INFO("[Backtest] Strategy graph validation passed for: {}", strategyName);

    // 3. 初始化策略
    if (strategySys->HasStrategy(strategyName)) {
        strategySys->DeleteStrategy(strategyName);
    }

    StrategyStatus initResult;
    try {
        initResult = strategySys->InitStrategy(strategyName, script);
    } catch (const std::exception& e) {
        res.status = 500;
        String msg = R"({"message": "Failed to initialize strategy: )" + String(e.what()) + R"("})";
        res.set_content(msg.c_str(), "application/json");
        WARN("{}", msg);
        return;
    }
    if (!initResult._success) {
        String msg = R"({"message": "Failed to initialize strategy: )" + initResult._errorMessage + R"("})";
        res.status = 500;
        res.set_content(msg.c_str(), "application/json");
        WARN("[Backtest] InitStrategy failed for '{}': {}", strategyName, initResult._errorMessage);
        return;
    }
    INFO("[Backtest][RSS] after InitStrategy: {:.1f} MB", getProcessRSS());

    // 启动需要的 Exchange
    INFO("[Backtest] StartRequiredExchanges (sources={})...", requiredSources.size()); fflush(stdout);
    exchangeMgr->StartRequiredExchanges(requiredSources);
    INFO("[Backtest][RSS] after LoadData: {:.1f} MB", getProcessRSS());

    // 4. 执行回测（多线程版本）
    // 获取策略的标的列表
    auto symbols = strategySys->GetPools(strategyName);
    INFO("[Backtest] GetPools returned {} symbols", symbols.size()); fflush(stdout);

    // 使用 ExchangeManager 创建多 Exchange 回测上下文
    // 必须与上面进账本的额度同源：账本里存的是 effectiveCapital，
    // 这里再算一次 fallback 会让「账本现金」和「上下文初始资金」分叉。
    double initialCapital = effectiveCapital;
    INFO("[Backtest] CreateMultiContext (capital={:.0f})...", initialCapital); fflush(stdout);
    run_id_t runId = exchangeMgr->CreateMultiContext(strategyName, symbols, initialCapital,
                                                     /*ownsCapital=*/true);
    INFO("[Backtest] CreateMultiContext done, runId={}", runId); fflush(stdout);
    // 主上下文已接管资金注册，由其析构时归还；守卫不再负责（runId==0 表示没有创建上下文）
    if (runId != 0) {
        capitalGuard.dismiss();
    }

    // 发送进度 (带 run_id)
    SendSSE(sse_sock, "backtest_progress", {{"strategy", strategyName}, {"run_id", std::to_string(runId)}, {"progress", "0.000000"}, {"message", "开始执行回测"}});

    // 启动回测工作线程
    auto* flowSubsystem = strategySys->GetFlowSubsystem();
    if (!flowSubsystem) {
        WARN("[Backtest] FlowSubsystem 不可用: strategy='{}'", strategyName);
        res.status = 500;
        res.set_content(R"({"message": "FlowSubsystem not available."})", "application/json");
        return;
    }

    // 启动工作线程（使用 exchangeMgr 协调多 Exchange stepForward）
    flowSubsystem->StartBacktestWithExchangeMgr(strategyName, runId, exchangeMgr);

    // 5. 等待回测完成（带进度推送）
    double lastProgress = 0.0;

    // 启动后台线程推送进度
    std::atomic<bool> pushRunning{true};
    std::thread pushThread([this, exchangeMgr, &strategyName, &lastProgress, &pushRunning, runId]() {
        // 推送线程自己创建/关闭 SSE socket（GetSocket() 是 thread_local）
        ScopedSocket pushSock(Server::GetSocket());
        while (pushRunning && !_server->IsExit()) {
            double progress = exchangeMgr->GetProgress(strategyName);
            if (progress >= 0 && progress - lastProgress >= 0.01) {
                String msg = fmt::format("处理进度：{:.1f}%", progress * 100);
                SendSSE(pushSock.get(), "backtest_progress", {{"strategy", strategyName}, {"run_id", std::to_string(runId)}, {"progress", std::to_string(0.1 + progress * 0.5)}, {"message", msg}});
                lastProgress = progress;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
    });

    // 等待回测完成（通过检查 FlowSubsystem 的运行状态）
    int waitCount = 0;
    while (!_server->IsExit()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        // 检查回测是否完成
        if (!flowSubsystem->IsRunning(strategyName)) {
            INFO("Backtest completed for strategy {}", strategyName);
            break;
        }
        // 简单等待 5 分钟超时
        if (++waitCount > 3000) {  // 3000 * 100ms = 300s
            WARN("Backtest timeout for strategy {}", strategyName);
            break;
        }
    }
    
    // 策略资金由回测上下文析构时自动归还，此处不再显式回收

    INFO("[Backtest][RSS] after backtest loop: {:.1f} MB", getProcessRSS());

    // 停止推送线程
    pushRunning = false;
    pushThread.join();

    // 检查回测过程中是否有节点错误
    String lastError = flowSubsystem->GetLastError(strategyName);
    if (!lastError.empty()) {
        SendSSE(sse_sock, "backtest_error", {{"strategy", strategyName}, {"run_id", std::to_string(runId)}, {"error", lastError}});
        WARN("[Backtest] Node error: {}", lastError);
    }

    // 确保最终进度推送
    if (lastProgress < 1.0) {
        String msg = lastError.empty() ? "回测执行完成" : "回测执行出错: " + lastError;
        SendSSE(sse_sock, "backtest_progress", {{"strategy", strategyName}, {"run_id", std::to_string(runId)}, {"progress", "0.700000"}, {"message", msg}});
    }
    exchangeMgr->StopRequiredExchanges(requiredSources);
    INFO("[Backtest][RSS] after StopExchanges: {:.1f} MB", getProcessRSS());
    SendSSE(sse_sock, "backtest_progress", {{"strategy", strategyName}, {"run_id", std::to_string(runId)}, {"progress", "0.800000"}, {"message", "PersistTrades"}});

    // 6. 收集结果
    nlohmann::json results;
    auto& features = results["features"];
    features = nlohmann::json::object();  // 确保 features 始终为 object（无交易时也为 {}，而非 null）
    auto brokerSystem = _server->GetBrokerSubSystem();
    auto indicators = strategySys->GetIndicators(strategyName);

    // 将指标转换为 JSON（只处理 float 类型的指标）
    for (auto& item: indicators) {
        String key(brokerSystem->GetIndicatorName(item.first));
        if (item.second.index() == 0) { // float 类型
            features[key] = std::get<float>(item.second);
        }
    }

    // 持久化交易记录
    brokerSystem->PersistTrades(runId);

    // 7. 获取交易记录并按时间排序（使用 runId 过滤）
    for (auto& symbol: symbols) {
        auto str = get_symbol(symbol);
        auto trades = brokerSystem->GetHistoryTrades(runId, symbol);

        // 收集该股票的所有交易
        std::vector<std::pair<int64_t, nlohmann::json>> buyTrades;
        std::vector<std::pair<int64_t, nlohmann::json>> sellTrades;

        for (const auto& trans: trades) {
            String side = (trans._order._side == 0 ? "buy" : "sell");
            for (const auto& report: trans._deal._reports) {
                nlohmann::json item = {str, report._time, report._quantity, report._price};
                if (side == "buy") {
                    buyTrades.emplace_back(report._time, item);
                } else {
                    sellTrades.emplace_back(report._time, item);
                }
            }
        }

        // 按时间排序
        std::sort(buyTrades.begin(), buyTrades.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });
        std::sort(sellTrades.begin(), sellTrades.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });

        // 添加到结果
        for (auto& pr: buyTrades) {
            results["buy"].emplace_back(std::move(pr.second));
        }
        for (auto& pr: sellTrades) {
            results["sell"].emplace_back(std::move(pr.second));
        }
    }

    // 8. 确保 buy 和 sell 字段存在（即使为空数组）
    if (!results.contains("buy")) {
        results["buy"] = nlohmann::json::array();
    }
    if (!results.contains("sell")) {
        results["sell"] = nlohmann::json::array();
    }

    // 9. 添加回测概要信息
    // 从 _collections 中提取性能指标（可能存储为 float(index 0) 或 List<float>(index 1)）
    float sharp_val = 0, annual_return_val = 0, total_return_val = 0;
    float max_drawdown_val = 0, win_rate_val = 0, calmar_val = 0;
    float annual_vol_val = 0;
    for (auto& item : indicators) {
        float val = 0;
        if (item.second.index() == 0) {
            val = std::get<float>(item.second);
        } else {
            // List<float> 取最后一个值（最新值）
            auto& lst = std::get<1>(item.second);
            if (!lst.empty()) val = lst.back();
        }
        switch (item.first) {
        case StatisticIndicator::Sharp:
        case StatisticIndicator::AnualSharp:
            sharp_val = val; break;
        case StatisticIndicator::AnualReturn: annual_return_val = val; break;
        case StatisticIndicator::TotalReturn: total_return_val = val; break;
        case StatisticIndicator::MaxDrawDown: max_drawdown_val = val; break;
        case StatisticIndicator::WinRate: win_rate_val = val; break;
        case StatisticIndicator::Calmar: calmar_val = val; break;
        case StatisticIndicator::AnnualVol: annual_vol_val = val; break;
        default: break;
        }
    }
    results["summary"] = {
        {"strategy_name", strategyName},
        {"buy_count", results["buy"].size()},
        {"sell_count", results["sell"].size()},
        {"indicator_count", features.size()},
        {"sharp", sharp_val},
        {"annual_return", annual_return_val},
        {"annual_volatility", annual_vol_val},
        {"total_return", total_return_val},
        {"max_drawdown", max_drawdown_val},
        {"win_rate", win_rate_val},
        {"calmar_ratio", calmar_val}
    };
    SendSSE(sse_sock, "backtest_progress", {{"strategy", strategyName}, {"run_id", std::to_string(runId)}, {"progress", "0.900000"}, {"message", "add summary"}});

    // === 10. 收集每日收益率数据（从 FlowSubsystem 获取，此时 context 已被销毁）===
    {
        auto dailyReturnsData = flowSubsystem->GetBacktestDailyReturns(strategyName);
        INFO("[Backtest] GetBacktestDailyReturns: dates={}, returns={}",
             dailyReturnsData.dates.size(), dailyReturnsData.returns.size());
        if (!dailyReturnsData.returns.empty() && !dailyReturnsData.dates.empty()) {
            nlohmann::json dailyReturnsArray = nlohmann::json::array();
            nlohmann::json dailyDatesArray = nlohmann::json::array();

            // dates[i] 与 returns[i] 必须是同一根 bar，取两者较小长度保证一一对应
            const size_t count = std::min(dailyReturnsData.returns.size(), dailyReturnsData.dates.size());
            for (size_t i = 0; i < count; ++i) {
                dailyReturnsArray.emplace_back(dailyReturnsData.returns[i]);
                dailyDatesArray.emplace_back(dailyReturnsData.dates[i]);
            }

            results["daily_returns"] = std::move(dailyReturnsArray);
            results["daily_dates"] = std::move(dailyDatesArray);

            INFO("[Backtest] Daily returns collected: {} data points", dailyReturnsData.returns.size());
        }
    }

    // === 10b. 收集 ProtectionNode 风控触发事件 ===
    {
        auto protEvents = flowSubsystem->GetProtectionEvents(strategyName);
        if (!protEvents.empty()) {
            nlohmann::json eventsArray = nlohmann::json::array();
            for (const auto& evt : protEvents) {
                nlohmann::json item;
                item["bar"] = evt._bar_index;
                item["datetime"] = evt._datetime;
                item["symbol"] = get_symbol(evt._symbol);
                item["type"] = to_string(evt._type);
                item["entry_price"] = evt._entry_price;
                item["current_price"] = evt._current_price;
                item["quantity"] = evt._quantity;
                eventsArray.emplace_back(std::move(item));
            }
            results["protection_events"] = std::move(eventsArray);
            INFO("[Backtest] Protection events collected: {}", protEvents.size());
        }
    }

    // === 10c. 摩擦成本 ===
    {
        auto indicatorValue = [&indicators](StatisticIndicator ind) -> double {
            for (const auto& item : indicators) {
                if (item.first != ind) continue;
                if (item.second.index() == 0) return std::get<float>(item.second);
                const auto& lst = std::get<1>(item.second);
                if (!lst.empty()) return lst.back();
            }
            return 0.0;
        };

        nlohmann::json friction;
        friction["total"] = indicatorValue(StatisticIndicator::FrictionTotal);
        friction["commission"] = indicatorValue(StatisticIndicator::FrictionCommission);
        friction["stamp_duty"] = indicatorValue(StatisticIndicator::FrictionStampDuty);
        friction["slippage"] = indicatorValue(StatisticIndicator::FrictionSlippage);
        friction["ratio_to_capital"] = indicatorValue(StatisticIndicator::FrictionRatio);
        friction["per_trade"] = indicatorValue(StatisticIndicator::FrictionPerTrade);
        friction["drag_cost_to_return"] = indicatorValue(StatisticIndicator::DragCostToReturn);
        friction["trade_count"] = indicatorValue(StatisticIndicator::TradeCount);

        friction["holding_cost"] = indicatorValue(StatisticIndicator::HoldingCostTotal);
        friction["holding_cost_ratio"] = indicatorValue(StatisticIndicator::HoldingCostRatio);
        friction["holding_cost_to_return"] = indicatorValue(StatisticIndicator::HoldingCostToReturn);

        const CostProfile profile = flowSubsystem->GetStrategyCostProfile(strategyName);
        nlohmann::json profileJson;
        profileJson["known"] = profile.known();
        profileJson["commission_rate"] = profile.commissionRate();
        profileJson["stamp_duty_rate"] = profile.stampDutyRate();
        profileJson["min_fee"] = profile.minFee();
        profileJson["slippage_rate"] = profile.slippageRate();
        profileJson["financing_rate"] = profile.financingRate();
        profileJson["securities_lending_rate"] = profile.securitiesLendingRate();
        friction["profile"] = std::move(profileJson);

        const double frictionTotal = friction["total"].get<double>();
        const double frictionCommission = friction["commission"].get<double>();
        const double frictionStampDuty = friction["stamp_duty"].get<double>();
        const double frictionSlippage = friction["slippage"].get<double>();
        const double frictionRatio = friction["ratio_to_capital"].get<double>();
        const double frictionTradeCount = friction["trade_count"].get<double>();

        results["friction"] = std::move(friction);
        INFO("[Backtest] Friction: total={:.2f} commission={:.2f} stamp_duty={:.2f} slippage={:.2f} "
             "ratio={:.4f} trades={:.0f}",
             frictionTotal, frictionCommission, frictionStampDuty, frictionSlippage,
             frictionRatio, frictionTradeCount);
    }

    // === 11. 收集蒙特卡洛模拟路径数据（供前端可视化）===
    {
        auto mcPaths = flowSubsystem->GetBacktestMcPaths(strategyName);
        if (!mcPaths.worst_paths.empty() || !mcPaths.best_paths.empty()) {
            nlohmann::json mcPathsJson;

            // 最差路径
            nlohmann::json worstArray = nlohmann::json::array();
            for (const auto& p : mcPaths.worst_paths) {
                nlohmann::json item;
                item["total_return"] = p.total_return;
                item["max_drawdown"] = p.max_drawdown;
                item["win_rate"] = p.win_rate;
                item["longest_win_streak"] = p.longest_win_streak;
                item["longest_loss_streak"] = p.longest_loss_streak;
                item["max_dd_bar_index"] = p.max_dd_bar_index;
                item["vol_ratio"] = p.vol_ratio;
                item["equity_curve"] = nlohmann::json::array();
                for (double v : p.equity_curve) {
                    item["equity_curve"].emplace_back(v);
                }
                worstArray.emplace_back(item);
            }
            mcPathsJson["worst"] = std::move(worstArray);

            // 最好路径
            nlohmann::json bestArray = nlohmann::json::array();
            for (const auto& p : mcPaths.best_paths) {
                nlohmann::json item;
                item["total_return"] = p.total_return;
                item["max_drawdown"] = p.max_drawdown;
                item["win_rate"] = p.win_rate;
                item["longest_win_streak"] = p.longest_win_streak;
                item["longest_loss_streak"] = p.longest_loss_streak;
                item["max_dd_bar_index"] = p.max_dd_bar_index;
                item["vol_ratio"] = p.vol_ratio;
                item["equity_curve"] = nlohmann::json::array();
                for (double v : p.equity_curve) {
                    item["equity_curve"].emplace_back(v);
                }
                bestArray.emplace_back(item);
            }
            mcPathsJson["best"] = std::move(bestArray);

            // 基准路径
            auto serializePathDetail = [](const FlowSubsystem::McPathDetail& p) -> nlohmann::json {
                nlohmann::json item;
                item["total_return"] = p.total_return;
                item["max_drawdown"] = p.max_drawdown;
                item["win_rate"] = p.win_rate;
                item["longest_win_streak"] = p.longest_win_streak;
                item["longest_loss_streak"] = p.longest_loss_streak;
                item["max_dd_bar_index"] = p.max_dd_bar_index;
                item["vol_ratio"] = p.vol_ratio;
                item["equity_curve"] = nlohmann::json::array();
                for (double v : p.equity_curve) {
                    item["equity_curve"].emplace_back(v);
                }
                return item;
            };
            mcPathsJson["median"] = serializePathDetail(mcPaths.median_path);
            mcPathsJson["p10"] = serializePathDetail(mcPaths.p10_path);
            mcPathsJson["p90"] = serializePathDetail(mcPaths.p90_path);

            results["mc_paths"] = std::move(mcPathsJson);

            int totalPaths = mcPaths.worst_paths.size() + mcPaths.best_paths.size() + 3;
            INFO("[Backtest] MonteCarlo paths collected: {} paths", totalPaths);
        }
    }
    SendSSE(sse_sock, "backtest_progress", {{"strategy", strategyName}, {"run_id", std::to_string(runId)}, {"progress", "1.000000"}, {"message", "回测全部完成"}});

    strategySys->ReleaseStrategy(strategyName);
    INFO("[Backtest][RSS] after ReleaseStrategy: {:.1f} MB (delta from start: {:+.1f} MB)",
         getProcessRSS(), getProcessRSS() - rss_start);

    // === provenance：把这次运行的四件身份钉进结果 ===
    // 动机：策略文件 / 模型 / 特征缓存在磁盘上都是原地覆盖，路径与 mtime 都不构成
    // 身份，事后无法回答"这次回测到底用了哪一版"。见 Util/provenance.h
    {
        const String dbPath = _server->GetConfig().GetDatabasePath();

        nlohmann::json pv;
        pv["scheme"] = prov::kScheme;
        pv["mode"] = featureCache.empty() ? "compute" : "cache";
        pv["strategy"] = {
            {"name", script.value("name", "")},
            {"id", strategyName},
            {"version", prov::metaField(script, "version", "")},
            {"hash", strategyFp.hash},
            {"shape_digest", strategyFp.shapeDigest},
            {"effective_hash", effectiveHash},
            {"nodes", strategyFp.nodeCount},
            {"edges", strategyFp.edgeCount}};
        if (!strategyFp.err.empty()) pv["strategy"]["error"] = strategyFp.err;

        // 模型身份：快速模式用请求里的 model_path，否则从图里取 XGBoost 节点
        String mf = modelPath.empty() ? findXgbModelFile(script) : modelPath;
        if (mf.empty()) {
            pv["model"] = nullptr;
        } else {
            pv["model"] = {{"path", mf},
                           {"sha256", prov::sha256File(dbPath + "/models/" + mf)}};
        }

        // 特征缓存身份：cache 模式下这是训练/推理一致性的锚点
        if (featureCache.empty()) {
            pv["feature_cache"] = nullptr;
        } else {
            pv["feature_cache"] = {{"path", featureCache},
                                   {"sha256", prov::sha256File(featureCache)}};
        }

        pv["runtime"] = {{"version", prov::runtimeVersion()},
                         {"build", prov::runtimeBuildTime()},
                         {"simd", prov::runtimeSimdLevel()}};
        pv["warnings"] = nlohmann::json::array();

        results["provenance"] = pv;

        // 收尾再打一行：无论有没有 debug 目录都打，保证日志里一定能查到
        // 本次回测的策略/模型/缓存身份（用于跨运行对比"是不是同一版"）
        INFO("[Backtest][Provenance] done: strategy_hash={} effective_hash={} shape={} model_sha256={} cache_sha256={}",
             prov::shortHash(strategyFp.hash, 16),
             prov::shortHash(effectiveHash, 16),
             prov::shortHash(strategyFp.shapeDigest, 12),
             pv["model"].is_null() ? "none" : prov::shortHash(pv["model"]["sha256"].get<String>(), 16),
             pv["feature_cache"].is_null() ? "none" : prov::shortHash(pv["feature_cache"]["sha256"].get<String>(), 16));

        // DebugNode 的目录在 ReleaseStrategy 时才创建；存在才写，避免为不产生
        // 调试输出的策略（test_mode 关闭时 DebugNode 会被 OptimizeGraph 移除）造空目录
        const String dbgDir = dbPath + "/debug/" + strategyName;
        if (std::filesystem::exists(dbgDir)) {
            String perr;
            if (!prov::writeProvenance(dbgDir, pv, &perr)) {
                WARN("[Backtest] writeProvenance failed: {}", perr);
            } else {
                INFO("[Backtest] provenance written: {}/provenance.json(+.jsonl)", dbgDir);
            }
        }
    }

    INFO("[Backtest] Completed: {}, {}", features.dump(), results["summary"].dump());
    res.status = 200;
    res.set_content(results.dump(), "application/json");
}
