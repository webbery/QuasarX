#include "Handler/SentimentHandler.h"

#include "Algorithms/pls.h"
#include "Algorithms/regression.h"
#include "Util/FinanceDB.h"
#include "Util/QuoteDB.h"
#include "Util/data.h"
#include "Util/mathematics.h"
#include "server.h"

#include <Eigen/Dense>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <map>
#include <numeric>
#include <set>
#include <vector>

namespace {

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

// ── 情绪指数建模口径（与 Python 侧 lab/simulation/research/build_sentiment_index.py 一致）──
/// 样本起点：两融业务开闸首个可用日
const char* kSampleStart = "2010-03-31";
/// 成分分数平滑窗口（含当日）
constexpr int kRollScore = 5;
/// PLS 成分数
constexpr int kComponentCount = 2;
/// 建模所需的最少样本行数
constexpr int kMinSample = 120;

/// 6 个情绪特征
enum Feature {
    kFeatTurnover = 0,      ///< 换手率截面中位数(%)
    kFeatAmount,            ///< log(成分股平均成交额)
    kFeatMarginLevel,       ///< log(全市场两融余额)
    kFeatMarginFlow,        ///< 融资净买入(上交所口径)
    kFeatLeverageCrowd,     ///< 融资余额 / 成分股成交额合计 × 100
    kFeatTurnoverChg,       ///< 换手率中位数的 5 日变化率
    kFeatureCount
};

/// 8 个控制变量
enum Control {
    kCtlMktRet = 0,         ///< 上证综指日收益(%)
    kCtlMktVol20,           ///< 过去 20 日已实现波动(%)
    kCtlEqualRet,           ///< 成分股等权日收益(%)
    kCtlDgs10,              ///< 美国 10 年期国债收益率(%)
    kCtlT10y2y,             ///< 美国 10Y-2Y 期限利差(%)
    kCtlUsdcnyChg,          ///< 美元兑人民币汇率的日变化率
    kCtlM2Yoy,              ///< 中国 M2 同比(%)
    kCtlUniverse,           ///< log(当日有效成分股数)
    kControlCount
};

/// 变动类特征：市场收益与等权收益改用滞后 1 日的口径
const bool kChangeFeature[kFeatureCount] = {false, false, false, true, false, true};

/// 需要滞后 1 个交易日的控制变量
const bool kLaggedControl[kControlCount] = {true, false, true, false, false, false, false, false};

struct MarginVals {
    double _total = 0.0;
    double _rz = 0.0;
    double _rq = 0.0;
    double _rzBuy = 0.0;
    double _netBuy = 0.0;
};

/// asof backward：取 available_date <= date 的最后一条
double AsofValue(const Vector<MacroPoint>& pts, const String& date) {
    if (pts.empty()) return kNaN;
    auto it = std::upper_bound(
        pts.begin(), pts.end(), date,
        [](const String& d, const MacroPoint& p) { return d < p._avail; });
    if (it == pts.begin()) return kNaN;
    return std::prev(it)->_value;
}

/// 变化率：x[i] / x[i-period] - 1
double PctChange(const std::vector<double>& v, size_t i, size_t period) {
    if (i < period) return kNaN;
    const double prev = v[i - period];
    const double cur = v[i];
    if (!std::isfinite(prev) || !std::isfinite(cur) || prev == 0.0) return kNaN;
    return cur / prev - 1.0;
}

/// z-score 参数（ddof=1）
struct ZParams {
    double _mean = 0.0;
    double _std = 1.0;
};

/// 子集上的 z-score 参数，只用有限值统计
ZParams FitZ(const std::vector<double>& v, const std::vector<int>& idx) {
    ZParams p;
    double sum = 0.0;
    int cnt = 0;
    for (int i : idx) {
        if (i < 0 || i >= static_cast<int>(v.size()) || !std::isfinite(v[i])) continue;
        sum += v[i];
        ++cnt;
    }
    if (cnt < 2) return p;
    p._mean = sum / cnt;
    double ss = 0.0;
    for (int i : idx) {
        if (i < 0 || i >= static_cast<int>(v.size()) || !std::isfinite(v[i])) continue;
        const double d = v[i] - p._mean;
        ss += d * d;
    }
    p._std = std::sqrt(ss / (cnt - 1));
    if (!(p._std > 1e-12)) p._std = 1.0;
    return p;
}

/// 用 z-score 参数标准化子集内的元素
void ApplyZ(std::vector<double>& v, const std::vector<int>& idx, const ZParams& p) {
    for (int i : idx) {
        if (i < 0 || i >= static_cast<int>(v.size()) || !std::isfinite(v[i])) continue;
        v[i] = (v[i] - p._mean) / p._std;
    }
}

/// 面板列数（含日期列）
constexpr int kPanelColumnCount = 22;

const char* kPanelColumns[kPanelColumnCount] = {
    "date", "n_effective", "turnover_median_pct", "turnover_mean_pct",
    "amount_sum_yi", "amount_median_yi", "amount_avg_yi",
    "margin_total_yi", "margin_rz_yi", "margin_rq_yi", "margin_rzbuy_yi",
    "margin_net_buy_yi", "index_close", "index_ret", "index_vol20",
    "equal_ret", "dgs10", "t10y2y", "usdcny", "m2_yoy",
    "sentiment_score", "sentiment_index"};

}  // namespace

// ════════════════════════════════════════════════════════════════════════════
//  面板构建
// ════════════════════════════════════════════════════════════════════════════

bool SentimentHandler::BuildPanel(Vector<PanelRow>& out, String* err) {
    out.clear();
    auto fail = [&](const String& m) {
        if (err) *err = m;
        return false;
    };

    const String db_path = _server->GetConfig().GetDatabasePath();

    auto& quoteDB = QuoteDB::instance();
    if (!quoteDB.isInitialized() && !quoteDB.init(db_path + "/quote", "quote.db")) {
        return fail("cannot open quote.db");
    }
    auto& financeDB = FinanceDB::instance();
    if (!financeDB.isInitialized() && !financeDB.init(db_path + "/finance", "finance.db")) {
        return fail("cannot open finance.db");
    }

    // ── 1. 成分股（剔除 B 股）
    const Vector<symbol_t> symbols = _server->CollectIndexConstituentSymbols();
    if (symbols.empty()) return fail("no constituents");

    // ── 2. 个股日线（quote.db stock_1d）
    struct Bar {
        String _date;
        double _close = kNaN;
        double _volume = kNaN;
        double _amount = kNaN;
        double _turnover_rate = kNaN;
    };
    std::map<String, Vector<Bar>> barsBySymbol;
    std::set<String> dateSet;
    {
        const std::vector<QuoteBar> bars = quoteDB.querySymbols("stock_1d", symbols);
        if (bars.empty()) return fail("stock_1d returned no rows");
        for (const QuoteBar& b : bars) {
            if (b.datetime.size() < 10) continue;
            Bar rec;
            rec._date = b.datetime.substr(0, 10);
            rec._close = b.close;
            rec._volume = static_cast<double>(b.volume);
            rec._amount = b.amount;
            rec._turnover_rate = b.turnover_rate;
            barsBySymbol[b.symbol].push_back(std::move(rec));
            dateSet.insert(rec._date);
        }
    }
    if (dateSet.empty()) return fail("no stock bars");

    const Vector<String> calendar(dateSet.begin(), dateSet.end());

    // ── 3. 截面聚合
    std::map<String, Vector<double>> turnByDate;
    std::map<String, Vector<double>> amtByDate;
    for (const auto& kv : barsBySymbol) {
        for (const Bar& b : kv.second) {
            if (!(b._volume > 0.0) || !(b._amount > 0.0)) continue;
            turnByDate[b._date].push_back(b._turnover_rate);
            amtByDate[b._date].push_back(b._amount);
        }
    }

    struct Agg {
        int _n = 0;
        double _tMed = kNaN;
        double _tMean = kNaN;
        double _aSum = kNaN;
        double _aMed = kNaN;
        double _aAvg = kNaN;
    };
    auto toVec = [](const Vector<double>& v) {
        return Eigen::Map<const Eigen::VectorXd>(v.data(),
                                                 static_cast<Eigen::Index>(v.size()));
    };
    std::map<String, Agg> agg;
    for (const String& d : calendar) {
        auto itT = turnByDate.find(d);
        auto itA = amtByDate.find(d);
        if (itT == turnByDate.end() || itA == amtByDate.end()) continue;
        const int n = static_cast<int>(itA->second.size());
        if (n <= 0) continue;
        Agg a;
        a._n = n;
        a._tMed = mathematics::median(toVec(itT->second));
        a._tMean = mathematics::mean(toVec(itT->second));
        double sumA = 0.0;
        for (double v : itA->second) sumA += v;
        a._aSum = sumA / 1e8;
        a._aMed = mathematics::median(toVec(itA->second)) / 1e8;
        a._aAvg = a._aSum / n;
        agg[d] = a;
    }

    // ── 4. equal_ret
    std::map<String, int> dateIdx;
    for (int i = 0; i < static_cast<int>(calendar.size()); ++i) dateIdx[calendar[i]] = i;
    Vector<double> eqSum(calendar.size(), 0.0);
    Vector<double> eqCnt(calendar.size(), 0.0);
    for (const auto& kv : barsBySymbol) {
        const Vector<Bar>& bars = kv.second;
        for (size_t k = 1; k < bars.size(); ++k) {
            const Bar& prev = bars[k - 1];
            const Bar& cur = bars[k];
            auto it = dateIdx.find(cur._date);
            if (it == dateIdx.end()) continue;
            const int idx = it->second;
            if (idx <= 0) continue;
            if (prev._date != calendar[idx - 1]) continue;
            if (!(cur._volume > 0.0) || !(prev._volume > 0.0)) continue;
            if (!(prev._close > 0.0) || !(cur._close > 0.0)) continue;
            const double ret = cur._close / prev._close - 1.0;
            if (!std::isfinite(ret)) continue;
            eqSum[idx] += ret;
            eqCnt[idx] += 1.0;
        }
    }
    Vector<double> equalRet(calendar.size(), kNaN);
    for (size_t i = 0; i < calendar.size(); ++i) {
        if (eqCnt[i] > 0.0) equalRet[i] = eqSum[i] / eqCnt[i] * 100.0;
    }

    // ── 5. 指数（quote.db index_1d）
    std::map<String, double> indexCloseByDate;
    {
        const std::vector<QuoteBar> idxBars =
            quoteDB.query("index_1d", "sh.000001", "", "", 100000);
        for (const QuoteBar& b : idxBars) {
            if (b.datetime.size() < 10) continue;
            indexCloseByDate[b.datetime.substr(0, 10)] = b.close;
        }
    }
    if (indexCloseByDate.empty()) return fail("index_1d is empty");

    Vector<String> idxDates;
    Vector<double> idxClose;
    for (const auto& kv : indexCloseByDate) {
        idxDates.push_back(kv.first);
        idxClose.push_back(kv.second);
    }
    std::map<String, double> indexRetByDate;
    for (size_t i = 1; i < idxDates.size(); ++i) {
        if (idxClose[i - 1] > 0.0) {
            indexRetByDate[idxDates[i]] = (idxClose[i] / idxClose[i - 1] - 1.0) * 100.0;
        }
    }
    std::map<String, double> indexVolByDate;
    for (size_t i = 19; i < idxDates.size(); ++i) {
        double vals[20];
        bool ok = true;
        for (size_t j = 0; j < 20; ++j) {
            auto it = indexRetByDate.find(idxDates[i - 19 + j]);
            if (it == indexRetByDate.end()) {
                ok = false;
                break;
            }
            vals[j] = it->second;
        }
        if (!ok) continue;
        const Eigen::Map<const Eigen::VectorXd> v(vals, 20);
        indexVolByDate[idxDates[i]] = mathematics::sampleStd(v);
    }

    // ── 6. 两融（finance.db margin_daily，按年取、按日汇总）
    std::map<String, MarginVals> marginByDate;
    for (int year = 2010; year <= 2030; ++year) {
        char s_buf[16], e_buf[16];
        std::snprintf(s_buf, sizeof(s_buf), "%04d-01-01", year);
        std::snprintf(e_buf, sizeof(e_buf), "%04d-12-31", year);
        Vector<FinanceDB::MarginDailyRow> mrows;
        if (!financeDB.queryMarginDailyRange(s_buf, e_buf, mrows)) break;
        for (const auto& r : mrows) {
            const int exch = (r._symbol._exchange & 0xFF);
            MarginVals& v = marginByDate[r._statDate];
            v._total += r._totalBalance > 0.0 ? r._totalBalance : r._rzBalance;
            v._rz += r._rzBalance;
            v._rq += r._rqBalance;
            v._rzBuy += r._rzBuy;
            if (exch == 2) v._netBuy += (r._rzBuy - r._rzRepay);
        }
    }
    if (marginByDate.empty()) return fail("margin_daily is empty");
    for (auto& kv : marginByDate) {
        kv.second._total /= 1e8;
        kv.second._rz /= 1e8;
        kv.second._rq /= 1e8;
        kv.second._rzBuy /= 1e8;
        kv.second._netBuy /= 1e8;
    }

    // ── 7. 宏观（finance.db macro_data）
    Vector<MacroPoint> dgs10Pts, t10y2yPts, usdcnyPts, m2YoyPts;
    String macroErr;
    if (!LoadMacroSeries(db_path, "usa", "treasury_yield", "DGS10", dgs10Pts, &macroErr))
        return fail(macroErr);
    if (!LoadMacroSeries(db_path, "usa", "treasury_spread", "T10Y2Y", t10y2yPts, &macroErr))
        return fail(macroErr);
    if (!LoadMacroSeries(db_path, "usa", "fx_rate", "DEXCHUS", usdcnyPts, &macroErr))
        return fail(macroErr);
    if (!LoadM2Yoy(db_path, m2YoyPts, &macroErr)) return fail(macroErr);

    // ── 8. 装配
    Vector<PanelRow> rows;
    MarginVals lastMargin;
    bool hasMargin = false;

    for (size_t i = 0; i < calendar.size(); ++i) {
        const String& d = calendar[i];
        auto itAgg = agg.find(d);
        if (itAgg == agg.end()) continue;
        auto itIdx = indexCloseByDate.find(d);
        if (itIdx == indexCloseByDate.end()) continue;  // inner join 指数日历

        PanelRow r;
        r._date = d;
        const Agg& a = itAgg->second;
        r._nEffective = a._n;
        r._turnoverMedianPct = a._tMed;
        r._turnoverMeanPct = a._tMean;
        r._amountSumYi = a._aSum;
        r._amountMedianYi = a._aMed;
        r._amountAvgYi = a._aAvg;
        r._equalRet = equalRet[i];

        r._indexClose = itIdx->second;
        auto itRet = indexRetByDate.find(d);
        r._indexRet = (itRet != indexRetByDate.end()) ? itRet->second : kNaN;
        auto itVol = indexVolByDate.find(d);
        r._indexVol20 = (itVol != indexVolByDate.end()) ? itVol->second : kNaN;

        auto itM = marginByDate.find(d);
        if (itM != marginByDate.end()) {
            lastMargin = itM->second;
            hasMargin = true;
        }
        if (hasMargin) {
            r._marginTotalYi = lastMargin._total;
            r._marginRzYi = lastMargin._rz;
            r._marginRqYi = lastMargin._rq;
            r._marginRzBuyYi = lastMargin._rzBuy;
            r._marginNetBuyYi = lastMargin._netBuy;
        }

        r._dgs10 = AsofValue(dgs10Pts, d);
        r._t10y2y = AsofValue(t10y2yPts, d);
        r._usdcny = AsofValue(usdcnyPts, d);
        r._m2Yoy = AsofValue(m2YoyPts, d);

        rows.push_back(std::move(r));
    }

    if (rows.empty()) return fail("empty panel");
    out = std::move(rows);
    return true;
}

// ════════════════════════════════════════════════════════════════════════════
//  情绪指数建模
// ════════════════════════════════════════════════════════════════════════════

bool SentimentHandler::BuildIndex(Vector<PanelRow>& rows, String* err) {
    auto fail = [&](const String& m) {
        if (err) *err = m;
        return false;
    };

    const int n = static_cast<int>(rows.size());
    if (n < kMinSample) return fail("panel too short for index model");

    // ── 1. 特征与控制变量（全序列构造，变化率与滞后项才有前值）──
    std::vector<double> turnover(n), usdcny(n);
    for (int i = 0; i < n; ++i) {
        turnover[i] = rows[i]._turnoverMedianPct;
        usdcny[i] = rows[i]._usdcny;
    }

    std::vector<std::vector<double>> feat(kFeatureCount, std::vector<double>(n, kNaN));
    std::vector<std::vector<double>> ctl(kControlCount, std::vector<double>(n, kNaN));
    for (int i = 0; i < n; ++i) {
        const PanelRow& r = rows[i];
        feat[kFeatTurnover][i] = r._turnoverMedianPct;
        feat[kFeatAmount][i] = (r._amountAvgYi > 0.0) ? std::log(r._amountAvgYi) : kNaN;
        feat[kFeatMarginLevel][i] = (r._marginTotalYi > 0.0) ? std::log(r._marginTotalYi) : kNaN;
        feat[kFeatMarginFlow][i] = r._marginNetBuyYi;
        feat[kFeatLeverageCrowd][i] =
            (r._amountSumYi > 0.0) ? r._marginRzYi / r._amountSumYi * 100.0 : kNaN;
        feat[kFeatTurnoverChg][i] = PctChange(turnover, static_cast<size_t>(i), 5);

        ctl[kCtlMktRet][i] = r._indexRet;
        ctl[kCtlMktVol20][i] = r._indexVol20;
        ctl[kCtlEqualRet][i] = r._equalRet;
        ctl[kCtlDgs10][i] = r._dgs10;
        ctl[kCtlT10y2y][i] = r._t10y2y;
        ctl[kCtlUsdcnyChg][i] = PctChange(usdcny, static_cast<size_t>(i), 1);
        ctl[kCtlM2Yoy][i] = r._m2Yoy;
        ctl[kCtlUniverse][i] = (r._nEffective > 0.0) ? std::log(r._nEffective) : kNaN;
    }

    // ── 2. 候选样本：样本起点之后 ──
    std::vector<int> cand;
    for (int i = 0; i < n; ++i) {
        if (rows[i]._date >= kSampleStart) cand.push_back(i);
    }
    const int nc = static_cast<int>(cand.size());
    if (nc < kMinSample) return fail("candidate sample too short");

    // ── 3. 控制变量标准化（候选样本内 z-score，ddof=1）──
    std::vector<std::vector<double>> zNow(kControlCount, std::vector<double>(n, kNaN));
    std::vector<std::vector<double>> zLag(kControlCount, std::vector<double>(n, kNaN));
    for (int c = 0; c < kControlCount; ++c) {
        std::vector<double> rawNow = ctl[c];
        std::vector<double> rawLag(n, kNaN);
        for (int i = 1; i < n; ++i) rawLag[i] = ctl[c][i - 1];

        const ZParams pNow = FitZ(rawNow, cand);
        ApplyZ(rawNow, cand, pNow);
        zNow[c] = rawNow;

        if (kLaggedControl[c]) {
            const ZParams pLag = FitZ(rawLag, cand);
            ApplyZ(rawLag, cand, pLag);
            zLag[c] = rawLag;
        } else {
            zLag[c] = rawNow;
        }
    }

    // ── 4. 设计矩阵：截距 + 8 个控制变量 ──
    Eigen::MatrixXd Xnow(nc, kControlCount + 1);
    Eigen::MatrixXd Xlag(nc, kControlCount + 1);
    Xnow.col(0).setOnes();
    Xlag.col(0).setOnes();
    for (int c = 0; c < kControlCount; ++c) {
        for (int k = 0; k < nc; ++k) {
            Xnow(k, c + 1) = zNow[c][cand[k]];
            Xlag(k, c + 1) = zLag[c][cand[k]];
        }
    }

    // ── 5. 共同样本：6 个特征与其各自设计矩阵全部有限 ──
    std::vector<char> valid(nc, 1);
    for (int f = 0; f < kFeatureCount; ++f) {
        const Eigen::MatrixXd& X = kChangeFeature[f] ? Xlag : Xnow;
        for (int k = 0; k < nc; ++k) {
            if (!std::isfinite(feat[f][cand[k]])) {
                valid[k] = 0;
                continue;
            }
            for (int c = 0; c <= kControlCount; ++c) {
                if (!std::isfinite(X(k, c))) {
                    valid[k] = 0;
                    break;
                }
            }
        }
    }
    std::vector<int> keep;
    for (int k = 0; k < nc; ++k) {
        if (valid[k]) keep.push_back(k);
    }
    const int ns = static_cast<int>(keep.size());
    if (ns < kMinSample) return fail("common sample too short");

    // ── 6. 逐特征宏观回归取残差 → 残差 z-score ──
    std::vector<int> all(ns);
    std::iota(all.begin(), all.end(), 0);
    Eigen::MatrixXd Xpls(ns, kFeatureCount);
    Eigen::MatrixXd Zorig(ns, kFeatureCount);
    for (int f = 0; f < kFeatureCount; ++f) {
        const Eigen::MatrixXd& X = kChangeFeature[f] ? Xlag : Xnow;
        Eigen::MatrixXd Xk(ns, X.cols());
        Eigen::VectorXd yk(ns);
        for (int i = 0; i < ns; ++i) {
            Xk.row(i) = X.row(keep[i]);
            yk(i) = feat[f][cand[keep[i]]];
        }
        const regression::SolveResult sol = regression::solveDesign(Xk, yk, 0.0);

        std::vector<double> resid(ns);
        for (int i = 0; i < ns; ++i) resid[i] = sol.resid(i);
        const ZParams pr = FitZ(resid, all);
        ApplyZ(resid, all, pr);
        for (int i = 0; i < ns; ++i) Xpls(i, f) = resid[i];

        std::vector<double> orig(ns);
        for (int i = 0; i < ns; ++i) orig[i] = feat[f][cand[keep[i]]];
        const ZParams po = FitZ(orig, all);
        ApplyZ(orig, all, po);
        for (int i = 0; i < ns; ++i) Zorig(i, f) = orig[i];
    }

    // ── 7. PLS：目标为 6 个原始特征 z-score 的等权均值 ──
    Eigen::VectorXd Y(ns);
    for (int i = 0; i < ns; ++i) {
        double sum = 0.0;
        for (int f = 0; f < kFeatureCount; ++f) sum += Zorig(i, f);
        Y(i) = sum / kFeatureCount;
    }
    const pls::Result plsResult = pls::nipals(Xpls, Y, kComponentCount, 1e-8, 200);
    if (plsResult._components.empty()) return fail("pls decomposition failed");
    const pls::Component& comp1 = plsResult._components[0];
    if (comp1._t.size() != ns) return fail("pls score length mismatch");

    // ── 8. 分数平滑与 expanding 百分位 ──
    std::vector<double> scoreRaw(ns), score(ns, kNaN), pctile(ns, kNaN);
    for (int i = 0; i < ns; ++i) scoreRaw[i] = comp1._t(i);
    for (int i = 0; i < ns; ++i) {
        const int lo = (i + 1 > kRollScore) ? i + 1 - kRollScore : 0;
        double sum = 0.0;
        int cnt = 0;
        for (int k = lo; k <= i; ++k) {
            if (!std::isfinite(scoreRaw[k])) continue;
            sum += scoreRaw[k];
            ++cnt;
        }
        if (cnt > 0) score[i] = sum / cnt;
    }
    std::vector<double> sorted;
    sorted.reserve(ns);
    for (int i = 0; i < ns; ++i) {
        if (!std::isfinite(score[i])) continue;
        sorted.insert(std::lower_bound(sorted.begin(), sorted.end(), score[i]), score[i]);
        const size_t nle = static_cast<size_t>(
            std::upper_bound(sorted.begin(), sorted.end(), score[i]) - sorted.begin());
        pctile[i] = 100.0 * static_cast<double>(nle) / static_cast<double>(i + 1);
    }

    // ── 9. 回填 ──
    for (int i = 0; i < ns; ++i) {
        PanelRow& r = rows[cand[keep[i]]];
        r._score = score[i];
        r._index = pctile[i];
    }

    _indexStats._nCandidate = nc;
    _indexStats._nSample = ns;
    _indexStats._explVarX = plsResult._expl_var_x;
    _indexStats._explVarY = plsResult._expl_var_y;
    _indexStats._corrT1Y = comp1._corr;
    return true;
}

String SentimentHandler::IndexLabel(double index) {
    if (!std::isfinite(index)) return "";
    if (index < 20.0) return "极度恐惧";
    if (index < 40.0) return "恐惧";
    if (index < 60.0) return "中性";
    if (index < 80.0) return "贪婪";
    return "极度贪婪";
}

// ════════════════════════════════════════════════════════════════════════════
//  HTTP
// ════════════════════════════════════════════════════════════════════════════

namespace {

nlohmann::json PanelRowToJson(const SentimentHandler::PanelRow& r) {
    nlohmann::json j;
    j[kPanelColumns[0]] = r._date;
    const double vals[kPanelColumnCount - 1] = {
        r._nEffective, r._turnoverMedianPct, r._turnoverMeanPct,
        r._amountSumYi, r._amountMedianYi, r._amountAvgYi,
        r._marginTotalYi, r._marginRzYi, r._marginRqYi, r._marginRzBuyYi,
        r._marginNetBuyYi, r._indexClose, r._indexRet, r._indexVol20,
        r._equalRet, r._dgs10, r._t10y2y, r._usdcny, r._m2Yoy,
        r._score, r._index};
    for (int c = 1; c < kPanelColumnCount; ++c) {
        if (std::isfinite(vals[c - 1])) j[kPanelColumns[c]] = vals[c - 1];
        else j[kPanelColumns[c]] = nullptr;
    }
    return j;
}

}  // namespace

SentimentHandler::SentimentHandler(Server* server) : HttpHandler(server) {}

void SentimentHandler::get(const httplib::Request& req, httplib::Response& res) {
    const String action = req.get_param_value("action");
    if (!action.empty() && action != "panel" && action != "index") {
        nlohmann::json body;
        body["status"] = "error";
        body["code"] = "INVALID_ACTION";
        body["message"] = "unknown action: " + action;
        res.status = 400;
        res.set_content(body.dump(), "application/json");
        return;
    }

    const String start = req.get_param_value("start");
    const String end = req.get_param_value("end");
    int limit = 0;
    if (req.has_param("limit")) {
        try {
            limit = std::stoi(req.get_param_value("limit"));
        } catch (...) {
            limit = 0;
        }
    }

    std::lock_guard<std::mutex> lock(_mtx);
    if (!_hasPanel) {
        nlohmann::json body;
        body["status"] = "error";
        body["code"] = "PANEL_NOT_BUILT";
        body["message"] = "panel not built; POST /v0/market/sentiment?action=build first";
        res.status = 404;
        res.set_content(body.dump(), "application/json");
        return;
    }

    // ── 指数序列 ──
    if (action == "index") {
        std::vector<const PanelRow*> picked;
        for (const PanelRow& r : _panelCache) {
            if (!start.empty() && r._date < start) continue;
            if (!end.empty() && r._date > end) continue;
            if (!std::isfinite(r._index)) continue;
            picked.push_back(&r);
        }
        // limit 取最近若干条
        if (limit > 0 && static_cast<int>(picked.size()) > limit) {
            picked.erase(picked.begin(), picked.end() - limit);
        }
        nlohmann::json data = nlohmann::json::array();
        for (const PanelRow* r : picked) {
            nlohmann::json j;
            j["date"] = r->_date;
            j["index"] = r->_index;
            j["score"] = r->_score;
            j["label"] = IndexLabel(r->_index);
            data.push_back(std::move(j));
        }
        nlohmann::json body;
        body["status"] = "success";
        body["count"] = data.size();
        body["data"] = std::move(data);
        body["n_sample"] = _indexStats._nSample;
        body["expl_var_x"] = _indexStats._explVarX;
        body["expl_var_y"] = _indexStats._explVarY;
        res.status = 200;
        res.set_content(body.dump(), "application/json");
        return;
    }

    // ── 日频面板 ──
    nlohmann::json data = nlohmann::json::array();
    for (const PanelRow& r : _panelCache) {
        if (!start.empty() && r._date < start) continue;
        if (!end.empty() && r._date > end) continue;
        if (limit > 0 && static_cast<int>(data.size()) >= limit) break;
        data.push_back(PanelRowToJson(r));
    }

    nlohmann::json body;
    body["status"] = "success";
    body["count"] = data.size();
    body["data"] = std::move(data);
    res.status = 200;
    res.set_content(body.dump(), "application/json");
}

void SentimentHandler::post(const httplib::Request& req, httplib::Response& res) {
    const String action = req.get_param_value("action");
    if (action == "build") {
        Vector<PanelRow> rows;
        String err;
        if (!BuildPanel(rows, &err)) {
            std::lock_guard<std::mutex> lock(_mtx);
            _panelError = err;
            nlohmann::json body;
            body["status"] = "error";
            body["message"] = err;
            res.status = 500;
            res.set_content(body.dump(), "application/json");
            return;
        }
        // 指数建模失败不连坐面板：面板照常可用
        String indexErr;
        const bool indexOk = BuildIndex(rows, &indexErr);

        std::lock_guard<std::mutex> lock(_mtx);
        _panelCache = std::move(rows);
        _hasPanel = true;
        _panelError.clear();

        nlohmann::json body;
        body["status"] = "success";
        body["rows"] = _panelCache.size();
        body["first_date"] = _panelCache.front()._date;
        body["last_date"] = _panelCache.back()._date;
        if (indexOk) {
            body["n_sample"] = _indexStats._nSample;
            body["expl_var_x"] = _indexStats._explVarX;
            body["expl_var_y"] = _indexStats._explVarY;
            body["corr_t1_y"] = _indexStats._corrT1Y;
            const PanelRow* first = nullptr;
            const PanelRow* last = nullptr;
            for (const PanelRow& r : _panelCache) {
                if (!std::isfinite(r._index)) continue;
                if (!first) first = &r;
                last = &r;
            }
            if (first) {
                body["first_index_date"] = first->_date;
                body["first_index"] = first->_index;
            }
            if (last) {
                body["last_index_date"] = last->_date;
                body["last_index"] = last->_index;
                body["last_label"] = IndexLabel(last->_index);
            }
        } else {
            body["warning"] = "index model failed: " + indexErr;
        }
        res.status = 200;
        res.set_content(body.dump(), "application/json");
        return;
    }

    nlohmann::json body;
    body["status"] = "error";
    body["code"] = "INVALID_ACTION";
    body["message"] = "unknown action: " + action;
    res.status = 400;
    res.set_content(body.dump(), "application/json");
}
