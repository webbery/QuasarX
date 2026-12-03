#include "Metric/SystemicCorrelation.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <limits>
#include <map>
#include <numbers>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace {

// q 要同时进 log 和 sqrt(q(1-q)), 特意在 0/1 附近留出安全余量, 否则 QML 在极端
// 一致率下会出现 inf/NaN 梯度.
constexpr double kProbEps = 1e-9;
constexpr double kVarEps = 1e-12;
constexpr double kBigPenalty = 1e18;
constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

double Clamp(double v, double lo, double hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

std::string Trim(const std::string& s) {
    size_t b = 0;
    size_t e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b])) != 0) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1])) != 0) --e;
    return s.substr(b, e - b);
}

std::string ToStd(const String& s) { return std::string(s.c_str()); }

std::vector<std::string> SplitCsv(const std::string& line) {
    std::vector<std::string> out;
    std::string cur;
    for (char ch : line) {
        if (ch == ',') {
            out.push_back(Trim(cur));
            cur.clear();
        } else if (ch != '\r' && ch != '\n') {
            cur.push_back(ch);
        }
    }
    out.push_back(Trim(cur));
    return out;
}

// 只接受 YYYY-MM-DD; 统一用本地时区零点转 time_t, 保证同进程内比较与 start/end
// 过滤口径一致.
bool ParseDateToken(const std::string& tok, time_t& out) {
    int y = 0;
    int m = 0;
    int d = 0;
    if (std::sscanf(tok.c_str(), "%d-%d-%d", &y, &m, &d) != 3) return false;
    if (y < 1900 || y > 2200 || m < 1 || m > 12 || d < 1 || d > 31) return false;
    std::tm tm{};
    tm.tm_year = y - 1900;
    tm.tm_mon = m - 1;
    tm.tm_mday = d;
    tm.tm_hour = 0;
    tm.tm_min = 0;
    tm.tm_sec = 0;
    tm.tm_isdst = -1;
    out = std::mktime(&tm);
    return out != static_cast<time_t>(-1);
}

void SetFourPartError(String* err, const std::string& what, const std::string& why,
                      const std::string& how, const std::string& example) {
    if (err == nullptr) return;
    const std::string msg = "【发生了什么】" + what + "\n【为什么】" + why + "\n【怎么改】" +
                            how + "\n【示例】" + example;
    err->assign(msg.begin(), msg.end());
}

// 直接用 Eigen 定长向量, 省掉 std::array 的逐元素算术样板代码.
using ParamPoint = Eigen::Vector3d;   // {omega, beta, alpha}

// 优化器无约束, 用截断把参数钉在论文允许的区间内; 越界点即使瞬时取到, 也只是
// 贴着边界搜索, 不会让 beta 进入发散区间.
ParamPoint ClampParams(const ParamPoint& p) {
    ParamPoint q = p;
    q[0] = Clamp(q[0], -5.0 + 1e-9, 5.0 - 1e-9);
    q[1] = Clamp(q[1], 0.5 + 1e-9, 0.9999 - 1e-9);
    q[2] = Clamp(q[2], 1e-6, 5.0 - 1e-12);
    return q;
}

// 负对数似然: -Σ [X log q + (N-X) log(1-q)], η 按 score-driven 递推推进.
double SystemicNll(const ParamPoint& p, const std::vector<double>& qhat,
                   const std::vector<double>& trials, double eta1) {
    const double omega = p[0];
    const double beta = p[1];
    const double alpha = p[2];
    double eta = eta1;
    double nll = 0.0;
    for (size_t i = 0; i < qhat.size(); ++i) {
        const double n = trials[i];
        if (!std::isfinite(qhat[i]) || !(n > 0.0) || !std::isfinite(n)) continue;
        const double qh = Clamp(qhat[i], kProbEps, 1.0 - kProbEps);
        const double q = Clamp(systemic_sigmoid(eta), kProbEps, 1.0 - kProbEps);
        const double x = qh * n;
        nll -= x * std::log(q) + (n - x) * std::log1p(-q);
        const double sd = std::sqrt(std::max(q * (1.0 - q), kVarEps));
        eta = omega + beta * eta + alpha * ((qh - q) / sd);
        if (!std::isfinite(eta)) return kBigPenalty;
        // 防止病态参数把 η 推到 exp 溢出区; [-500,500] 已远超 sigmoid 饱和点.
        eta = Clamp(eta, -500.0, 500.0);
    }
    return nll;
}

// 自实现 Nelder-Mead (3 参数). 不引入通用优化器: 目标函数只在此文件出现一次,
// 且需要边界截断与多起点, 通用库反而要写更多适配代码.
ParamPoint RunNelderMead(const std::vector<double>& qhat, const std::vector<double>& trials,
                         double eta1, const ParamPoint& x0, int max_iter) {
    auto objective = [&](const ParamPoint& p) { return SystemicNll(p, qhat, trials, eta1); };
    constexpr int kN = 3;
    std::array<ParamPoint, kN + 1> simplex{};
    std::array<double, kN + 1> value{};

    simplex[0] = ClampParams(x0);
    value[0] = objective(simplex[0]);
    constexpr double kStep[kN] = {0.5, 0.02, 0.1};
    for (int i = 0; i < kN; ++i) {
        ParamPoint p = simplex[0];
        p[i] += kStep[i];
        p = ClampParams(p);
        if (p[i] == simplex[0][i]) {
            // 起点已贴住上界, 反向下探才有真正的单纯形体积.
            p = simplex[0];
            p[i] -= kStep[i];
            p = ClampParams(p);
        }
        simplex[i + 1] = p;
        value[i + 1] = objective(p);
    }

    for (int iter = 0; iter < max_iter; ++iter) {
        std::array<int, kN + 1> order{0, 1, 2, 3};
        std::sort(order.begin(), order.end(), [&](int a, int b) { return value[a] < value[b]; });
        std::array<ParamPoint, kN + 1> sorted_simplex{};
        std::array<double, kN + 1> sorted_value{};
        for (int i = 0; i <= kN; ++i) {
            sorted_simplex[i] = simplex[order[i]];
            sorted_value[i] = value[order[i]];
        }
        simplex = sorted_simplex;
        value = sorted_value;

        double diameter = 0.0;
        for (int i = 1; i <= kN; ++i) {
            for (int j = 0; j < kN; ++j) {
                diameter = std::max(diameter, std::fabs(simplex[i][j] - simplex[0][j]));
            }
        }
        if (std::fabs(value[kN] - value[0]) <= 1e-12 * (std::fabs(value[0]) + 1.0) &&
            diameter <= 1e-9) {
            break;
        }

        ParamPoint centroid = ParamPoint::Zero();
        for (int i = 0; i < kN; ++i) {
            for (int j = 0; j < kN; ++j) centroid[j] += simplex[i][j] / static_cast<double>(kN);
        }

        ParamPoint xr = ClampParams(centroid + (centroid - simplex[kN]));
        const double fr = objective(xr);
        bool accepted = false;
        if (fr < value[0]) {
            const ParamPoint xe = ClampParams(centroid + 2.0 * (centroid - simplex[kN]));
            const double fe = objective(xe);
            if (fe < fr) {
                simplex[kN] = xe;
                value[kN] = fe;
            } else {
                simplex[kN] = xr;
                value[kN] = fr;
            }
            accepted = true;
        } else if (fr < value[kN - 1]) {
            simplex[kN] = xr;
            value[kN] = fr;
            accepted = true;
        }
        if (!accepted) {
            bool contracted = false;
            if (fr < value[kN]) {
                const ParamPoint xc = ClampParams(centroid + 0.5 * (centroid - simplex[kN]));
                const double fc = objective(xc);
                if (fc <= fr) {
                    simplex[kN] = xc;
                    value[kN] = fc;
                    contracted = true;
                }
            } else {
                const ParamPoint xc = ClampParams(centroid + 0.5 * (simplex[kN] - centroid));
                const double fc = objective(xc);
                if (fc < value[kN]) {
                    simplex[kN] = xc;
                    value[kN] = fc;
                    contracted = true;
                }
            }
            if (!contracted) {
                for (int i = 1; i <= kN; ++i) {
                    simplex[i] = ClampParams(simplex[0] + 0.5 * (simplex[i] - simplex[0]));
                    value[i] = objective(simplex[i]);
                }
            }
        }
    }
    return simplex[0];
}

struct ParsedSymbol {
    std::string _name;
    std::map<time_t, double> _closes;
};

// 每个标的沿并集日期轴走一遍: 记录上次收盘价与上次有行的位置, 用来区分
// "短期停牌(前值填充)" 和 "超过 max_stale 的退市".
struct CarryState {
    const std::map<time_t, double>* _closes = nullptr;
    double _prev_close = kNaN;
    long _last_seen = -1;
};

}  // namespace

double systemic_sigmoid(double x) {
    if (std::isnan(x)) return 0.5;
    if (x >= 0.0) {
        const double e = std::exp(-x);
        return 1.0 / (1.0 + e);
    }
    const double e = std::exp(x);
    return e / (1.0 + e);
}

SystemicDailyStat compute_systemic_daily_stat(time_t date, const std::vector<double>& returns) {
    SystemicDailyStat stat;
    stat._date = date;
    double sum = 0.0;
    int valid = 0;
    for (double r : returns) {
        if (!std::isfinite(r)) continue;
        ++valid;
        sum += r;
        if (r > 0.0) {
            ++stat._up;
        } else if (r < 0.0) {
            ++stat._down;
        }
        // 零收益计入有效样本但不改变 U/D, 与论文 M = U + D 的口径一致.
    }
    const int m = stat._up + stat._down;
    stat._total = m;
    stat._breadth = m > 0 ? static_cast<double>(stat._up - stat._down) / m : 0.0;
    stat._index_ret = valid > 0 ? sum / valid : 0.0;
    if (m >= 2) {
        stat._tau_sys =
            (static_cast<double>(m) * stat._breadth * stat._breadth - 1.0) / (m - 1);
    } else {
        // 一个标的(或全是零收益)时一致性无定义, 取 0 表示无信息.
        stat._tau_sys = 0.0;
    }
    const double sign_r = stat._index_ret > 0.0 ? 1.0 : (stat._index_ret < 0.0 ? -1.0 : 0.0);
    stat._tau_idx = sign_r * stat._breadth;
    stat._q_sys = (1.0 + stat._tau_sys) / 2.0;
    return stat;
}

double proposition1_error(const SystemicDailyStat& stat) {
    if (stat._total < 2) return 0.0;
    const double predicted =
        (static_cast<double>(stat._total) * stat._tau_idx * stat._tau_idx - 1.0) /
        (stat._total - 1);
    return std::fabs(stat._tau_sys - predicted);
}

double ScoreDrivenParams::HalfLife() const {
    if (!(_beta > 0.0 && _beta < 1.0)) return 0.0;
    return std::log(0.5) / std::log(_beta);
}

nlohmann::json ScoreDrivenParams::ToJson() const {
    nlohmann::json j;
    j["omega"] = _omega;
    j["alpha"] = _alpha;
    j["beta"] = _beta;
    j["half_life"] = HalfLife();
    return j;
}

ScoreDrivenFilter::ScoreDrivenFilter(const ScoreDrivenParams& params, double eta1)
    : _params(params), _eta(eta1) {}

void ScoreDrivenFilter::Advance(double qhat) {
    if (!std::isfinite(qhat)) return;
    const double q = Clamp(Q(), kProbEps, 1.0 - kProbEps);
    const double qh = Clamp(qhat, kProbEps, 1.0 - kProbEps);
    const double sd = std::sqrt(std::max(q * (1.0 - q), kVarEps));
    const double s = (qh - q) / sd;
    double eta = _params._omega + _params._beta * _eta + _params._alpha * s;
    if (!std::isfinite(eta)) eta = _eta;
    _eta = Clamp(eta, -500.0, 500.0);
}

double ScoreDrivenFilter::Q() const { return systemic_sigmoid(_eta); }

double ScoreDrivenFilter::Tau() const { return 2.0 * Q() - 1.0; }

double ScoreDrivenFilter::Rho() const { return std::sin(std::numbers::pi / 2.0 * Tau()); }

double initial_eta(const std::vector<double>& qhat, size_t n_init) {
    if (n_init == 0 || qhat.empty()) return 0.0;
    const size_t n = std::min(n_init, qhat.size());
    double sum = 0.0;
    size_t cnt = 0;
    for (size_t i = 0; i < n; ++i) {
        if (!std::isfinite(qhat[i])) continue;
        sum += Clamp(qhat[i], kProbEps, 1.0 - kProbEps);
        ++cnt;
    }
    if (cnt == 0) return 0.0;
    const double p = Clamp(sum / static_cast<double>(cnt), 1e-6, 1.0 - 1e-6);
    return std::log(p / (1.0 - p));
}

bool estimate_score_driven(const std::vector<double>& qhat, const std::vector<double>& trials,
                           ScoreDrivenParams& out, String* err) {
    out = ScoreDrivenParams{};
    if (qhat.size() != trials.size()) {
        SetFourPartError(err,
                         "qhat 与 trials 长度不一致 (" + std::to_string(qhat.size()) + " vs " +
                             std::to_string(trials.size()) + ")",
                         "两者必须逐日一一对应, 否则 X_t = q̂_t·N_t 会对错交易日",
                         "保证 qhat 与 trials 来自同一组截面的同一天序列",
                         "estimate_score_driven({0.6, 0.55}, {10, 10}, p, &err)");
        return false;
    }
    if (qhat.empty()) {
        SetFourPartError(err, "输入序列为空", "没有任何观测时 QML 目标函数为 0, 参数不可识别",
                         "先过滤出至少 1 个 trials > 0 的交易日再拟合",
                         "estimate_score_driven(qhat, trials, p, &err)  # qhat/trials 非空");
        return false;
    }
    bool any_valid = false;
    for (size_t i = 0; i < qhat.size(); ++i) {
        if (std::isfinite(qhat[i]) && std::isfinite(trials[i]) && trials[i] > 0.0) {
            any_valid = true;
            break;
        }
    }
    if (!any_valid) {
        SetFourPartError(err, "所有观测的 trials 都不是正数或 qhat 非有限",
                         "N_t = 0 的交易日对 QML 没有贡献, 全零相当于空样本",
                         "检查 trials 是否误传成收益率/权重, 或先剔除 N_t <= 0 的日子",
                         "estimate_score_driven({0.5}, {20}, p, &err)");
        return false;
    }

    const double eta1 = initial_eta(qhat, 42);
    // 3 个起点覆盖 "无信息(ω=0)" / "中等持续" / "高持续且锚定初始水平" 三种格局,
    // 避免单起点陷入边界或局部平坦区.
    const std::array<ParamPoint, 3> starts = {
        ParamPoint(0.0, 0.98, 0.10),
        ParamPoint(eta1 * 0.1, 0.90, 0.50),
        ParamPoint(eta1 * 0.02, 0.99, 0.02),
    };

    ParamPoint best = ParamPoint::Zero();
    double best_nll = std::numeric_limits<double>::infinity();
    for (const ParamPoint& start : starts) {
        const ParamPoint p = RunNelderMead(qhat, trials, eta1, start, 800);
        const double v = SystemicNll(p, qhat, trials, eta1);
        if (std::isfinite(v) && v < best_nll) {
            best_nll = v;
            best = p;
        }
    }
    if (!std::isfinite(best_nll) || best_nll >= kBigPenalty * 0.5) {
        SetFourPartError(err, "QML 优化没有找到有限似然",
                         "参数递推过程中 η 溢出或似然全为 NaN, 通常是数据里混入了极端 q̂/N",
                         "清洗 qhat 到 (0,1)、剔除 N_t <= 0, 再重试",
                         "estimate_score_driven(qhat, trials, p, &err)  # qhat ∈ (0,1), trials > 0");
        return false;
    }

    out._omega = best[0];
    out._beta = best[1];
    out._alpha = best[2];
    return true;
}

std::vector<SystemicFactorPoint> filter_systemic_series(const std::vector<SystemicDailyStat>& stats,
                                                        const ScoreDrivenParams& params,
                                                        double eta1) {
    std::vector<SystemicFactorPoint> points;
    points.reserve(stats.size());
    ScoreDrivenFilter filter(params, eta1);
    for (const SystemicDailyStat& stat : stats) {
        const double q = filter.Q();
        SystemicFactorPoint p;
        p._date = stat._date;
        p._q = q;
        p._tau = 2.0 * q - 1.0;
        p._rho = std::sin(std::numbers::pi / 2.0 * p._tau);
        p._eta = filter.Eta();
        p._breadth = std::fabs(stat._breadth);
        p._up = stat._up;
        p._down = stat._down;
        p._n_stocks = stat._total;
        points.push_back(p);
        // 当日观测只为推进到 η_{t+1}, 输出点用的是推进前的 η_t.
        filter.Advance(stat._q_sys);
    }
    return points;
}

bool load_systemic_panel(const String& data_dir, const std::vector<String>& symbols,
                         const String& start_date, const String& end_date, int max_stale,
                         int min_stocks, SystemicPanel& out, String* err) {
    out = SystemicPanel{};
    out._min_stocks = min_stocks;

    auto fail = [&](const std::string& what, const std::string& why, const std::string& how,
                    const std::string& example) {
        SetFourPartError(err, what, why, how, example);
        return false;
    };

    time_t start_ts = 0;
    time_t end_ts = 0;
    bool has_start = false;
    bool has_end = false;
    if (!start_date.empty()) {
        if (!ParseDateToken(ToStd(start_date), start_ts)) {
            return fail("start_date 无法解析: " + ToStd(start_date),
                        "日期轴按 YYYY-MM-DD 的字典序/时间戳比较, 否则过滤条件静默失效",
                        "把 start_date 改成 YYYY-MM-DD, 或传空串表示不限",
                        "load_systemic_panel(dir, syms, \"2010-01-01\", \"2020-12-31\", 5, 30, panel, &err)");
        }
        has_start = true;
    }
    if (!end_date.empty()) {
        if (!ParseDateToken(ToStd(end_date), end_ts)) {
            return fail("end_date 无法解析: " + ToStd(end_date),
                        "日期轴按 YYYY-MM-DD 的字典序/时间戳比较, 否则过滤条件静默失效",
                        "把 end_date 改成 YYYY-MM-DD, 或传空串表示不限",
                        "load_systemic_panel(dir, syms, \"2010-01-01\", \"2020-12-31\", 5, 30, panel, &err)");
        }
        has_end = true;
    }
    if (max_stale < 0) max_stale = 0;

    std::vector<ParsedSymbol> parsed;
    parsed.reserve(symbols.size());
    std::set<time_t> date_axis;
    const std::string dir = ToStd(data_dir);

    for (const String& symbol : symbols) {
        if (symbol.empty()) continue;
        const std::string sym = ToStd(symbol);
        const std::string path = dir + "/" + sym + ".csv";
        std::ifstream in(path);
        if (!in.is_open()) {
            out._missing.push_back(symbol);
            continue;
        }
        std::string header_line;
        if (!std::getline(in, header_line)) {
            out._missing.push_back(symbol);
            continue;
        }
        const std::vector<std::string> header = SplitCsv(header_line);
        if (header.size() < 3 || header[0] != "datetime" || header[2] != "close") {
            return fail("文件 " + path + " 表头不符合约定",
                        "收盘价固定取第 3 列 (col[2]), 表头错位会把 open/volume 当成 close",
                        "把表头改成 datetime,open,close,high,low,volume,turnover",
                        "python tools/download_quote_bs.py --symbol " + sym);
        }

        ParsedSymbol ps;
        ps._name = sym;
        std::string line;
        while (std::getline(in, line)) {
            if (line.empty()) continue;
            const std::vector<std::string> cols = SplitCsv(line);
            if (cols.size() < 3) continue;
            time_t dt = 0;
            if (!ParseDateToken(cols[0], dt)) continue;
            char* endp = nullptr;
            const double close = std::strtod(cols[2].c_str(), &endp);
            if (endp == cols[2].c_str() || !std::isfinite(close)) continue;
            ps._closes[dt] = close;
            date_axis.insert(dt);
        }
        if (ps._closes.empty()) {
            out._missing.push_back(symbol);
            continue;
        }
        out._symbols.push_back(symbol);
        parsed.push_back(std::move(ps));
    }

    if (parsed.empty()) {
        return fail("所有标的的 " + dir + "/{symbol}.csv 都没有载入成功",
                    "找不到文件或文件里没有可用的 datetime/close 行, 日期轴无从构建",
                    "检查 data_dir 与 symbol 后缀(交易所后缀形如 .SH/.SZ), 先用单个标的手动验证",
                    "load_systemic_panel(\"data/quotes\", {\"600000.SH\"}, \"\", \"\", 5, 30, panel, &err)");
    }

    std::vector<CarryState> states(parsed.size());
    for (size_t i = 0; i < parsed.size(); ++i) states[i]._closes = &parsed[i]._closes;

    std::vector<double> returns(parsed.size(), kNaN);
    long day_index = -1;
    for (time_t dt : date_axis) {
        ++day_index;
        int valid = 0;
        for (size_t i = 0; i < parsed.size(); ++i) {
            CarryState& st = states[i];
            double r = kNaN;
            const auto it = st._closes->find(dt);
            if (it != st._closes->end()) {
                const double close = it->second;
                const bool gap_too_long =
                    st._last_seen >= 0 && (day_index - st._last_seen) > static_cast<long>(max_stale);
                if (std::isfinite(st._prev_close) && !gap_too_long) {
                    // close <= 0 是脏数据/未成交, 按零收益处理而不是制造 ±inf.
                    r = (st._prev_close > 0.0 && close > 0.0)
                            ? (close - st._prev_close) / st._prev_close
                            : 0.0;
                }
                st._prev_close = close;
                st._last_seen = day_index;
            } else if (st._last_seen >= 0 &&
                       (day_index - st._last_seen) <= static_cast<long>(max_stale)) {
                // 短期停牌: 前值填充等价于当日收益 0.
                r = 0.0;
            }
            if (std::isfinite(r)) ++valid;
            returns[i] = r;
        }

        const bool in_range = (!has_start || dt >= start_ts) && (!has_end || dt <= end_ts);
        if (!in_range || valid == 0) continue;
        if (min_stocks > 0 && valid < min_stocks) continue;
        out._stats.push_back(compute_systemic_daily_stat(dt, returns));
    }

    if (out._stats.empty()) {
        return fail("没有产生任何有效交易日统计",
                    "所有交易日都被 min_stocks=" + std::to_string(min_stocks) +
                        "、start_date/end_date 或退市判定过滤掉了",
                    "降低 min_stocks、放宽日期区间, 或确认 data_dir 下标的文件覆盖目标时段",
                    "load_systemic_panel(\"data/quotes\", syms, \"\", \"\", 10, 10, panel, &err)");
    }
    return true;
}
