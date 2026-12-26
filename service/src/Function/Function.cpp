#include "Function/Function.h"
#include "Util/datetime.h"
#include <type_traits>
#include <variant>
#include <Eigen/Dense>

namespace {

// 滑动窗口的公共记账（MA / STD 的 skipNaN 模式共用）：
//   - 窗口按 bar 推进，NaN 也占一格（与 pandas rolling 一致，不像旧路径那样冻结窗口）
//   - 只统计有效值（isfinite），维护 validCount
//   - 每满 window 次 push 返回 true，调用方据此用自己的累加器重算
// onEvict / onAdd 只在有效值上调用，避免 NaN 污染累加器。
template <typename EvictFn, typename AddFn>
bool pushSkipNaNBar(std::vector<double>& buffer, int32_t& count, int32_t& nextIndex,
                    int32_t& stepsSinceRecompute, int32_t& validCount, double value,
                    EvictFn onEvict, AddFn onAdd) {
    const int32_t window = static_cast<int32_t>(buffer.size());
    bool needRecompute = false;

    if (count < window) {
        buffer[count] = value;
        if (std::isfinite(value)) {
            onAdd(value);
            ++validCount;
        }
        ++count;
    } else {
        double old = buffer[nextIndex];
        if (std::isfinite(old)) {
            onEvict(old);
            --validCount;
        }
        buffer[nextIndex] = value;
        if (std::isfinite(value)) {
            onAdd(value);
            ++validCount;
        }
        nextIndex = (nextIndex + 1) % window;
        if (++stepsSinceRecompute >= window) {
            needRecompute = true;
            stepsSinceRecompute = 0;
        }
    }
    return needRecompute;
}

}  // namespace

MA::MA(int32_t count, bool skipNaN, int32_t minPeriods)
    : _count(0), _nextIndex(0), _stepsSinceRecompute(0), _skipState(nullptr) {
    _buffer.resize(std::max<int32_t>(count, 1), 0.0);
    if (skipNaN) {
        _skipState = new SkipNaNState();
        _skipState->_minPeriods = minPeriods > 0 ? minPeriods : count;
    }
}

MA::~MA() {
    if (_skipState) {
        delete _skipState;
    }
}

context_t MA::operator()(const Map<String, context_t>& args) {
    double value;
    std::visit([&value] (auto&& v) {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, double>) {
            value = v;
        }
        else if constexpr (std::is_same_v<T, Vector<double>>) {
            value = v.back();
        } else {
            value = std::nan("nan");
        }
    }, args.begin()->second);

    if (_skipState) {
        return applySkipNaN(value);
    }

    if (_count < (int32_t)_buffer.size()) {
        _buffer[_count] = value;
        _sumAcc.add(value);
        ++_count;
        // 数据不足时返回 NaN（与 Python rolling().mean() 对齐）
        if (_count < (int32_t)_buffer.size()) {
            return std::nan("nan");
        }
        return average();
    }
    _sumAcc.sub(_buffer[_nextIndex]);
    _buffer[_nextIndex] = value;
    _sumAcc.add(value);
    _nextIndex = (_nextIndex + 1) % _buffer.size();
    // 定期从 buffer 重算完整和，重置 Kahan compensation 漂移
    if (++_stepsSinceRecompute >= (int32_t)_buffer.size()) {
        recomputeSum();
        _stepsSinceRecompute = 0;
    }
    return average();
}

// pandas rolling(skipna=True) 语义：
//   - 窗口按 bar 推进（NaN 也占一格，不像旧路径那样冻结窗口）
//   - 均值只统计窗口内的有效值
//   - 有效值个数 < min_periods 时输出 NaN
context_t MA::applySkipNaN(double value) {
    bool needRecompute = pushSkipNaNBar(
        _buffer, _count, _nextIndex, _stepsSinceRecompute, _skipState->_validCount, value,
        [this](double old) { _sumAcc.sub(old); },
        [this](double v)   { _sumAcc.add(v); }
    );
    if (needRecompute) {
        recomputeValid();
    }
    if (_skipState->_validCount < _skipState->_minPeriods || _skipState->_validCount <= 0) {
        return std::nan("nan");
    }
    return _sumAcc.sum() / _skipState->_validCount;
}

void MA::recomputeValid() {
    _sumAcc.reset();
    _skipState->_validCount = 0;
    for (int32_t i = 0; i < _count; ++i) {
        if (std::isfinite(_buffer[i])) {
            _sumAcc.add(_buffer[i]);
            ++_skipState->_validCount;
        }
    }
}

double MA::average() {
    if (_count == 0) return 0.0;
    return _sumAcc.sum() / _count;
}

void MA::recomputeSum() {
    _sumAcc.reset();
    for (int32_t i = 0; i < _count; ++i)
        _sumAcc.add(_buffer[i]);
}

EMA::EMA(short count, double alpha)
:_alpha(alpha) {
    _buffer.resize(count);
}

context_t EMA::operator()(const Map<String, context_t>& args) {
    return 0.;
}

context_t MACD::operator()(const Map<String, context_t>& args) {

    return 0.;
}

STD::STD(int32_t count, bool skipNaN, int32_t minPeriods, int32_t ddof)
: _window(std::max<int32_t>(count, 1)), _count(0), _nextIndex(0), _stepsSinceRecompute(0),
  _skipState(nullptr) {
    _buffer.resize(_window, 0.0);
    if (skipNaN) {
        _skipState = new SkipNaNState();
        _skipState->_minPeriods = minPeriods > 0 ? minPeriods : count;
        _skipState->_ddof = ddof;
    }
}

STD::~STD() {
    if (_skipState) {
        delete _skipState;
    }
}

context_t STD::operator()(const Map<String, context_t>& args) {
    double value;
    std::visit([&value] (auto&& v) {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, double>) {
            value = v;
        }
        else if constexpr (std::is_same_v<T, Vector<double>>) {
            value = v.back();
        } else {
            value = std::nan("nan");
        }
    }, args.begin()->second);

    if (_skipState) {
        return applySkipNaN(value);
    }

    // 跳过 NaN 输入，不污染滑动窗口和累加器
    if (std::isnan(value) || std::isinf(value)) {
        return std::nan("nan");
    }

    if (_count < _window) {
        _buffer[_count] = value;
        _sumAcc.add(value);
        _sumSqAcc.add(value * value);
        ++_count;
    } else {
        double old_value = _buffer[_nextIndex];
        _sumAcc.sub(old_value);
        _sumSqAcc.sub(old_value * old_value);

        _buffer[_nextIndex] = value;
        _sumAcc.add(value);
        _sumSqAcc.add(value * value);

        _nextIndex = (_nextIndex + 1) % _window;
        // 定期从 buffer 重算，重置 Kahan compensation 漂移
        if (++_stepsSinceRecompute >= _window) {
            _sumAcc.reset();
            _sumSqAcc.reset();
            for (int32_t i = 0; i < _window; ++i) {
                _sumAcc.add(_buffer[i]);
                _sumSqAcc.add(_buffer[i] * _buffer[i]);
            }
            _stepsSinceRecompute = 0;
        }
    }

    if (_count < _window) {
        return std::nan("nan");
    }

    double mean = _sumAcc.sum() / _count;
    double variance = (_sumSqAcc.sum() / _count) - (mean * mean);

    if (variance <= 0.0) {
        return 0.0;
    }

    return std::sqrt(variance);
}

// pandas rolling(skipna=True) 语义：
//   - 窗口按 bar 推进（NaN 也占一格）
//   - 均值/标准差只统计窗口内的有效值
//   - 有效值个数 < min_periods 时输出 NaN
//   - ddof=1 时用样本标准差（pandas rolling().std() 的默认口径）
context_t STD::applySkipNaN(double value) {
    bool needRecompute = pushSkipNaNBar(
        _buffer, _count, _nextIndex, _stepsSinceRecompute, _skipState->_validCount, value,
        [this](double old) { _sumAcc.sub(old); _sumSqAcc.sub(old * old); },
        [this](double v)   { _sumAcc.add(v);   _sumSqAcc.add(v * v); }
    );
    if (needRecompute) {
        _sumAcc.reset();
        _sumSqAcc.reset();
        _skipState->_validCount = 0;
        for (int32_t i = 0; i < _window; ++i) {
            if (std::isfinite(_buffer[i])) {
                _sumAcc.add(_buffer[i]);
                _sumSqAcc.add(_buffer[i] * _buffer[i]);
                ++_skipState->_validCount;
            }
        }
    }

    if (_skipState->_validCount < _skipState->_minPeriods || _skipState->_validCount - _skipState->_ddof <= 0) {
        return std::nan("nan");
    }
    double mean = _sumAcc.sum() / _skipState->_validCount;
    double variance = (_sumSqAcc.sum() - _skipState->_validCount * mean * mean) / (_skipState->_validCount - _skipState->_ddof);
    if (variance <= 0.0) {
        return 0.0;
    }
    return std::sqrt(variance);
}

Return::Return(int32_t count): _cnts(count){

}

/**
 * @brief 计算单个标的的收益率
 *
 * 使用对数收益率公式: log(P(t) / P(t-n))
 * 其中 n = _cnts (由 range 参数映射而来)
 *
 * @param args 输入参数，包含单个标的的价格时间序列
 *             key: 槽位名（如 "price"）
 *             value: Vector<double> 价格序列
 * @return double 对数收益率
 */
context_t Return::operator()(const Map<String, context_t>& args) {
    auto& vec = std::get<Vector<double>>(args.begin()->second);
    int32_t n = vec.size();
    if (n <= _cnts) {
        return std::nan("nan");
    }

    double currentPrice = vec[n - 1];
    double pastPrice = vec[n - 1 - _cnts];

    if (pastPrice <= 0) {
        return std::nan("nan");
    }

    return std::log(currentPrice / pastPrice);
}

R2::R2(int32_t window)
:_window(window){

}

context_t R2::operator()(const Map<String, context_t>& args) {
    auto& vec = std::get<Vector<double>>(args.begin()->second);
    const int32_t n = static_cast<int32_t>(vec.size());

    // 检查数据量是否足够
    if (n < _window || _window < 2) {
        return std::nan("nan");
    }
    // 取最后 _window 个数据点作为因变量 y
    auto start = vec.end() - _window;
    Eigen::Map<const Eigen::VectorXd> y(&(*start), _window);

    // 构造自变量 x：0, 1, ..., _window-1
    Eigen::VectorXd x = Eigen::VectorXd::LinSpaced(_window, 0, _window - 1);

    // 构建设计矩阵 X = [1, x]
    Eigen::MatrixXd X(_window, 2);
    X.col(0).setOnes();
    X.col(1) = x;

    // 使用 QR 分解求解线性回归系数
    Eigen::VectorXd coeff = X.colPivHouseholderQr().solve(y);

    // 计算预测值、残差平方和 SSE 及总平方和 SST
    Eigen::VectorXd y_pred = X * coeff;
    double SSE = (y - y_pred).squaredNorm();
    double SST = (y.array() - y.mean()).square().sum();

    // 若总平方和接近于零（所有 y 相等），返回 NaN
    if (std::abs(SST) < 1e-12) {
        return std::nan("nan");
    }

    double R2 = 1.0 - SSE / SST;
    // 因浮点误差可能略超出 [0,1]，进行截断
    if (R2 < 0.0) R2 = 0.0;
    if (R2 > 1.0) R2 = 1.0;

    return R2;
}

ZScore::ZScore(int32_t window)
: _window(window), _count(0), _nextIndex(0), _stepsSinceRecompute(0) {
    _buffer.resize(window, 0.0);
}

/**
 * @brief Z-Score 标准化计算
 *
 * Z-Score = (x - μ) / σ
 * 其中:
 *   μ = 均值 (窗口内平均值)
 *   σ = 标准差 (窗口内标准差)
 *
 * 使用滑动窗口高效计算，避免重复遍历数据。
 *
 * @param args 输入参数，包含价格时间序列
 *             key 格式: "symbol.property" (如 "spread.value")
 *             value: Vector<double> 或 double
 * @return double Z-Score 值，数据不足时返回 NaN
 */
context_t ZScore::operator()(const Map<String, context_t>& args) {
    double value;
    std::visit([&value] (auto&& v) {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, double>) {
            value = v;
        }
        else if constexpr (std::is_same_v<T, Vector<double>>) {
            value = v.back();
        } else {
            value = std::nan("nan");
        }
    }, args.begin()->second);

    // 跳过 NaN 输入，不污染滑动窗口和累加器
    if (std::isnan(value) || std::isinf(value)) {
        return std::nan("nan");
    }

    // 滑动窗口更新
    if (_count < _window) {
        // 窗口未填满，直接追加
        _buffer[_count] = value;
        _sumAcc.add(value);
        _sumSqAcc.add(value * value);
        ++_count;
    } else {
        // 窗口已满，替换最旧的数据
        double old_value = _buffer[_nextIndex];
        _sumAcc.sub(old_value);
        _sumSqAcc.sub(old_value * old_value);

        _buffer[_nextIndex] = value;
        _sumAcc.add(value);
        _sumSqAcc.add(value * value);

        _nextIndex = (_nextIndex + 1) % _window;
        // 定期从 buffer 重算，重置 Kahan compensation 漂移
        if (++_stepsSinceRecompute >= _window) {
            _sumAcc.reset();
            _sumSqAcc.reset();
            for (int32_t i = 0; i < _window; ++i) {
                _sumAcc.add(_buffer[i]);
                _sumSqAcc.add(_buffer[i] * _buffer[i]);
            }
            _stepsSinceRecompute = 0;
        }
    }

    // 数据不足窗口大小时返回 NaN
    if (_count < _window) {
        return std::nan("nan");
    }

    // 计算均值和标准差
    double mean = _sumAcc.sum() / _count;
    double variance = (_sumSqAcc.sum() / _count) - (mean * mean);

    // 方差为负（浮点误差）或接近零时处理
    if (variance <= 0.0) {
        if (variance < -1e-12) {
            // 异常的负方差，返回 NaN
            return std::nan("nan");
        }
        // 方差接近零，所有值相同，Z-Score 为 0
        return 0.0;
    }

    double std_dev = std::sqrt(variance);

    // 避免除以零
    if (std_dev < 1e-12) {
        return 0.0;
    }

    return (value - mean) / std_dev;
}

// ── VPCorr 实现 ───────────────────────────────────────────────
//
// 注意: VPCorr 的第一个 bar 仅记录 prev（前一个 close/volume），不产生收益率，
// 从第二个 bar 开始计算 ret = log(close[t]/close[t-1]) 和 vol_chg。
// 这意味着对于 N 个 bar 的输入，VPCorr 产生 N-1 个收益率，
// 第一个 bar 的输出为 NaN。滚动窗口在累积 window 个收益率后开始输出有效相关系数。
// Python 对齐: ret = pd.Series(np.log(closes[1:] / closes[:-1])) 天然匹配此行为。
//

VPCorr::VPCorr(int32_t window)
    : _window(window), _count(0), _nextIndex(0),
      _prevClose(0), _prevVolume(0), _hasPrev(false)
{
    _retBuf.resize(window, 0.0);
    _volBuf.resize(window, 0.0);
}

// ── Median 实现 ───────────────────────────────────────────────
//
// 滚动窗口中位数（pandas rolling(skipna=True) 语义，固定跳过 NaN）：
//   - 窗口按 bar 推进，长度 = 最近 N 根 bar；NaN 的 bar 也占一格
//   - NaN / ±inf 不参与统计，只对有效值做 nth_element
//   - 有效值个数为奇数: 中位数 = sorted[k/2]
//   - 有效值个数为偶数: 中位数 = (sorted[k/2 - 1] + sorted[k/2]) / 2
//   - 一个有效值都没有: NaN
Median::Median(int32_t window)
    : _window(window), _count(0), _nextIndex(0), _skipState(nullptr)
{
    _buffer.resize(window, 0.0);
    _skipState = new SkipNaNState();
    _skipState->_minPeriods = 1;   // 至少 1 个有效值就出值
    _skipState->_validCount = 0;
}

Median::~Median() {
    if (_skipState) {
        delete _skipState;
    }
}

context_t Median::operator()(const Map<String, context_t>& args) {
    double value;
    std::visit([&value] (auto&& v) {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, double>) {
            value = v;
        }
        else if constexpr (std::is_same_v<T, Vector<double>>) {
            value = v.empty() ? 0.0 : v.back();
        } else {
            value = std::nan("nan");
        }
    }, args.begin()->second);

    // 环形缓冲推进（NaN 也占一格，窗口长度不变）；复用 MA/STD 的 skipNaN push。
    // Median 每次全量重算，没有累加器要重建，onEvict/onAdd 不做事，
    // pushSkipNaNBar 返回的 needRecompute 标志忽略。
    int32_t stepsSinceRecompute = 0;
    pushSkipNaNBar(
        _buffer, _count, _nextIndex, stepsSinceRecompute, _skipState->_validCount, value,
        [](double) {}, [](double) {}
    );

    // 数据不足窗口时返回 NaN（与其他函数行为一致）
    if (_count < _window) {
        return std::nan("nan");
    }

    // 只收集有效值：NaN / ±inf 既不进入排序也不参与取值
    std::vector<double> tmp;
    tmp.reserve(static_cast<size_t>(_skipState->_validCount));
    for (int32_t i = 0; i < _count; ++i) {
        const double v = _buffer[i];
        if (std::isfinite(v)) {
            tmp.push_back(v);
        }
    }

    // 窗口内一个有效值都没有时返回 NaN
    if (_skipState->_validCount < _skipState->_minPeriods) {
        return std::nan("nan");
    }

    // nth_element 找中位数位置: 有效值个数为偶数时需要两个中位值
    if (tmp.size() % 2 == 1) {
        size_t mid = tmp.size() / 2;
        std::nth_element(tmp.begin(), tmp.begin() + mid, tmp.end());
        return tmp[mid];
    } else {
        size_t mid_hi = tmp.size() / 2;
        std::nth_element(tmp.begin(), tmp.begin() + mid_hi, tmp.end());
        double hi = tmp[mid_hi];
        std::nth_element(tmp.begin(), tmp.begin() + mid_hi - 1, tmp.end());
        double lo = tmp[mid_hi - 1];
        return (lo + hi) / 2.0;
    }
}

CumMax::CumMax(int32_t window) : _window(window), _count(0) {
}

context_t CumMax::operator()(const Map<String, context_t>& args) {
    double value;
    std::visit([&value] (auto&& v) {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, double>) {
            value = v;
        }
        else if constexpr (std::is_same_v<T, Vector<double>>) {
            value = v.empty() ? std::nan("nan") : v.back();
        } else {
            value = std::nan("nan");
        }
    }, args.begin()->second);

    // NaN 不可比较，混进队列会永久占据队首并污染后续所有结果。
    // 跳过它（相当于该 bar 没有观测），窗口按实际收到的有效 bar 计。
    if (std::isnan(value)) {
        return std::nan("nan");
    }

    const int32_t idx = _count++;

    // 队尾弹出所有 ≤ 新值的下标：这些位置上的值被新值支配，
    // 而新值位置更靠后、滑出更晚，它们永远不可能再成为窗口最大值。
    while (!_dq.empty() && _dq.back().second <= value) {
        _dq.pop_back();
    }
    _dq.emplace_back(idx, value);

    // 队首弹出已滑出窗口的下标
    const int32_t windowStart = idx - _window + 1;
    while (!_dq.empty() && _dq.front().first < windowStart) {
        _dq.pop_front();
    }

    // 窗口未满时返回 NaN，与 MA/Median 保持一致的预热语义
    if (_count < _window) {
        return std::nan("nan");
    }
    return _dq.front().second;
}

context_t VPCorr::operator()(const Map<String, context_t>& args) {
    // 按槽位名提取（与 FunctionNode::methodSlotMap 的契约）
    // methodSlotMap 定义: {"price": "close", "volume": "volume"}
    // FunctionNode 保证传入这些槽位，过滤掉上游其他值
    if (args.find("price") == args.end() || args.find("volume") == args.end()) {
        return std::nan("nan");
    }

    auto extractDouble = [](const context_t& val) -> double {
        return std::visit([](const auto& v) -> double {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, double>) return v;
            else if constexpr (std::is_same_v<T, Vector<double>>) return v.empty() ? 0.0 : v.back();
            else return 0.0;
        }, val);
    };

    double close = extractDouble(args.at("price"));
    double volume = extractDouble(args.at("volume"));

    // 第一个 bar：只记录 prev，不计算收益率，返回 NaN。
    // 这是 VPCorr 的关键特性：N 个 bar 输入产生 N-1 个收益率输出，
    // 第一个 bar 的 NaN 输出必须被 FunctionNode 写入 context 以保持与时间向量对齐。
    if (!_hasPrev) {
        _prevClose = close;
        _prevVolume = volume;
        _hasPrev = true;
        return std::nan("nan");
    }

    // 计算对数收益率和成交量变化率
    double ret = 0, volChg = 0;
    if (_prevClose > 0 && _prevVolume > 0) {
        ret = std::log(close / _prevClose);
        volChg = volume / _prevVolume - 1.0;
    }
    _prevClose = close;
    _prevVolume = volume;

    // 更新环形缓冲
    if (_count < _window) {
        _retBuf[_count] = ret;
        _volBuf[_count] = volChg;
        ++_count;
    } else {
        _retBuf[_nextIndex] = ret;
        _volBuf[_nextIndex] = volChg;
        _nextIndex = (_nextIndex + 1) % _window;
    }

    // 数据不足窗口时返回 NaN
    if (_count < _window) {
        return std::nan("nan");
    }

    // 计算滚动相关系数
    double sumR = 0, sumV = 0, sumRR = 0, sumVV = 0, sumRV = 0;
    size_t n = _count;
    for (size_t i = 0; i < n; ++i) {
        double r = _retBuf[i];
        double v = _volBuf[i];
        sumR += r;
        sumV += v;
        sumRR += r * r;
        sumVV += v * v;
        sumRV += r * v;
    }

    double meanR = sumR / n;
    double meanV = sumV / n;
    double varR = sumRR / n - meanR * meanR;
    double varV = sumVV / n - meanV * meanV;
    double covRV = sumRV / n - meanR * meanV;

    double denom = std::sqrt(varR * varV);
    if (denom < 1e-12) {
        return 0.0;
    }

    double corr = covRV / denom;
    // 截断到 [-1, 1]
    if (corr < -1.0) corr = -1.0;
    if (corr > 1.0) corr = 1.0;

    return corr;
}

// ── ATR 实现 ───────────────────────────────────────────────
//
// True Range = max(high - low, |high - prev_close|, |low - prev_close|)
// ATR = 滑动窗口均值(TR, period)
//
// 第一个 bar 仅记录 prevClose，不计算 TR，返回 NaN。
// 从第二个 bar 开始计算 TR 并更新环形缓冲。
// 累积满 period 个 TR 后开始输出有效 ATR 值。
//

ATR::ATR(int32_t period)
    : _period(period), _count(0), _nextIndex(0),
      _prevClose(0), _hasPrev(false)
{
    _trBuffer.resize(period, 0.0);
}

context_t ATR::operator()(const Map<String, context_t>& args) {
    if (args.find("high") == args.end() ||
        args.find("low") == args.end() ||
        args.find("close") == args.end()) {
        return std::nan("nan");
    }

    auto extractDouble = [](const context_t& val) -> double {
        return std::visit([](const auto& v) -> double {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, double>) return v;
            else if constexpr (std::is_same_v<T, Vector<double>>)
                return v.empty() ? 0.0 : v.back();
            else return 0.0;
        }, val);
    };

    double high  = extractDouble(args.at("high"));
    double low   = extractDouble(args.at("low"));
    double close = extractDouble(args.at("close"));

    // 第一个 bar：只记录 prevClose，不计算 TR
    if (!_hasPrev) {
        _prevClose = close;
        _hasPrev = true;
        return std::nan("nan");
    }

    // True Range = max(H-L, |H-prevC|, |L-prevC|)
    double tr = std::max({high - low,
                          std::abs(high - _prevClose),
                          std::abs(low  - _prevClose)});
    _prevClose = close;

    // 更新环形缓冲
    if (_count < _period) {
        _trBuffer[_count] = tr;
        _sumAcc.add(tr);
        ++_count;
    } else {
        double old_tr = _trBuffer[_nextIndex];
        _sumAcc.sub(old_tr);
        _trBuffer[_nextIndex] = tr;
        _sumAcc.add(tr);
        _nextIndex = (_nextIndex + 1) % _period;
    }

    // 数据不足窗口时返回 NaN
    if (_count < _period) {
        return std::nan("nan");
    }

    return _sumAcc.sum() / _count;
}
