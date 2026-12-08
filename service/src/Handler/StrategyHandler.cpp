#include "Handler/StrategyHandler.h"
#include "Util/MultipartHelper.h"
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <yas/serialize.hpp>
#include "AgentSubSystem.h"
#include "Util/string_algorithm.h"
#include "Util/system.h"
#include "Util/datetime.h"
#include "Util/provenance.h"
#include "json.hpp"
#include "nng/nng.h"
#include "server.h"
#include "Bridge/exchange.h"
#include "BrokerSubSystem.h"
#include "StrategySubSystem.h"
#include "Util/DecisionDB.h"
#include <boost/hana.hpp>
#include "Nodes/FunctionNode.h"
#include "Nodes/OnnxInferenceNode.h"
#include "Nodes/DebugNode.h"
#include "Nodes/QuoteNode.h"
#include "Nodes/SignalNode.h"
#include "Nodes/ExecuteNode.h"

StrategyHandler::StrategyHandler(Server* server)
: _close(true), _main(nullptr),HttpHandler(server) {
  sock.id = 0;
}

namespace {
// 策略名校验：必须是单一文件名，不含路径分隔符与驱动器前缀
bool isSafeStrategyName(const String& name) {
    if (name.empty() || name.size() > 255) return false;
    bool allDots = true;
    for (char c : name) {
        if (c != '.') { allDots = false; break; }
    }
    if (allDots) return false;
    for (char c : name) {
        if (c == '/' || c == '\\' || c == ':') return false;
    }
    return true;
}

// 解析 scripts/{name} 的安全路径，name 非法时返回空 path
std::filesystem::path resolveStrategyScriptPath(const String& name) {
    if (!isSafeStrategyName(name)) return {};
    std::filesystem::path scriptsDir(SCRIPTS_DIR);
    std::filesystem::path full = scriptsDir / utf8Path(name);
    const std::string base = scriptsDir.lexically_normal().string();
    const std::string norm = full.lexically_normal().string();
    if (norm.rfind(base, 0) != 0) return {};
    return full;
}

// 模型逻辑路径校验：必须是 models/ 下的相对路径
bool isSafeModelPath(const String& path) {
    if (path.empty()) return false;
    if (path[0] == '/' || path[0] == '\\') return false;
    if (path.find("..") != String::npos) return false;
    if (path.find(':') != String::npos) return false;
    return true;
}
}  // namespace

StrategyHandler::~StrategyHandler() {
  if (_main) {
    _close = true;
    _main->join();
    delete _main;
  }
}

void StrategyHandler::get(const httplib::Request& req, httplib::Response& res)
{
    // 响应结构对应 restapi.yaml 中的 StrategyListResponse schema：
    //   {
    //     "strategies": [StrategyStatus, ...],   // 已成功初始化的策略
    //     "failed":     [StrategyInitFailure, ...] // 初始化失败的策略（含失败节点信息）
    //   }
    // 保留 failed 字段供前端展示，避免节点初始化失败被服务端静默吞掉
    // （典型场景：xgboost 模型文件缺失、节点参数不合法等）
    auto strategySys = _server->GetStrategySystem();
    auto flow = strategySys->GetFlowSubsystem();
    auto broker = _server->GetBrokerSubSystem();
    auto ledger = broker ? broker->GetLedger() : nullptr;

    // ?include=pools 时附加 symbols 数组（从 QuoteInputNode 提取的标的池）
    // 复用现有 GetPools()，避免前端为获取标的池而缓存/回传完整 scriptJson
    bool includePools = req.get_param_value("include") == "pools";

    // 日终管线状态（一次性获取，循环内按策略提取）
    nlohmann::json dailyStatus;
    if (strategySys) {
        dailyStatus = strategySys->GetDailyStatus();
    }

    nlohmann::json strategies = nlohmann::json::array();
    if (flow) {
        auto names = flow->GetFlowNames();
        for (auto& name : names) {
            nlohmann::json item;
            item["name"] = to_utf8(name.c_str());
            item["running"] = flow->IsRunning(name);
            item["epochCount"] = (int64_t)flow->GetEpochCount(name);
            item["lastHeartbeat"] = (int64_t)flow->GetLastHeartbeat(name);
            item["lastEvoke"] = (int64_t)flow->GetLastEvoke(name);

            // 执行模式：manual=日终决策型, live=盘中实盘, shadow=影子模式
            ExecuteType execType = flow->GetExecType(name);
            switch (execType) {
                case ExecuteType::Manual:
                    item["executionMode"] = "manual";
                    break;
                case ExecuteType::ImmediatlyMarket:
                case ExecuteType::ImmediatlyLimit:
                    item["executionMode"] = "live";
                    break;
                default:
                    item["executionMode"] = "shadow";
                    break;
            }

            // 日终策略附加管线状态：注册/执行/标的就绪进度
            if (execType == ExecuteType::Manual && !dailyStatus.is_null()) {
                bool executed = false;
                if (dailyStatus.contains("executed_strategies")) {
                    for (auto& s : dailyStatus["executed_strategies"]) {
                        if (s.get<String>() == name) { executed = true; break; }
                    }
                }
                bool registered = false;
                int readyCount = 0, totalCount = 0;
                if (dailyStatus.contains("pending_strategies")) {
                    for (auto& p : dailyStatus["pending_strategies"]) {
                        if (p.value("strategy", "") == to_utf8(name.c_str())) {
                            registered = true;
                            readyCount = p.value("ready_count", 0);
                            totalCount = p.value("total_count", 0);
                            break;
                        }
                    }
                }
                // 已执行的策略不在 pending 中，需要从 executed_strategies 确认注册
                if (!registered && executed) registered = true;

                item["dailyRegistered"] = registered;
                item["dailyExecuted"] = executed;
                item["dailyReadyCount"] = readyCount;
                item["dailyTotalCount"] = totalCount;
            }

            // 补充策略资金信息
            if (ledger) {
                item["availableCapital"] = ledger->GetAvailable(name);   // 可用资金额度
                item["usedCapital"] = ledger->GetUsed(name);             // 已用资金
                item["allocatedCapital"] = ledger->GetAllocated(name);   // 分配总额
            } else {
                item["availableCapital"] = 0.0;
                item["usedCapital"] = 0.0;
                item["allocatedCapital"] = 0.0;
            }

            // 按需附加 symbols 数组（?include=pools 时）：从 QuoteInputNode 提取
            // 单策略 GetPools 失败不影响其他策略的列表返回
            if (includePools) {
                nlohmann::json syms = nlohmann::json::array();
                try {
                    auto pools = flow->GetPools(name);
                    for (auto s : pools) {
                        syms.push_back(to_utf8(get_symbol(s).c_str()));
                    }
                } catch (...) {
                    // 保持 syms 为空数组
                }
                item["symbols"] = std::move(syms);
            }

            strategies.push_back(item);
        }
    }

    // 加载失败的策略列表（含原因），供前端展示
    nlohmann::json failed = nlohmann::json::array();
    if (strategySys) {
        auto failedResults = strategySys->GetFailedStrategies();
        for (auto& fr : failedResults) {
            nlohmann::json item;
            item["name"] = to_utf8(fr._name.c_str());
            item["error"] = to_utf8(fr._errorMessage.c_str());
            nlohmann::json failedNode;
            failedNode["id"] = fr._failedNodeId;
            failedNode["label"] = to_utf8(fr._failedNodeLabel.c_str());
            failedNode["type"] = to_utf8(fr._failedNodeType.c_str());
            item["failed_node"] = failedNode;
            failed.push_back(item);
        }
    }

    nlohmann::json result;
    result["strategies"] = strategies;
    result["failed"] = failed;

    res.status = 200;
    res.set_content(result.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), "application/json");
}

void StrategyHandler::post(const httplib::Request& req, httplib::Response& res) {
    // multipart/form-data（含 model_* 文件 part）走单独解析路径
    bool isMultipart = req.is_multipart_form_data();
    nlohmann::json params;
    bool forceDeploy = false;
    if (isMultipart) {
        nlohmann::json scriptJson;
        String mpName;
        String errMsg;
        if (!ParseMultipartScript(req, scriptJson, mpName, errMsg)) {
            WARN("[StrategyHandler] multipart 解析失败: {}", errMsg);
            res.status = 400;
            nlohmann::json err;
            err["message"] = errMsg;
            res.set_content(err.dump(), "application/json");
            return;
        }
        params["script"] = scriptJson;
        if (!mpName.empty()) {
            params["name"] = mpName;
        }
        if (req.has_file("force")) {
            forceDeploy = req.get_file_value("force").content == "true";
        }
    } else {
        params = nlohmann::json::parse(req.body);
        forceDeploy = params.value("force", false);
    }

    // 检查是否是验证请求
    if (params.contains("action") && params["action"] == "validate") {
        validate(params, res);
        return;
    }

    // 检查是否是加载请求（只 InitStrategy，不保存文件、不 Run）
    if (params.contains("action") && params["action"] == "load") {
        load(params, res);
        return;
    }

    // 账本重载（仅测试模式）：用本地 ledger.json 重新载入内存账本。
    // 服务正常只在启动时读一次账本；测试需要在运行期替换账本文件后生效，
    // 否则用例只能依赖"服务启动前预灌"，而预灌会被其它用例的 reclaim_all 清掉。
    // 语义：回到最后一次落盘的快照（reclaim/reclaim_all 只改内存、不落盘），
    // 不是"撤销最近一次内存改动"；且 Load 是整体替换，磁盘上没有的账户会消失。
    if (params.contains("action") && params["action"] == "reload_ledger") {
        if (!_server->GetConfig().IsTestMode()) {
            INFO("[StrategyHandler] reload_ledger rejected: not in test mode");
            res.status = 403;
            res.set_content(R"({"error": "reload_ledger is only available in test mode"})", "application/json");
            return;
        }
        auto* broker = _server->GetBrokerSubSystem();
        if (!broker) {
            WARN("[StrategyHandler] ledger not available");
            res.status = 500;
            res.set_content(R"({"error": "ledger not available"})", "application/json");
            return;
        }
        if (!broker->ReloadLedger()) {
            res.status = 500;
            res.set_content(R"({"error": "ledger reload failed"})", "application/json");
            return;
        }
        nlohmann::json result;
        result["status"] = "ok";
        result["accounts"] = broker->GetLedger()->GetAccounts().size();
        res.status = 200;
        res.set_content(result.dump(), "application/json");
        return;
    }

    // 回收策略资金（测试隔离 / 管理接口）
    // reclaim_all: 归还全部; reclaim: 归还指定策略（需传 name）
    if (params.contains("action") && params["action"].is_string()) {
        const String action = params["action"].get<String>();
        if (action == "reclaim_all" || action == "reclaim") {
            INFO("[StrategyHandler] reclaim request: action={}", action);
            auto* broker = _server->GetBrokerSubSystem();
            if (!broker) {
                WARN("[StrategyHandler] capital pool not available");
                res.status = 500;
                res.set_content(R"({"error": "capital pool not available"})", "application/json");
                return;
            }
            nlohmann::json result;
            if (action == "reclaim_all") {
                broker->GetLedger()->ReclaimAll();
                INFO("[StrategyHandler] reclaimAll done");
                result["message"] = "all capital reclaimed";
            } else {
                String name = params.value("name", "");
                if (name.empty()) {
                    res.status = 400;
                    res.set_content(R"({"error": "reclaim requires 'name' field"})", "application/json");
                    return;
                }
                double reclaimed = broker->GetLedger()->Reclaim(name);
                INFO("[StrategyHandler] reclaim '{}' done, reclaimed={}", name, reclaimed);
                result["message"] = "capital reclaimed";
                result["reclaimed"] = reclaimed;
            }
            res.status = 200;
            res.set_content(result.dump(), "application/json");
            return;
        }
    }

    // 批量拉取策略关联的模型信息（生产 + 实验 + 元数据 + 是否最新）
    if (params.contains("action") && params["action"] == "batch_models") {
        batchModels(params, res);
        return;
    }

    // 获取策略信用状态（两融）
    if (params.contains("action") && params["action"] == "credit_state") {
        String name = params.value("name", "");
        if (name.empty()) {
            res.status = 400;
            res.set_content(R"({"error": "credit_state requires 'name' field"})", "application/json");
            return;
        }
        auto* broker = _server->GetBrokerSubSystem();
        if (!broker) {
            res.status = 500;
            res.set_content(R"({"error": "capital pool not available"})", "application/json");
            return;
        }
        auto creditState = broker->GetLedger()->GetCreditState(name);
        nlohmann::json result;
        result["name"] = name;
        result["borrowed_cash"] = creditState._borrowedCash;
        nlohmann::json borrowedSharesJson = nlohmann::json::object();
        for (const auto& [sym, qty] : creditState._borrowedShares) {
            borrowedSharesJson[get_symbol(sym)] = qty;
        }
        result["borrowed_shares"] = std::move(borrowedSharesJson);
        nlohmann::json shortAvgPriceJson = nlohmann::json::object();
        for (const auto& [sym, price] : creditState._shortAvgPrice) {
            shortAvgPriceJson[get_symbol(sym)] = price;
        }
        result["short_avg_price"] = std::move(shortAvgPriceJson);
        nlohmann::json financedAmountJson = nlohmann::json::object();
        for (const auto& [sym, amount] : creditState._financedAmount) {
            financedAmountJson[get_symbol(sym)] = amount;
        }
        result["financed_amount"] = std::move(financedAmountJson);
        res.status = 200;
        res.set_content(result.dump(), "application/json");
        return;
    }

    // 下载策略：策略图原文 + XGBoostNode 绑定的模型文件
    if (params.contains("action") && params["action"] == "download") {
        download(params, res);
        return;
    }

    int mode = params.value("mode", 0);
    if (mode == 2) {// 暂停
        String name = params.value("name", "");
        stop(name, res);
    }
    else if (mode == 1) {// 运行
        String name = params.value("name", "");
        run(name, res);
    } else {
        // 部署并运行；multipart 时把 req 一起传给 deploy（用于读 model_* parts）
        INFO("[StrategyHandler] params type={}, is_object={}, keys={}",
             params.type_name(), params.is_object(), params.dump());
        if (isMultipart) deploy(params, req, res, forceDeploy);
        else deploy(params, res, forceDeploy);
    }
}

void StrategyHandler::del(const httplib::Request& req, httplib::Response& res) {
    auto params = nlohmann::json::parse(req.body);
    if (!params.is_object()) {
        res.status = 400;
        nlohmann::json err;
        err["message"] = "invalid param: expected JSON object";
        res.set_content(err.dump(), "application/json");
        return;
    }
    String name = params.value("name", "");
    if (!isSafeStrategyName(name)) {
        res.status = 400;
        res.set_content(R"({"message":"invalid strategy name"})", "application/json");
        return;
    }
    auto strategySys = _server->GetStrategySystem();
    try {
        strategySys->Stop(name);
        strategySys->UninstallStrategy(name);
        strategySys->ReleaseStrategy(name);
        strategySys->ClearStrategyFailure(name);
    } catch (const std::exception& e) {
        WARN("[StrategyHandler] Exception during delete '{}': {}", name, e.what());
        res.status = 500;
        nlohmann::json err;
        err["message"] = "delete strategy failed";
        err["error"] = e.what();
        res.set_content(err.dump(), "application/json");
        return;
    }

    std::filesystem::remove(resolveStrategyScriptPath(name));

    // 清理该策略的 XGBoost 模型文件（models/production/{strategyName}-*.json）
    {
        String dbPath = _server->GetConfig().GetDatabasePath();
        String prodDir = dbPath + "/models/production";
        if (std::filesystem::exists(prodDir) && std::filesystem::is_directory(prodDir)) {
            String prefix = name + "-";
            for (auto& entry : std::filesystem::directory_iterator(prodDir)) {
                String fname = entry.path().filename().string();
                if (fname.size() > prefix.size() && fname.substr(0, prefix.size()) == prefix) {
                    std::filesystem::remove(entry.path());
                    INFO("[StrategyHandler] Removed model file: {}", fname);
                }
            }
        }
    }

    // 清理该策略的历史记录（decisions + daily_positions）
    int decisionDeleted = DecisionDB::instance().deleteByStrategy(name);
    // 同步清掉 BrokerSubSystem 的内存决策缓存：否则残留记录会被
    // GET /trade/decisions 的内存兜底重新返回，随后的 PUT 关闭报 404
    if (auto* broker = _server->GetBrokerSubSystem()) {
        broker->PurgeStrategyDecisions(name);
    }
    INFO("[StrategyHandler] Deleted strategy '{}': {} decision/position records",
         name, decisionDeleted);

    res.status = 200;
    nlohmann::json result;
    result["message"] = "success";
    res.set_content(result.dump(), "application/json");
}

void StrategyHandler::deploy(const nlohmann::json& param, httplib::Response& res, bool force) {
    deployImpl(param, nullptr, res, force);
}

void StrategyHandler::deploy(const nlohmann::json& param, const httplib::Request& req, httplib::Response& res, bool force) {
    deployImpl(param, &req, res, force);
}

void StrategyHandler::deployImpl(const nlohmann::json& param, const httplib::Request* reqPtr, httplib::Response& res, bool force) {
    INFO("[StrategyHandler] deployImpl: param type={}, is_object={}", param.type_name(), param.is_object());
    if (!param.is_object()) {
        WARN("[StrategyHandler] deployImpl: param is not an object, type={}", param.type_name());
        res.status = 400;
        nlohmann::json err;
        err["message"] = "invalid param: expected JSON object";
        err["type"] = param.type_name();
        res.set_content(err.dump(), "application/json");
        return;
    }
    nlohmann::json scriptJson = param.value("script", nlohmann::json());
    String scripts = scriptJson.dump();
    String name = param.value("name", "");
    INFO("[StrategyHandler] deployImpl: name='{}', script size={}, force={}", name, scripts.size(), force);

    // 检查同名策略是否正在运行
    auto strategySys = _server->GetStrategySystem();
    auto flow = strategySys->GetFlowSubsystem();
    if (flow && flow->IsRunning(name)) {
        if (!force) {
            WARN("[StrategyHandler] Strategy '{}' is running, deploy rejected (force=false)", name);
            res.status = 409;
            nlohmann::json err;
            err["message"] = "策略正在运行中，请先停止或确认重新部署";
            err["name"] = name;
            err["running"] = true;
            res.set_content(err.dump(), "application/json");
            return;
        }
        INFO("[StrategyHandler] Strategy '{}' is running, force deploy → stopping first", name);
        strategySys->Stop(name);
    }

    // 使用 std::filesystem::path 正确拼接路径（跨平台）
    std::filesystem::path scripts_dir(SCRIPTS_DIR);

    // 确保 scripts 目录存在
    try {
        if (!std::filesystem::exists(scripts_dir)) {
            std::filesystem::create_directories(scripts_dir);
            INFO("[StrategyHandler] Created scripts directory: {}", scripts_dir.string());
        }
    } catch (const std::filesystem::filesystem_error& e) {
        WARN("[StrategyHandler] Failed to create scripts directory: {}", e.what());
        res.status = 500;
        nlohmann::json err;
        err["message"] = "Failed to create scripts directory";
        err["error"] = e.what();
        res.set_content(err.dump(), "application/json");
        return;
    }

    // Windows 下需要将 UTF-8 策略名转换为 UTF-16 才能正确处理中文路径
#ifdef _WIN32
    std::wstring wname = utf8_to_utf16(name);
    if (wname.empty()) {
        WARN("[StrategyHandler] Failed to convert strategy name to UTF-16: {}", name);
        res.status = 500;
        nlohmann::json err;
        err["message"] = "Failed to convert strategy name encoding";
        res.set_content(err.dump(), "application/json");
        return;
    }

    std::filesystem::path full_path = scripts_dir / std::filesystem::path(wname);
    std::wstring full_path_wstr = full_path.wstring();

    INFO("[StrategyHandler] Deploying strategy '{}' (UTF-16 path)", name);

    // Windows 下使用 _wfopen 打开文件（支持中文路径）
    FILE* fp = _wfopen(full_path_wstr.c_str(), L"wb, ccs=UTF-8");
    if (!fp) {
        WARN("[StrategyHandler] Failed to open script file for writing: {}", name);
        res.status = 500;
        nlohmann::json err;
        err["message"] = "Failed to save strategy file";
        err["path"] = name;
        res.set_content(err.dump(), "application/json");
        return;
    }
    fwrite(scripts.c_str(), 1, scripts.size(), fp);
    fclose(fp);
#else
    std::filesystem::path full_path = scripts_dir / name;
    String full_path_str = full_path.string();
    INFO("[StrategyHandler] Deploying strategy '{}' to {}", name, full_path_str);

    std::ofstream ofs(full_path_str, std::ios::out | std::ios::trunc);
    if (!ofs.is_open()) {
        WARN("[StrategyHandler] Failed to open script file for writing: {}", full_path_str);
        res.status = 500;
        nlohmann::json err;
        err["message"] = "Failed to save strategy file";
        err["path"] = full_path_str;
        res.set_content(err.dump(), "application/json");
        return;
    }
    ofs << scripts;
    ofs.close();
#endif

    INFO("[StrategyHandler] Strategy '{}' saved successfully", name);

    // === provenance：策略指纹 + 历史版本归档 ===
    // scripts/{name} 是原地覆盖写的，覆盖后旧版本就没了。这里把每次保存的
    // 指纹与原文各存一份，使"某次回测用的是哪一版策略图"事后可查、可重放。
    // 注意子目录会被 StrategySubSystem 的 is_regular_file() 过滤掉，不会被当策略加载。
    const prov::StrategyFingerprint svFp = prov::fingerprintStrategy(scriptJson);
    {
        nlohmann::json pv;
        pv["scheme"] = prov::kScheme;
        pv["name"] = name;
        pv["id"] = prov::metaField(scriptJson, "id", "");
        pv["version"] = prov::metaField(scriptJson, "version", "");
        pv["hash"] = svFp.hash;
        pv["shape_digest"] = svFp.shapeDigest;
        pv["nodes"] = svFp.nodeCount;
        pv["edges"] = svFp.edgeCount;
        pv["saved_at"] = ToString(Now(), "%Y-%m-%dT%H:%M:%S");
        if (!svFp.err.empty()) pv["error"] = svFp.err;

        String perr;
        const String provDir = String(SCRIPTS_DIR) + "/.prov/" + name;
        if (!prov::writeProvenance(provDir, pv, &perr)) {
            WARN("[StrategyHandler] writeProvenance failed for '{}': {}", name, perr);
        }

        // 该指纹的原文归档；同 hash 已存在则不重复写（幂等，重复保存无副作用）
        if (!svFp.hash.empty()) {
            const String histDir = String(SCRIPTS_DIR) + "/.history/" + name;
            const String histPath = histDir + "/" + prov::shortHash(svFp.hash, 16) + ".json";
            if (!std::filesystem::exists(histPath)) {
                std::error_code ec;
                std::filesystem::create_directories(histDir, ec);
                std::ofstream hofs(histPath, std::ios::out | std::ios::trunc);
                if (hofs.is_open()) {
                    hofs << scripts;
                } else {
                    WARN("[StrategyHandler] cannot archive strategy version: {}", histPath);
                }
            }
        }
        INFO("[StrategyHandler] '{}' fingerprint: hash={}, shape={}, nodes={}, edges={}",
             name, prov::shortHash(svFp.hash, 16), prov::shortHash(svFp.shapeDigest, 12),
             svFp.nodeCount, svFp.edgeCount);
    }

    // ============ 处理 multipart 模型文件 ============
    {
        String modelErrMsg;
        if (!ValidateXGBoostModelPaths(scriptJson, name, modelErrMsg)) {
            WARN("[StrategyHandler] {}", modelErrMsg);
            res.status = 400;
            nlohmann::json err;
            err["message"] = modelErrMsg;
            res.set_content(err.dump(), "application/json");
            return;
        }
        if (reqPtr) {
            String dbPath = _server->GetConfig().GetDatabasePath();
            if (!WriteMultipartModelFiles(*reqPtr, name, dbPath, modelErrMsg)) {
                WARN("[StrategyHandler] {}", modelErrMsg);
                res.status = 500;
                nlohmann::json err;
                err["message"] = modelErrMsg;
                res.set_content(err.dump(), "application/json");
                return;
            }
        }
    }

    // 运行
    StrategyStatus initResult;
    try {
        initResult = strategySys->InitStrategy(name, scriptJson);
    } catch (const std::exception& e) {
        // 兜底：防御性 catch，应保证不触发
        WARN("[StrategyHandler] Unexpected exception in InitStrategy for '{}': {}", name, e.what());
        res.status = 500;
        nlohmann::json err;
        err["message"] = "Strategy init failed (unexpected exception)";
        err["error"] = e.what();
        err["name"] = name;
        res.set_content(err.dump(), "application/json");
        return;
    }

    if (!initResult._success) {
        WARN("[StrategyHandler] InitStrategy failed for '{}': {}", name, initResult._errorMessage);
        res.status = 500;
        nlohmann::json err;
        err["message"] = "Strategy init failed";
        err["error"] = initResult._errorMessage;
        err["name"] = name;
        nlohmann::json failedNode;
        failedNode["id"] = initResult._failedNodeId;
        failedNode["label"] = initResult._failedNodeLabel;
        failedNode["type"] = initResult._failedNodeType;
        err["failed_node"] = failedNode;
        res.set_content(err.dump(), "application/json");
        return;
    }

    try {
        strategySys->Run(name);
    } catch (const std::exception& e) {
        WARN("[StrategyHandler] Run failed for '{}': {}", name, e.what());
        res.status = 500;
        nlohmann::json err;
        err["message"] = "Strategy run failed";
        err["error"] = e.what();
        err["name"] = name;
        res.set_content(err.dump(), "application/json");
        return;
    }

    bool running = false;
    if (auto flow = strategySys->GetFlowSubsystem()) {
        running = flow->IsRunning(name);
    }
    // 回测模式下策略跑完后线程已退出，IsRunning 会返回 false，需按全局运行模式判断
    if (_server->GetRunningMode() == RuningType::Backtest) {
        running = true;
    }
    res.status = 200;
    nlohmann::json result;
    result["message"] = "success";
    result["name"] = name;
    result["running"] = running;
    result["provenance"] = {
        {"scheme", prov::kScheme},
        {"hash", svFp.hash},
        {"shape_digest", svFp.shapeDigest}};
    res.set_content(result.dump(), "application/json");
}

void StrategyHandler::load(const nlohmann::json& param, httplib::Response& res) {
    if (!param.is_object()) {
        res.status = 400;
        nlohmann::json err;
        err["message"] = "invalid param: expected JSON object";
        res.set_content(err.dump(), "application/json");
        return;
    }
    String name = param.value("name", "");
    nlohmann::json scriptJson = param.value("script", nlohmann::json());
    auto strategySys = _server->GetStrategySystem();
    StrategyStatus initResult;
    try {
        initResult = strategySys->InitStrategy(name, scriptJson);
    } catch (const std::exception& e) {
        WARN("[StrategyHandler] Unexpected exception in InitStrategy (load) for '{}': {}", name, e.what());
        res.status = 500;
        nlohmann::json err;
        err["message"] = "Strategy init failed (unexpected exception)";
        err["error"] = e.what();
        err["name"] = name;
        res.set_content(err.dump(), "application/json");
        return;
    }

    if (!initResult._success) {
        WARN("[StrategyHandler] Load InitStrategy failed for '{}': {}", name, initResult._errorMessage);
        res.status = 500;
        nlohmann::json err;
        err["message"] = "Strategy init failed";
        err["error"] = initResult._errorMessage;
        err["name"] = name;
        nlohmann::json failedNode;
        failedNode["id"] = initResult._failedNodeId;
        failedNode["label"] = initResult._failedNodeLabel;
        failedNode["type"] = initResult._failedNodeType;
        err["failed_node"] = failedNode;
        res.set_content(err.dump(), "application/json");
        return;
    }

    res.status = 200;
    nlohmann::json result;
    result["message"] = "loaded";
    result["name"] = name;
    res.set_content(result.dump(), "application/json");
}

void StrategyHandler::run(const String& name, httplib::Response& res) {
    auto strategySys = _server->GetStrategySystem();
    strategySys->Run(name);

    bool running = false;
    if (auto flow = strategySys->GetFlowSubsystem()) {
        running = flow->IsRunning(name);
    }
    if (_server->GetRunningMode() == RuningType::Backtest) {
        running = true;
    }
    nlohmann::json result;
    result["message"] = "success";
    result["name"] = name;
    result["running"] = running;
    res.set_content(result.dump(), "application/json");
}

void StrategyHandler::stop(const String& name, httplib::Response& res) {
    auto strategySys = _server->GetStrategySystem();
    strategySys->Stop(name);

    bool running = false;
    if (auto flow = strategySys->GetFlowSubsystem()) {
        running = flow->IsRunning(name);
    }
    if (_server->GetRunningMode() == RuningType::Backtest) {
        running = true;
    }
    nlohmann::json result;
    result["message"] = "success";
    result["name"] = name;
    result["running"] = running;
    res.set_content(result.dump(), "application/json");
}

void StrategyHandler::validate(const nlohmann::json& param, httplib::Response& res) {
    try {
        // 校验必需字段
        JSON_REQUIRE_KEY(param, "config");
        
        // 获取策略配置
        auto& config = param["config"];

        // 调用 Server 的验证方法
        auto [success, errorMessage] = _server->ValidateStrategyConfig(config);

        nlohmann::json result;
        if (success) {
            result["success"] = true;
            result["message"] = "Validation passed";
            res.status = 200;
        } else {
            result["success"] = false;
            result["error"] = errorMessage;
            result["message"] = "Validation failed";
            res.status = 400;
        }
        res.set_content(result.dump(), "application/json");
    } catch (const std::exception& e) {
        nlohmann::json result;
        result["success"] = false;
        result["error"] = e.what();
        result["message"] = "Validation error";
        res.status = 500;
        res.set_content(result.dump(), "application/json");
    }
}

namespace {
// 读取 .meta.json（不存在/解析失败返回 nullptr）
nlohmann::json readMetaJson(const String& metaPath) {
    if (!std::filesystem::exists(metaPath)) return nullptr;
    std::ifstream ifs(metaPath);
    if (!ifs.is_open()) return nullptr;
    try { return nlohmann::json::parse(ifs); }
    catch (...) { return nullptr; }
}

// 单个策略的模型清单：读 scripts/{name} 策略 JSON，找 xgboost 节点，对每个 modelFile
// 查 production meta + 扫 experiments/ 找最新一份 + 算 is_latest
nlohmann::json computeStrategyModels(const String& strategyName, const String& dbPath) {
    nlohmann::json out;
    out["strategy"] = strategyName;
    out["models"] = nlohmann::json::array();

    // 读策略文件 scripts/{strategyName}
    auto scriptPath = resolveStrategyScriptPath(strategyName);
    if (scriptPath.empty()) {
        out["error"] = "invalid strategy name";
        return out;
    }
    if (!std::filesystem::exists(scriptPath)) {
        out["error"] = "strategy file not found";
        return out;
    }
    std::ifstream ifs(scriptPath, std::ios::binary);
    if (!ifs.is_open()) {
        out["error"] = "failed to open strategy file";
        return out;
    }
    nlohmann::json scriptJson;
    try { scriptJson = nlohmann::json::parse(ifs); }
    catch (...) {
        out["error"] = "strategy file invalid JSON";
        return out;
    }
    if (!scriptJson.contains("graph") || !scriptJson["graph"].contains("nodes")) {
        // 兼容早期策略 JSON 结构（nodes 在顶层）
        if (!scriptJson.contains("nodes")) {
            out["error"] = "no nodes in strategy";
            return out;
        }
    }
    const nlohmann::json& nodes = scriptJson.contains("graph") && scriptJson["graph"].contains("nodes")
        ? scriptJson["graph"]["nodes"]
        : scriptJson["nodes"];

    String expDir = dbPath + "/models/experiments";
    String prodDir = dbPath + "/models/production";

    for (const auto& node : nodes) {
        if (!node.contains("data")) continue;
        const auto& data = node["data"];
        if (data.value("nodeType", "") != "xgboost") continue;

        String nodeId = node.value("id", "");
        String label = data.value("label", "");
        String modelFile;
        if (data.contains("params") && data["params"].contains("modelFile")) {
            const auto& mf = data["params"]["modelFile"];
            modelFile = mf.is_string() ? mf.get<String>() : mf.value("value", "");
        }
        if (modelFile.empty()) continue;

        nlohmann::json item;
        item["node_id"] = nodeId;
        item["label"] = label;
        item["model_file"] = modelFile;

        // production meta（可能不存在）
        String prodMetaPath = dbPath + "/models/" + modelFile;
        // 补 .meta.json
        String prodMetaFile = prodMetaPath;
        if (prodMetaFile.size() > 5 && prodMetaFile.substr(prodMetaFile.size() - 5) == ".json") {
            prodMetaFile = prodMetaFile.substr(0, prodMetaFile.size() - 5) + ".meta.json";
        } else {
            prodMetaFile += ".meta.json";
        }
        nlohmann::json prodMeta = readMetaJson(prodMetaFile);
        if (!prodMeta.is_null()) {
            item["production"] = {
                {"path", prodMetaPath},
                {"meta", prodMeta},
            };
        } else {
            item["production"] = nullptr;
        }

        // 扫 experiments/ 找 strategy_id 匹配且 created_at 最新的
        String latestExpPath;
        nlohmann::json latestExpMeta;
        if (std::filesystem::exists(expDir) && std::filesystem::is_directory(expDir)) {
            for (auto& entry : std::filesystem::directory_iterator(expDir)) {
                String fname = entry.path().filename().string();
                if (fname.size() <= 5 || fname.substr(fname.size() - 5) != ".json") continue;
                if (fname.find(".meta.json") != String::npos) continue;
                String metaPath = entry.path().string();
                auto dotPos = metaPath.rfind('.');
                if (dotPos != String::npos) {
                    metaPath = metaPath.substr(0, dotPos) + ".meta.json";
                } else {
                    metaPath += ".meta.json";
                }
                nlohmann::json m = readMetaJson(metaPath);
                if (m.is_null()) continue;
                if (m.value("strategy_id", "") != strategyName) continue;
                String createdAt = m.value("created_at", "");
                String currentLatest = latestExpMeta.is_null() ? "" : latestExpMeta.value("created_at", "");
                if (latestExpMeta.is_null() || createdAt > currentLatest) {
                    latestExpMeta = m;
                    latestExpPath = entry.path().string();
                }
            }
        }
        if (!latestExpMeta.is_null()) {
            item["latest_experiment"] = {
                {"path", latestExpPath},
                {"meta", latestExpMeta},
            };
        } else {
            item["latest_experiment"] = nullptr;
        }

        // is_latest: production.created_at >= latest experiment.created_at
        bool isLatest = false;
        if (!prodMeta.is_null() && !latestExpMeta.is_null()) {
            String prodAt = prodMeta.value("created_at", "");
            String expAt = latestExpMeta.value("created_at", "");
            isLatest = (prodAt >= expAt);
        } else if (!prodMeta.is_null()) {
            isLatest = true;  // 没有实验 = 当前 production 必然最新
        }
        item["is_latest"] = isLatest;

        out["models"].push_back(item);
    }

    return out;
}
}  // namespace

// POST /v0/strategy {action:"batch_models", names:["strat1","strat2"]}
// 批量返回每个策略关联的所有 XGBoost 模型信息（生产 + 最新实验 + 元数据 + 是否最新）
// 10s TTL 缓存避免每次策略列表刷新都触发重扫
void StrategyHandler::batchModels(const nlohmann::json& params, httplib::Response& res) {
    if (!params.contains("names") || !params["names"].is_array()) {
        res.status = 400;
        res.set_content(R"msg({"message":"missing names (array)"})msg", "application/json");
        return;
    }
    String dbPath = _server->GetConfig().GetDatabasePath();
    auto now = std::chrono::steady_clock::now();

    // 解析 names 为 String 列表
    Vector<String> names;
    for (const auto& n : params["names"]) {
        names.push_back(n.get<String>());
    }

    // 收集结果：缓存命中直接用，否则重算
    nlohmann::json results = nlohmann::json::object();
    {
        std::lock_guard<std::mutex> lk(_modelsCacheMtx);
        for (const auto& name : names) {
            auto it = _modelsCache.find(name);
            if (it != _modelsCache.end() &&
                (now - it->second._cachedAt) < kModelsCacheTtl) {
                try {
                    results[name] = nlohmann::json::parse(it->second._json);
                    continue;
                } catch (...) {
                    // 损坏的缓存 → 重算
                }
            }
            // 缓存未命中，重算并写入缓存
            nlohmann::json computed = computeStrategyModels(name, dbPath);
            _modelsCache[name] = ModelsCacheEntry{
                computed.dump(),
                now,
            };
            results[name] = std::move(computed);
        }
    }

    res.status = 200;
    res.set_content(results.dump(), "application/json");
}

// 下载策略：策略图原文 + XGBoostNode 绑定的模型文件
// 模型以字符串内嵌（model_json / meta_json），客户端可直接写盘
void StrategyHandler::download(const nlohmann::json& params, httplib::Response& res) {
    String name = params.value("name", "");
    if (name.empty()) {
        res.status = 400;
        res.set_content(R"({"message":"missing name"})", "application/json");
        return;
    }

    auto scriptPath = resolveStrategyScriptPath(name);
    if (scriptPath.empty()) {
        WARN("[StrategyHandler] download rejected: invalid strategy name");
        res.status = 400;
        nlohmann::json err;
        err["message"] = "invalid strategy name";
        res.set_content(err.dump(), "application/json");
        return;
    }

    if (!std::filesystem::exists(scriptPath)) {
        WARN("[StrategyHandler] download: strategy not found: {}", name);
        res.status = 404;
        nlohmann::json err;
        err["message"] = "strategy not found";
        err["name"] = name;
        res.set_content(err.dump(), "application/json");
        return;
    }

    nlohmann::json scriptJson;
    {
        std::ifstream ifs(scriptPath, std::ios::binary);
        if (!ifs.is_open()) {
            res.status = 500;
            nlohmann::json err;
            err["message"] = "failed to open strategy file";
            err["name"] = name;
            res.set_content(err.dump(), "application/json");
            return;
        }
        try {
            scriptJson = nlohmann::json::parse(ifs);
        } catch (const std::exception& e) {
            WARN("[StrategyHandler] download: invalid strategy JSON '{}': {}", name, e.what());
            res.status = 400;
            nlohmann::json err;
            err["message"] = "strategy file invalid JSON";
            err["error"] = e.what();
            res.set_content(err.dump(), "application/json");
            return;
        }
    }
    if (!scriptJson.is_object()) {
        res.status = 400;
        nlohmann::json err;
        err["message"] = "strategy file is not a JSON object";
        res.set_content(err.dump(), "application/json");
        return;
    }

    // nodes 兼容两种位置：顶层 nodes（当前权威格式）与早期格式 graph.nodes
    const nlohmann::json* nodes = nullptr;
    if (scriptJson.contains("graph") && scriptJson["graph"].is_object() &&
        scriptJson["graph"].contains("nodes") && scriptJson["graph"]["nodes"].is_array()) {
        nodes = &scriptJson["graph"]["nodes"];
    } else if (scriptJson.contains("nodes") && scriptJson["nodes"].is_array()) {
        nodes = &scriptJson["nodes"];
    }
    if (!nodes) {
        res.status = 400;
        nlohmann::json err;
        err["message"] = "strategy has no nodes";
        res.set_content(err.dump(), "application/json");
        return;
    }

    const String dbPath = _server->GetConfig().GetDatabasePath();
    const std::filesystem::path modelsRoot = utf8Path(dbPath) / "models";
    const std::filesystem::path prodDir = modelsRoot / "production";

    nlohmann::json models = nlohmann::json::array();
    for (const auto& node : *nodes) {
        if (!node.is_object() || !node.contains("data")) continue;
        const auto& data = node["data"];
        if (!data.is_object() || data.value("nodeType", "") != "xgboost") continue;

        const String label = data.value("label", "");
        if (label.empty()) continue;

        nlohmann::json item;
        item["label"] = label;

        // 模型定位：先按节点自己的 modelFile 逻辑路径解析，解析不到再回退
        // production/{策略名}-{label}.json
        String modelFile;
        if (data.contains("params") && data["params"].is_object() &&
            data["params"].contains("modelFile")) {
            const auto& mf = data["params"]["modelFile"];
            if (mf.is_string()) {
                modelFile = mf.get<String>();
            } else if (mf.is_object()) {
                modelFile = mf.value("value", "");
            }
        }

        std::filesystem::path modelPath;
        String logicalPath;
        String source;
        if (!modelFile.empty() && isSafeModelPath(modelFile)) {
            std::filesystem::path candidate = modelsRoot / utf8Path(modelFile);
            if (std::filesystem::exists(candidate)) {
                modelPath = candidate;
                logicalPath = modelFile;
                source = modelFile.rfind("production/", 0) == 0 ? "production"
                       : modelFile.rfind("experiments/", 0) == 0 ? "experiment"
                       : "strategy_ref";
            }
        }
        if (modelPath.empty()) {
            logicalPath = "production/" + name + "-" + label + ".json";
            std::filesystem::path candidate = prodDir / utf8Path(name + "-" + label + ".json");
            if (std::filesystem::exists(candidate)) {
                modelPath = candidate;
                source = "production";
            }
        }

        if (modelPath.empty()) {
            item["error"] = "model file not found";
            models.push_back(item);
            continue;
        }

        std::string modelText;
        {
            std::ifstream ifs(modelPath, std::ios::binary);
            if (!ifs.is_open()) {
                item["error"] = "failed to read model file";
                models.push_back(item);
                continue;
            }
            modelText.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
        }

        // meta 与模型同目录同基名：xxx.json → xxx.meta.json（允许缺失）
        std::string metaText;
        {
            std::filesystem::path metaPath = modelPath;
            metaPath.replace_extension();
            metaPath += ".meta.json";
            std::ifstream ifs(metaPath, std::ios::binary);
            if (ifs.is_open()) {
                metaText.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
            }
        }

        item["model_file"] = logicalPath;
        item["source"] = source;
        item["model_json"] = modelText;
        item["meta_json"] = metaText;
        models.push_back(item);
    }

    // provenance：部署时写入 scripts/.prov/{name}/provenance.json，读不到就不带该字段
    nlohmann::json result;
    result["message"] = "success";
    result["name"] = name;
    result["script"] = scriptJson;
    result["models"] = models;
    {
        std::filesystem::path provPath =
            std::filesystem::path(SCRIPTS_DIR) / ".prov" / utf8Path(name) / "provenance.json";
        std::ifstream ifs(provPath, std::ios::binary);
        if (ifs.is_open()) {
            try {
                nlohmann::json prov = nlohmann::json::parse(ifs);
                if (prov.is_object()) result["provenance"] = prov;
            } catch (...) {
                // provenance 损坏不影响下载
            }
        }
    }

    res.status = 200;
    res.set_content(result.dump(), "application/json");
}

void StrategyHandler::train(const nlohmann::json& params, httplib::Response& res) {
    String strategyName = params.at("name");
    auto& args = params.at("params");

    auto strategy_system = _server->GetStrategySystem();
    if (!strategy_system->CreateStrategy(strategyName, args)) {
      res.status = 400;
      res.set_content("{message: 'create strategy fail'}", "application/json");
      return;
    }
    String str = params["symbol"];
    Vector<String> str_codes;
    split(str, str_codes, ",");
    Vector<symbol_t> symbols;
    for (auto& code: str_codes) {
      auto symbol = to_symbol(code);
      symbols.push_back(symbol);
    }
    strategy_system->Train(strategyName, symbols, DataFrequencyType::Day);
    res.status = 200;
}

StrategyNodesHandler::StrategyNodesHandler(Server* server):HttpHandler(server) {

}

void StrategyNodesHandler::get(const httplib::Request& req, httplib::Response& res) {
    namespace hana = boost::hana;
    auto types = hana::tuple_t<DebugNode, QuoteInputNode, SignalNode, FunctionNode>;

    nlohmann::json nodeParams;
    hana::for_each(types, [&nodeParams](auto t) {
        using T = typename decltype(t)::type;
        auto cls = T::className();
        auto params = T::getParams();
        nodeParams[cls] = params;
    });
    res.status = 200;
    res.set_content(nodeParams.dump(), "application/json");
}

StrategyNodeHandler::StrategyNodeHandler(Server* server):HttpHandler(server) {

}

void StrategyNodeHandler::get(const httplib::Request& req, httplib::Response& res) {
    String strategy = req.get_param_value("strategy");
    String label = req.get_param_value("label");
    auto& cfg = _server->GetConfig();
    auto path = cfg.GetDatabasePath();
    path += "/debug/" + strategy + "/" + label;
    INFO("[StrategyNodeHandler] GET debug CSV: strategy='{}', label='{}', path='{}'", strategy, label, path);
    if (!std::filesystem::exists(path)) {
        WARN("[StrategyNodeHandler] File not found: {}", path);
        res.status = 404;
        res.set_content("{message: 'data not exist'}", "application/json");
        return;
    }
    INFO("[StrategyNodeHandler] Serving file: {} ({} bytes)", path, std::filesystem::file_size(path));
    std::ifstream* file = new std::ifstream(path, std::ios::binary);
    res.set_chunked_content_provider(
        "application/octet-stream", // Content-Type
        [file, path](size_t offset, httplib::DataSink &sink) {
            char buffer[MAX_STREAM_SIZE] = {0};
            file->read(buffer, sizeof(buffer));
            std::streamsize bytes_read = file->gcount();
            if (bytes_read > 0) {
                sink.write(buffer, bytes_read);
                return true;
            }
            else {
                sink.done();
                file->close();
                delete file;
                // 不删除保证可以重复下载
                // std::filesystem::remove_all(path);
                return false;
            }
        }
    );
}

void StrategyNodeHandler::put(const httplib::Request& req, httplib::Response& res) {
    // 检查是否是multipart/form-data
    if (!req.has_file("file")) {
        res.status = 400;
        res.set_content("No file uploaded", "text/plain");
        return;
    }
    
    // 获取上传的文件
    const auto& file = req.get_file_value("file");
    
    // 打印文件信息
    std::cout << "File name: " << file.filename << std::endl;
    std::cout << "Content type: " << file.content_type << std::endl;
    std::cout << "File size: " << file.content.size() << " bytes" << std::endl;
    
    try {
        auto& cfg = _server->GetConfig();
        // 保存文件到指定目录
        auto dir = cfg.GetDatabasePath() + "/model";
        auto save_path = dir + "/" + file.filename;

        // 确保上传目录存在
        std::filesystem::create_directories(dir);
        
        // 写入文件
        std::ofstream ofs(save_path, std::ios::binary);
        if (!ofs) {
            res.status = 500;
            res.set_content("Failed to save file", "text/plain");
            return;
        }
        
        ofs.write(file.content.data(), file.content.size());
        ofs.close();
        
        // 返回成功响应
        res.set_content("{'message':'" + file.filename + " upload success'}", "application/json");
        
    } catch (const std::exception& e) {
        res.status = 500;
        res.set_content("{message: '" + std::string(e.what()) + "'}", "text/plain");
    }
}