#include "Handler/RiskFactorHandler.h"
#include "server.h"
#include "Data/DataPipeline.h"
#include "Metric/SystemicCorrelation.h"
#include "Util/QuoteDB.h"
#include "Util/datetime.h"
#include "Util/string_algorithm.h"
#include "Util/system.h"
#include "json.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

constexpr int kMaxStale = 10;
constexpr int kMinStocks = 30;

void SendError(httplib::Response& res, int status, const std::string& error,
               const std::string& why, const std::string& fix, const std::string& example) {
    nlohmann::json body;
    body["error"] = error;
    body["why"] = why;
    body["fix"] = fix;
    body["example"] = example;
    res.status = status;
    res.set_content(body.dump(), "application/json");
}

bool ParseDateParam(const std::string& raw, const char* name, std::string& out, std::string& err) {
    out.clear();
    if (raw.empty()) return true;
    try {
        const long long unix_seconds = std::stoll(raw);
        out = ToString(static_cast<time_t>(unix_seconds), "%Y-%m-%d");
    } catch (const std::exception&) {
        err = std::string("invalid ") + name + "='" + raw + "', expected Unix seconds";
        return false;
    }
    return true;
}

/// body 里的日期：Unix 秒（数字或数字串）或 YYYY-MM-DD
bool ParseBodyDate(const nlohmann::json& body, const char* name, std::string& out,
                   std::string& err) {
    out.clear();
    if (!body.contains(name)) return true;
    const auto& value = body[name];
    if (value.is_null()) return true;
    if (value.is_number_integer() || value.is_number_unsigned()) {
        return ParseDateParam(std::to_string(value.get<long long>()), name, out, err);
    }
    if (value.is_number_float()) {
        const long long seconds = static_cast<long long>(value.get<double>());
        return ParseDateParam(std::to_string(seconds), name, out, err);
    }
    if (value.is_string()) {
        const std::string raw = trim(value.get<std::string>());
        if (raw.empty()) return true;
        try {
            const long long unix_seconds = std::stoll(raw);
            out = ToString(static_cast<time_t>(unix_seconds), "%Y-%m-%d");
            return true;
        } catch (const std::exception&) {
            out = raw;
            return true;
        }
    }
    err = std::string("invalid ") + name + ", expected Unix seconds or YYYY-MM-DD";
    return false;
}

/// body 里的 symbols：字符串数组或逗号分隔字符串
bool CollectSymbols(const nlohmann::json& value, std::vector<std::string>& symbols) {
    if (value.is_array()) {
        for (const auto& item : value) {
            if (!item.is_string()) return false;
            for (const String& sym : split_list(item.get<std::string>())) {
                symbols.push_back(sym);
            }
        }
        return true;
    }
    if (value.is_string()) {
        for (const String& sym : split_list(value.get<std::string>())) {
            symbols.push_back(sym);
        }
        return true;
    }
    return false;
}

int IntervalStep(const std::string& interval) {
    if (interval.empty() || interval == "1d") return 1;
    if (interval == "1w") return 5;
    if (interval == "1m") return 21;
    return 0;
}

/// 日线一天只更新一次，故 TTL 取 1 小时：覆盖盘中重复请求，新导入数据最多滞后 1 小时。
constexpr std::chrono::hours kCacheTtl{1};
constexpr std::chrono::hours kScheduledCacheTtl{48};

struct CachedFactor {
    nlohmann::json _model;
    nlohmann::json _systemic;   ///< 未抽样的逐日序列，由各请求按 interval 抽样
    std::chrono::steady_clock::time_point _expires;
};

struct FactorResult {
    nlohmann::json _model;
    nlohmann::json _systemic;
};

enum class SystemicFailStage {
    LoadPanel,
    Estimate,
};

std::mutex g_cache_mutex;
std::unordered_map<std::string, std::shared_ptr<const CachedFactor>> g_cache;

/// 行情库内这批标的的最新 bar 日期 (YYYY-MM-DD); 取不到返回空串
std::string LatestBarDate(const std::vector<std::string>& symbols) {
    auto& quoteDB = QuoteDB::instance();
    if (!quoteDB.isInitialized() || symbols.empty()) return {};
    std::set<std::string> wanted;
    for (const std::string& sym : symbols) wanted.insert(toInternalSymbol(sym));

    std::string latest;
    for (const QuoteDB::SymbolTimeRange& range : quoteDB.getSymbolTimeRanges("stock_1d")) {
        if (!wanted.count(get_symbol(range.symbol))) continue;
        if (range.end_time.size() < 10) continue;
        const std::string day = range.end_time.substr(0, 10);
        if (day > latest) latest = day;
    }
    return latest;
}

std::string BuildCacheKey(const std::string& data_root, const std::vector<std::string>& symbols,
                          const std::string& start_date, const std::string& end_date,
                          const std::string& data_version) {
    std::string key;
    key.reserve(data_root.size() + symbols.size() * 10 + 96);
    key += data_root;
    key += '|';
    key += start_date;
    key += '|';
    key += end_date;
    key += '|';
    key += data_version;
    key += '|';
    key += std::to_string(kMaxStale);
    key += '|';
    key += std::to_string(kMinStocks);
    key += '|';
    for (const std::string& symbol : symbols) {
        key += symbol;
        key += ',';
    }
    return key;
}

long long NowUnixSeconds() {
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

std::string PersistPath(const std::string& data_root) {
    return data_root + "/risk/systemic_factor.json";
}

void PutCache(const std::string& key, std::shared_ptr<const CachedFactor> entry) {
    std::lock_guard<std::mutex> lock(g_cache_mutex);
    const auto now = std::chrono::steady_clock::now();
    for (auto it = g_cache.begin(); it != g_cache.end();) {
        if (now >= it->second->_expires) {
            it = g_cache.erase(it);
        } else {
            ++it;
        }
    }
    g_cache[key] = std::move(entry);
}

void SavePersisted(const std::string& data_root, const std::string& cache_key,
                   const CachedFactor& factor) {
    const long long remaining = std::chrono::duration_cast<std::chrono::seconds>(
        factor._expires - std::chrono::steady_clock::now()).count();
    if (remaining <= 0) return;

    nlohmann::json j;
    j["cache_key"] = cache_key;
    j["expires_at"] = NowUnixSeconds() + remaining;
    j["model"] = factor._model;
    j["systemic"] = factor._systemic;

    const std::string path = PersistPath(data_root);
    std::error_code ec;
    const std::filesystem::path p(path);
    if (p.has_parent_path()) {
        std::filesystem::create_directories(p.parent_path(), ec);
    }
    const std::string tmp = path + ".tmp";
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            WARN("[RiskFactor] 缓存写入失败: {}", path);
            return;
        }
        const std::string data = j.dump();
        ofs.write(data.data(), static_cast<std::streamsize>(data.size()));
        if (!ofs.good()) {
            WARN("[RiskFactor] 缓存写入失败: {}", path);
            return;
        }
    }
    std::filesystem::remove(path, ec);
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        WARN("[RiskFactor] 缓存替换失败: {}", ec.message());
        std::filesystem::remove(tmp, ec);
    }
}

std::shared_ptr<const CachedFactor> LoadPersisted(const std::string& data_root,
                                                  const std::string& cache_key) {
    std::ifstream ifs(PersistPath(data_root));
    if (!ifs.is_open()) return nullptr;
    try {
        nlohmann::json j;
        ifs >> j;
        if (!j.is_object()) return nullptr;
        if (j.value("cache_key", std::string()) != cache_key) return nullptr;
        const long long expires_at = j.value("expires_at", 0LL);
        const long long now = NowUnixSeconds();
        if (expires_at <= now) return nullptr;
        if (!j.contains("model") || !j.contains("systemic")) return nullptr;
        auto entry = std::make_shared<CachedFactor>();
        entry->_model = j["model"];
        entry->_systemic = j["systemic"];
        entry->_expires = std::chrono::steady_clock::now() +
                          std::chrono::seconds(expires_at - now);
        return entry;
    } catch (const std::exception& e) {
        WARN("[RiskFactor] 缓存读取失败: {}", e.what());
        return nullptr;
    }
}

/// 从 quote.db 的 stock_1d 读收盘价, 按标的归组。
/// start_date / end_date 为空表示该端不限; 收盘价优先取后复权 (adj_close),
/// 没有则退回原始价。
bool LoadCloseSeriesFromQuoteDb(const std::string& data_root,
                                const std::vector<symbol_t>& symbols,
                                const std::string& start_date,
                                const std::string& end_date,
                                std::vector<SystemicCloseSeries>& out,
                                std::string* err) {
    out.clear();
    auto fail = [&](const std::string& msg) {
        if (err) *err = msg;
        return false;
    };
    if (symbols.empty()) return fail("标的列表为空");

    auto& quoteDB = QuoteDB::instance();
    if (!quoteDB.isInitialized() && !quoteDB.init(data_root + "/quote", "quote.db")) {
        return fail("无法打开行情库: " + data_root + "/quote/quote.db");
    }

    const std::vector<QuoteBar> bars =
        quoteDB.querySymbols("stock_1d", symbols, start_date, end_date);
    if (bars.empty()) {
        return fail("行情库 stock_1d 在查询窗口内没有日线 (start=" +
                    (start_date.empty() ? std::string("不限") : start_date) + " end=" +
                    (end_date.empty() ? std::string("不限") : end_date) + ")");
    }

    // 按入参顺序建槽位, 再逐行填入收盘价
    std::map<std::string, size_t> slotOf;
    out.resize(symbols.size());
    for (size_t i = 0; i < symbols.size(); ++i) {
        out[i]._symbol = symbols[i];
        slotOf[get_symbol(symbols[i])] = i;
    }

    for (const QuoteBar& bar : bars) {
        const auto slot = slotOf.find(bar.symbol);
        if (slot == slotOf.end()) continue;
        if (bar.datetime.size() < 10) continue;
        const time_t raw = FromStr(bar.datetime.substr(0, 10), "%Y-%m-%d");
        if (raw == static_cast<time_t>(-1)) continue;
        const double close = bar.adj_close > 0.0 ? bar.adj_close : bar.close;
        if (!std::isfinite(close)) continue;
        out[slot->second]._closes[DateOnly(raw)] = close;
    }
    return true;
}

bool ComputeSystemic(const std::string& data_root, const std::vector<std::string>& symbols,
                     const std::string& start_date, const std::string& end_date,
                     FactorResult& out, SystemicFailStage* fail_stage, std::string* err) {
    // 未给起点时默认取最近 3 年
    std::string window_start = start_date;
    if (window_start.empty()) {
        window_start = ToString(ShiftDay(Now(), -3 * 365), "%Y-%m-%d");
    }

    std::vector<symbol_t> db_symbols;
    db_symbols.reserve(symbols.size());
    for (const std::string& sym : symbols) {
        const std::string internal = toInternalSymbol(sym);
        if (internal.empty()) continue;
        db_symbols.push_back(to_symbol(internal));
    }

    std::vector<SystemicCloseSeries> series;
    std::string load_err;
    if (!LoadCloseSeriesFromQuoteDb(data_root, db_symbols, window_start, end_date, series,
                                    &load_err)) {
        if (fail_stage) *fail_stage = SystemicFailStage::LoadPanel;
        if (err) *err = load_err;
        return false;
    }

    SystemicPanel panel;
    String panel_err;
    if (!build_systemic_panel(series, window_start, end_date, kMaxStale, kMinStocks, panel,
                              &panel_err)) {
        if (fail_stage) *fail_stage = SystemicFailStage::LoadPanel;
        if (err) *err = std::string(panel_err.c_str());
        return false;
    }

    std::vector<double> qhat;
    std::vector<double> trials;
    qhat.reserve(panel._stats.size());
    trials.reserve(panel._stats.size());
    for (const SystemicDailyStat& stat : panel._stats) {
        qhat.push_back((stat._tau_sys + 1.0) / 2.0);
        const double m = static_cast<double>(stat._total);
        trials.push_back(m * (m - 1.0) / 2.0);
    }

    ScoreDrivenParams model;
    String estimate_err;
    if (!estimate_score_driven(qhat, trials, model, &estimate_err)) {
        if (fail_stage) *fail_stage = SystemicFailStage::Estimate;
        if (err) *err = std::string(estimate_err.c_str());
        return false;
    }

    const double eta1 = initial_eta(qhat, 42);
    const std::vector<SystemicFactorPoint> points = filter_systemic_series(panel._stats, model, eta1);

    double numer = 0.0;
    double denom = 0.0;
    for (size_t i = 0; i < points.size() && i < qhat.size(); ++i) {
        const double q = points[i]._q;
        numer += (qhat[i] - q) * (qhat[i] - q);
        denom += q * (1.0 - q) / trials[i];
    }
    const double overdispersion = denom != 0.0 ? numer / denom : 0.0;

    out._model = nlohmann::json::object();
    out._model["omega"] = model._omega;
    out._model["alpha"] = model._alpha;
    out._model["beta"] = model._beta;
    out._model["halflife_days"] = model.HalfLife();
    out._model["overdispersion"] = overdispersion;
    out._systemic = nlohmann::json::array();
    for (const SystemicFactorPoint& point : points) {
        nlohmann::json item;
        item["date"] = ToString(point._date, "%Y-%m-%d");
        item["rho"] = point._rho;
        item["tau"] = point._tau;
        item["tau_raw"] = point._tau_raw;
        item["eta"] = point._eta;
        item["q"] = point._q;
        item["breadth"] = point._breadth;
        item["up"] = point._up;
        item["down"] = point._down;
        item["n_stocks"] = point._n_stocks;
        out._systemic.push_back(std::move(item));
    }
    return true;
}

}  // namespace

bool RiskFactorHandler::PrecomputeSystemic(const std::string& data_root,
                                           const std::vector<std::string>& symbols,
                                           const std::string& start_date,
                                           const std::string& end_date,
                                           const std::string& target_day,
                                           std::string* err) {
    const std::vector<std::string> normalized = normalizeSymbols(symbols);
    auto fail = [&](const std::string& msg) {
        if (err) *err = msg;
        return false;
    };
    if (normalized.empty()) return fail("missing symbols");
    if (normalized.size() < static_cast<size_t>(kMinStocks)) {
        return fail("too few symbols: " + std::to_string(normalized.size()));
    }
    if (!std::filesystem::exists(data_root)) {
        return fail("data directory not found: " + data_root);
    }

    FactorResult result;
    std::string compute_err;
    if (!ComputeSystemic(data_root, normalized, start_date, end_date, result, nullptr,
                         &compute_err)) {
        return fail(compute_err);
    }

    // 序列末日期落后于目标交易日就不再发布
    if (!target_day.empty() && !result._systemic.empty()) {
        const std::string last_date = result._systemic.back().value("date", std::string());
        if (!last_date.empty() && last_date < target_day) {
            return fail("面板末日期 " + last_date + " 落后于目标交易日 " + target_day);
        }
    }

    auto entry = std::make_shared<CachedFactor>();
    entry->_model = std::move(result._model);
    entry->_systemic = std::move(result._systemic);
    entry->_expires = std::chrono::steady_clock::now() + kScheduledCacheTtl;

    const std::string cache_key =
        BuildCacheKey(data_root, normalized, start_date, end_date, LatestBarDate(normalized));
    PutCache(cache_key, entry);
    SavePersisted(data_root, cache_key, *entry);
    return true;
}

bool RiskFactorHandler::parseQuery(const httplib::Request& req, FactorParams& params,
                                   httplib::Response& res) const {
    params._action = req.get_param_value("action");
    if (params._action.empty()) params._action = "all";
    params._interval = req.get_param_value("interval");
    if (params._interval.empty()) params._interval = "1d";

    std::string date_err;
    if (!ParseDateParam(req.get_param_value("start"), "start", params._startDate, date_err) ||
        !ParseDateParam(req.get_param_value("end"), "end", params._endDate, date_err)) {
        SendError(res, 400, "invalid time range", date_err,
                  "pass start/end as Unix seconds (empty means unbounded)",
                  "GET /v0/risk/factor?action=systemic&start=1764547200&end=1767225600");
        return false;
    }

    for (const String& sym : split_list(req.get_param_value("symbol"))) {
        params._symbols.push_back(sym);
    }
    return true;
}

bool RiskFactorHandler::parseBody(const httplib::Request& req, FactorParams& params,
                                  httplib::Response& res) const {
    nlohmann::json body;
    try {
        body = nlohmann::json::parse(req.body);
    } catch (const std::exception& e) {
        SendError(res, 400, "invalid JSON body", e.what(),
                  "body must be a JSON object, e.g. "
                  "{\"action\":\"systemic\",\"symbols\":[\"600000.SH\"]}",
                  "POST /v0/risk/factor");
        return false;
    }
    if (!body.is_object()) {
        SendError(res, 400, "invalid JSON body", "body must be a JSON object",
                  "post {\"action\":\"systemic\",\"symbols\":[\"600000.SH\"]}",
                  "POST /v0/risk/factor");
        return false;
    }

    params._action = body.value("action", std::string("all"));
    params._interval = body.value("interval", std::string("1d"));

    std::string date_err;
    if (!ParseBodyDate(body, "start", params._startDate, date_err) ||
        !ParseBodyDate(body, "end", params._endDate, date_err)) {
        SendError(res, 400, "invalid time range", date_err,
                  "pass start/end as Unix seconds or YYYY-MM-DD",
                  "POST /v0/risk/factor {\"start\":1764547200,\"end\":1767225600}");
        return false;
    }

    const char* keys[] = {"symbols", "symbol"};
    for (const char* key : keys) {
        if (!body.contains(key) || body[key].is_null()) continue;
        if (!CollectSymbols(body[key], params._symbols)) {
            SendError(res, 400, "invalid " + std::string(key),
                      "must be an array of strings or a comma separated string",
                      "pass [\"600000.SH\",\"600036.SH\"]",
                      "POST /v0/risk/factor");
            return false;
        }
        break;
    }
    return true;
}

void RiskFactorHandler::get(const httplib::Request& req, httplib::Response& res) {
    FactorParams params;
    if (!parseQuery(req, params, res)) return;
    compute(params, res);
}

void RiskFactorHandler::post(const httplib::Request& req, httplib::Response& res) {
    FactorParams params;
    if (trim(req.body).empty()) {
        if (!parseQuery(req, params, res)) return;
    } else if (!parseBody(req, params, res)) {
        return;
    }
    compute(params, res);
}

void RiskFactorHandler::compute(const FactorParams& params, httplib::Response& res) const {
    const std::string action = params._action;
    if (action != "all" && action != "systemic" && action != "liquidity") {
        SendError(res, 400, "invalid action '" + action + "'",
                  "action must be one of all|systemic|liquidity",
                  "pass action=all, action=systemic or action=liquidity",
                  "GET /v0/risk/factor?action=systemic");
        return;
    }

    const int step = IntervalStep(params._interval);
    if (step == 0) {
        SendError(res, 400, "invalid interval '" + params._interval + "'",
                  "interval must be one of 1d|1w|1m",
                  "pass interval=1d, interval=1w or interval=1m (default 1d)",
                  "GET /v0/risk/factor?action=systemic&interval=1w");
        return;
    }

    if (action == "liquidity") {
        nlohmann::json body;
        body["action"] = action;
        body["liquidity"] = nlohmann::json::array();
        res.status = 200;
        res.set_content(body.dump(), "application/json");
        return;
    }

    const std::vector<std::string> symbols = normalizeSymbols(params._symbols);
    if (symbols.empty()) {
        SendError(res, 400, "missing symbols",
                  "计算 universe 必须由调用方指定，服务端不再自动读成分股文件",
                  "先 GET /v0/index?action=constituents 取名单，再把标的传进来："
                  "GET 用 symbol=600000.SH,600036.SH，POST 用 body 的 symbols 数组",
                  "POST /v0/risk/factor {\"action\":\"systemic\",\"symbols\":[\"600000.SH\"]}");
        return;
    }
    if (symbols.size() < static_cast<size_t>(kMinStocks)) {
        SendError(res, 400, "too few symbols",
                  "只有 " + std::to_string(symbols.size()) + " 只标的，"
                  "每日有效标的数不足 min_stocks=" + std::to_string(kMinStocks) +
                  "，每个交易日都会被剔除",
                  "补足标的数量，或确认这些标的在 quote.db 的 stock_1d 表里都有日线",
                  "GET /v0/index?action=constituents");
        return;
    }

    const std::string data_root = _server->GetConfig().GetDatabasePath();
    if (!std::filesystem::exists(data_root)) {
        SendError(res, 503, "data directory not found: " + data_root,
                  "server database path does not exist, quote.db is unavailable",
                  "set the correct database path in server config",
                  "GET /v0/risk/factor?action=systemic&symbol=600000.SH");
        return;
    }

    const std::string start_date = params._startDate;
    const std::string end_date = params._endDate;
    const std::string data_version = LatestBarDate(symbols);

    const std::string cache_key =
        BuildCacheKey(data_root, symbols, start_date, end_date, data_version);
    std::shared_ptr<const CachedFactor> cached;
    {
        std::lock_guard<std::mutex> lock(g_cache_mutex);
        const auto it = g_cache.find(cache_key);
        if (it != g_cache.end() && std::chrono::steady_clock::now() < it->second->_expires) {
            cached = it->second;
        }
    }

    // 序列末日期相对最近一个已收盘交易日的滞后情况
    const std::string target_day = DataPipeline::TargetTradingDay();

    auto fill_response = [&](const CachedFactor& factor) {
        nlohmann::json body;
        body["action"] = action;
        body["model"] = factor._model;
        nlohmann::json systemic = nlohmann::json::array();
        for (size_t i = 0; i < factor._systemic.size(); i += static_cast<size_t>(step)) {
            systemic.push_back(factor._systemic[i]);
        }
        body["systemic"] = std::move(systemic);
        const std::string last_date =
            factor._systemic.empty() ? std::string()
                                     : factor._systemic.back().value("date", std::string());
        const bool stale = !last_date.empty() && !target_day.empty() && last_date < target_day;
        body["freshness"] = {
            {"last_date", last_date},
            {"target_date", target_day},
            {"stale", stale},
            {"lag_days", stale ? DaysBetween(last_date, target_day) : 0},
        };
        if (action == "all") body["liquidity"] = nlohmann::json::array();
        res.status = 200;
        res.set_content(body.dump(), "application/json");
    };

    if (cached) {
        fill_response(*cached);
        return;
    }

    cached = LoadPersisted(data_root, cache_key);
    if (cached) {
        PutCache(cache_key, cached);
        fill_response(*cached);
        return;
    }

    FactorResult result;
    SystemicFailStage fail_stage = SystemicFailStage::LoadPanel;
    std::string compute_err;
    if (!ComputeSystemic(data_root, symbols, start_date, end_date, result, &fail_stage,
                         &compute_err)) {
        if (fail_stage == SystemicFailStage::LoadPanel) {
            SendError(res, 500, "build_systemic_panel failed", compute_err,
                      "确认 quote.db 的 stock_1d 表已导入这些标的, 且覆盖请求的日期区间",
                      "GET /v0/risk/factor?action=systemic&symbol=600000.SH");
        } else {
            SendError(res, 500, "estimate_score_driven failed", compute_err,
                      "check that the panel covers enough trading days with at least min_stocks names",
                      "GET /v0/risk/factor?action=systemic&symbol=600000.SH&start=1704067200");
        }
        return;
    }

    const auto entry = std::make_shared<CachedFactor>();
    entry->_model = std::move(result._model);
    entry->_systemic = std::move(result._systemic);
    entry->_expires = std::chrono::steady_clock::now() + kCacheTtl;
    PutCache(cache_key, entry);
    fill_response(*entry);
}
