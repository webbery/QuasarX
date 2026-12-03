#include "Handler/RiskFactorHandler.h"
#include "server.h"
#include "Metric/SystemicCorrelation.h"
#include "Util/datetime.h"
#include "json.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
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

std::string Trim(const std::string& s) {
    const size_t begin = s.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) return "";
    const size_t end = s.find_last_not_of(" \t\r\n");
    return s.substr(begin, end - begin + 1);
}

bool IsAllDigits(const std::string& s) {
    if (s.empty()) return false;
    for (const char ch : s) {
        if (ch < '0' || ch > '9') return false;
    }
    return true;
}

std::vector<std::string> SplitSymbols(const std::string& raw) {
    std::vector<std::string> symbols;
    size_t begin = 0;
    while (begin <= raw.size()) {
        const size_t comma = raw.find(',', begin);
        const std::string part = Trim(raw.substr(begin, comma == std::string::npos
                                                            ? std::string::npos
                                                            : comma - begin));
        if (!part.empty()) symbols.push_back(part);
        if (comma == std::string::npos) break;
        begin = comma + 1;
    }
    return symbols;
}

/// 表头: 日期,成分券代码,成分券名称,权重,cls; 第 2 列为 6 位代码
bool LoadConstituentSymbols(const std::string& path, std::vector<std::string>& symbols,
                            std::string& err) {
    std::ifstream ifs(path);
    if (!ifs) {
        err = "cannot open " + path;
        return false;
    }
    std::string line;
    std::getline(ifs, line);
    while (std::getline(ifs, line)) {
        const size_t c1 = line.find(',');
        if (c1 == std::string::npos) continue;
        const size_t c2 = line.find(',', c1 + 1);
        if (c2 == std::string::npos) continue;
        const std::string code = Trim(line.substr(c1 + 1, c2 - c1 - 1));
        if (code.size() != 6 || !IsAllDigits(code)) continue;
        symbols.push_back(code + ".SH");
    }
    if (symbols.empty()) {
        err = "no constituent codes in " + path;
        return false;
    }
    return true;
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

int IntervalStep(const std::string& interval) {
    if (interval.empty() || interval == "1d") return 1;
    if (interval == "1w") return 5;
    if (interval == "1m") return 21;
    return 0;
}

/// 全量 2199 只的 load+QML+filter 约 58 秒，必须进程内缓存。
/// 日线一天只更新一次，故 TTL 取 1 小时：覆盖盘中重复请求，新导入数据最多滞后 1 小时。
constexpr std::chrono::hours kCacheTtl{1};

struct CachedFactor {
    nlohmann::json _model;
    nlohmann::json _systemic;   ///< 未抽样的逐日序列，由各请求按 interval 抽样
    std::chrono::steady_clock::time_point _expires;
};

std::mutex g_cache_mutex;
std::unordered_map<std::string, std::shared_ptr<const CachedFactor>> g_cache;

std::string BuildCacheKey(const std::string& data_root, const std::vector<std::string>& symbols,
                          const std::string& start_date, const std::string& end_date) {
    std::string key;
    key.reserve(data_root.size() + symbols.size() * 10 + 64);
    key += data_root;
    key += '|';
    key += start_date;
    key += '|';
    key += end_date;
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

}  // namespace

void RiskFactorHandler::get(const httplib::Request& req, httplib::Response& res) {
    std::string action = req.get_param_value("action");
    if (action.empty()) action = "all";
    if (action != "all" && action != "systemic" && action != "liquidity") {
        SendError(res, 400, "invalid action '" + action + "'",
                  "action must be one of all|systemic|liquidity",
                  "pass action=all, action=systemic or action=liquidity",
                  "GET /v0/risk/factor?action=systemic");
        return;
    }

    const std::string interval = req.get_param_value("interval");
    const int step = IntervalStep(interval);
    if (step == 0) {
        SendError(res, 400, "invalid interval '" + interval + "'",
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

    const std::string data_root = _server->GetConfig().GetDatabasePath();
    const std::string daily_dir = data_root + "/stock_hfq/daily";
    if (!std::filesystem::exists(data_root)) {
        SendError(res, 503, "data directory not found: " + data_root,
                  "server database path does not exist, stock_hfq/daily is unavailable",
                  "set the correct database path in server config or create data/stock_hfq/daily",
                  "GET /v0/risk/factor?action=systemic&symbol=600000.SH");
        return;
    }
    if (!std::filesystem::exists(daily_dir)) {
        SendError(res, 503, "daily bars directory not found: " + daily_dir,
                  "load_systemic_panel reads {symbol}.csv from data/stock_hfq/daily",
                  "download hfq daily CSV into data/stock_hfq/daily/",
                  "GET /v0/risk/factor?action=systemic&symbol=600000.SH");
        return;
    }

    std::string start_date;
    std::string end_date;
    std::string date_err;
    if (!ParseDateParam(req.get_param_value("start"), "start", start_date, date_err) ||
        !ParseDateParam(req.get_param_value("end"), "end", end_date, date_err)) {
        SendError(res, 400, "invalid time range", date_err,
                  "pass start/end as Unix seconds (empty means unbounded)",
                  "GET /v0/risk/factor?action=systemic&start=1764547200&end=1767225600");
        return;
    }

    std::vector<std::string> symbols = SplitSymbols(req.get_param_value("symbol"));
    if (symbols.empty()) {
        std::string symbol_err;
        if (!LoadConstituentSymbols(data_root + "/index_constituents/sse_000001.csv", symbols,
                                    symbol_err)) {
            SendError(res, 503, "failed to load constituent symbols", symbol_err,
                      "download sse_000001.csv into data/index_constituents/ or pass symbol=",
                      "GET /v0/risk/factor?action=systemic&symbol=600000.SH,600036.SH");
            return;
        }
    }

    const std::string cache_key = BuildCacheKey(data_root, symbols, start_date, end_date);
    std::shared_ptr<const CachedFactor> cached;
    {
        std::lock_guard<std::mutex> lock(g_cache_mutex);
        const auto it = g_cache.find(cache_key);
        if (it != g_cache.end() && std::chrono::steady_clock::now() < it->second->_expires) {
            cached = it->second;
        }
    }

    auto fill_response = [&](const CachedFactor& factor) {
        nlohmann::json body;
        body["action"] = action;
        body["model"] = factor._model;
        nlohmann::json systemic = nlohmann::json::array();
        for (size_t i = 0; i < factor._systemic.size(); i += static_cast<size_t>(step)) {
            systemic.push_back(factor._systemic[i]);
        }
        body["systemic"] = std::move(systemic);
        if (action == "all") body["liquidity"] = nlohmann::json::array();
        res.status = 200;
        res.set_content(body.dump(), "application/json");
    };

    if (cached) {
        fill_response(*cached);
        return;
    }

    SystemicPanel panel;
    String err;
    if (!load_systemic_panel(daily_dir, symbols, start_date, end_date, kMaxStale, kMinStocks, panel,
                             &err)) {
        SendError(res, 500, "load_systemic_panel failed", err,
                  "ensure each symbol has data/stock_hfq/daily/{symbol}.csv with header "
                  "datetime,open,close,high,low,volume,turnover",
                  "GET /v0/risk/factor?action=systemic&symbol=600000.SH");
        return;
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

    ScoreDrivenParams params;
    if (!estimate_score_driven(qhat, trials, params, &err)) {
        SendError(res, 500, "estimate_score_driven failed", err,
                  "check that the panel covers enough trading days with at least min_stocks names",
                  "GET /v0/risk/factor?action=systemic&symbol=600000.SH&start=1704067200");
        return;
    }

    const double eta1 = initial_eta(qhat, 42);
    const std::vector<SystemicFactorPoint> points = filter_systemic_series(panel._stats, params, eta1);

    double numer = 0.0;
    double denom = 0.0;
    for (size_t i = 0; i < points.size() && i < qhat.size(); ++i) {
        const double q = points[i]._q;
        numer += (qhat[i] - q) * (qhat[i] - q);
        denom += q * (1.0 - q) / trials[i];
    }
    const double overdispersion = denom != 0.0 ? numer / denom : 0.0;

    const auto entry = std::make_shared<CachedFactor>();
    entry->_model["omega"] = params._omega;
    entry->_model["alpha"] = params._alpha;
    entry->_model["beta"] = params._beta;
    entry->_model["halflife_days"] = params.HalfLife();
    entry->_model["overdispersion"] = overdispersion;
    entry->_systemic = nlohmann::json::array();
    for (const SystemicFactorPoint& point : points) {
        nlohmann::json item;
        item["date"] = ToString(point._date, "%Y-%m-%d");
        item["rho"] = point._rho;
        item["tau"] = point._tau;
        item["eta"] = point._eta;
        item["q"] = point._q;
        item["breadth"] = point._breadth;
        item["up"] = point._up;
        item["down"] = point._down;
        item["n_stocks"] = point._n_stocks;
        entry->_systemic.push_back(std::move(item));
    }
    entry->_expires = std::chrono::steady_clock::now() + kCacheTtl;

    {
        std::lock_guard<std::mutex> lock(g_cache_mutex);
        const auto now = std::chrono::steady_clock::now();
        for (auto it = g_cache.begin(); it != g_cache.end();) {
            if (now >= it->second->_expires) {
                it = g_cache.erase(it);
            } else {
                ++it;
            }
        }
        g_cache[cache_key] = entry;
    }

    fill_response(*entry);
}
