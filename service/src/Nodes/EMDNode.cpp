#include "std_header.h"
#include "Nodes/EMDNode.h"
#include "Algorithms/EMD.h"
#include "Algorithms/CEEMDAN.h"
#include "Algorithms/VMD.h"
#include "server.h"
#include "Util/log.h"
#include "Util/system.h"
#include "boost/algorithm/string.hpp"

EMDNode::EMDNode(Server* server)
    : _server(server), _method(EMDMethod::EMD), _numIMFs(5), _ensembles(50), _noiseStd(0.2),
      _alpha(2000.0), _tau(0.0), _tol(1e-6), _windowSize(0),
      _computeEnergyVelocity(false), _computeVolumeRegime(false), _fillmode(WarmupFillType::FillNan) {}

bool EMDNode::Init(const nlohmann::json& config) {
    _label = read<String>(config, "label", "");
    auto params = nested(config, "params");

    // 解析算法类型
    String methodStr = read<String>(params, "method", "emd");
    boost::algorithm::to_lower(methodStr);
    if (methodStr == "ceemdan") {
        _method = EMDMethod::CEEMDAN;
    } else if (methodStr == "vmd") {
        _method = EMDMethod::VMD;
    } else {
        _method = EMDMethod::EMD;
    }

    _numIMFs = read<int>(params, "numIMFs", 0);
    if (_numIMFs < 1 || _numIMFs > 20) {
        throw std::runtime_error("EMD numIMFs must be between 1 and 20, got: " + std::to_string(_numIMFs));
    }

    // 滚动窗口大小
    _windowSize = read<int>(params, "windowSize", 0);
    if (_windowSize < 0 || (_windowSize > 0 && _windowSize < 30)) {
        throw std::runtime_error("EMD windowSize must be 0 (global) or >= 30, got: " + std::to_string(_windowSize));
    }

    // 衍生特征开关
    _computeEnergyVelocity = !read<String>(params, "energyVelocityLabel", "").empty();
    _computeVolumeRegime = !read<String>(params, "volumeRegimeLabel", "").empty();

    // CEEMDAN 专属参数
    if (_method == EMDMethod::CEEMDAN) {
        _ensembles = read<int>(params, "ensembles", 0);
        if (_ensembles < 10 || _ensembles > 200) {
            throw std::runtime_error("CEEMDAN ensembles must be between 10 and 200, got: " + std::to_string(_ensembles));
        }
        _noiseStd = read<double>(params, "noiseStd", 0.0);
        if (_noiseStd < 0.01 || _noiseStd > 1.0) {
            throw std::runtime_error("CEEMDAN noiseStd must be between 0.01 and 1.0, got: " + std::to_string(_noiseStd));
        }
    }

    // VMD 专属参数
    if (_method == EMDMethod::VMD) {
        _alpha = read<double>(params, "alpha", 0.0);
        if (_alpha < 100 || _alpha > 10000) {
            throw std::runtime_error("VMD alpha must be between 100 and 10000, got: " + std::to_string(_alpha));
        }
        _tau = read<double>(params, "tau", _tau);
        if (_tau < 0.0 || _tau > 1.0) {
            throw std::runtime_error("VMD tau must be between 0 and 1, got: " + std::to_string(_tau));
        }
        _tol = read<double>(params, "tol", _tol);
        if (_tol < 1e-9 || _tol > 1e-3) {
            throw std::runtime_error("VMD tol must be between 1e-9 and 1e-3, got: " + std::to_string(_tol));
        }
    }

    // 上游 symbol 列表
    auto symbolSet = discoverUpstreamSymbols();
    if (symbolSet.empty()) {
        WARN("EMDNode: no upstream symbols found");
        return false;
    }
    // symbol prefix 集合，Process 中按 inputKey 前缀匹配
    _symbolPrefixes.clear();
    for (auto sym : symbolSet) {
        _symbolPrefixes.insert(get_symbol(sym) + ".");
    }

    // 实际 edge 连接的输入字段
    auto resolvedInputs = resolveInputConnections();
    Set<String> connectedFields;
    for (auto& [dataName, contextKey] : resolvedInputs) {
        connectedFields.insert(dataName);
    }

    // 已连接字段的所有 symbol 的 context key
    for (auto& item : _ins) {
        auto input_names = item.second->out_elements();
        for (auto& [key, type] : input_names) {
            for (auto& field : connectedFields) {
                String suffix = "." + field;
                if (key.size() > suffix.size() &&
                    key.compare(key.size() - suffix.size(), suffix.size(), suffix) == 0) {
                    _params[key] = type;
                    break;
                }
            }
        }
    }

    // volume 数据的 context key
    if (_computeVolumeRegime) {
        for (auto& [dataName, contextKey] : resolvedInputs) {
            if (dataName == "volume") {
                _volumeContextKey = contextKey;
                break;
            }
        }
        if (_volumeContextKey.empty()) {
            WARN("EMDNode: volume_regime requested but no volume input connected (sourceHandle must carry 'volume')");
        }
    }

    // 构建 per-symbol 输出: {symbol}.label.nimf_0, ...
    for (auto& sym : symbolSet) {
        String prefix = get_symbol(sym);
        for (int i = 0; i < _numIMFs; ++i) {
            String outKey = prefix + "." + _label + ".nimf_" + std::to_string(i);
            _outputs[outKey] = ArgType::Double_TimeSeries;
        }
        if (_computeEnergyVelocity) {
            _outputs[prefix + "." + _label + ".energy_velocity"] = ArgType::Double_TimeSeries;
        }
        if (_computeVolumeRegime) {
            _outputs[prefix + "." + _label + ".volume_regime"] = ArgType::Double_TimeSeries;
        }
    }

    String methodName;
    switch (_method) {
        case EMDMethod::EMD:     methodName = "EMD"; break;
        case EMDMethod::CEEMDAN: methodName = "CEEMDAN"; break;
        case EMDMethod::VMD:     methodName = "VMD"; break;
    }
    INFO("EMDNode initialized: label={}, method={}, numIMFs={}, window={}, inputs={}",
         _label, methodName, _numIMFs, _windowSize > 0 ? std::to_string(_windowSize) : "global",
         _params.size());

    // 预填 _rollingIMFs 所有 key（空 Vector）：Process 在 OMP 中并发写各 inputKey 的 entry
    _rollingIMFs.clear();
    for (const auto& [k, _] : _params) {
        _rollingIMFs.emplace(k, Vector<Vector<double>>{});
    }
    return true;
}

// 重置滚动分解的持久状态
void EMDNode::Prepare(const String& strategy, DataContext& context) {
    _rollingIMFs.clear();
    for (const auto& [k, _] : _params) {
        _rollingIMFs.emplace(k, Vector<Vector<double>>{});
    }
}

// 对单个输入序列执行 EMD（全局或滚动）
bool EMDNode::decomposeOne(const Vector<double>& input_data,
                           Vector<Vector<double>>& out_imfs) const {
    const int n = static_cast<int>(input_data.size());
    if (n < 10) return false;

    // 全局模式：一次性对整个序列做 EMD
    if (_windowSize == 0) {
        if (_method == EMDMethod::VMD) {
            VMD vmd;
            VMD::Config cfg;
            cfg.K = _numIMFs;
            cfg.alpha = _alpha;
            cfg.tau = _tau;
            cfg.tol = _tol;
            auto vresult = vmd.decompose(input_data, cfg);
            out_imfs = vresult.imfs;
        } else if (_method == EMDMethod::CEEMDAN) {
            CEEMDAN ceemdan;
            CEEMDAN::Config cfg;
            cfg.numIMFs = _numIMFs;
            cfg.ensembles = _ensembles;
            cfg.noiseStd = _noiseStd;
            cfg.seed = 42;
            auto result = ceemdan.decompose(input_data, cfg);
            out_imfs = result.imfs;
        } else {
            EMD emd_algo;
            out_imfs = emd_algo.emd(input_data, _numIMFs);
        }
        return true;
    }

    // 滚动窗口模式：每次取 window 天数据做 EMD，只取最后一个 bar 的 IMF 值
    const int w = _windowSize;
    out_imfs.resize(_numIMFs, Vector<double>(n, 0.0));

    // 记录每个 IMF 上一个有效值
    Vector<double> lastValid(_numIMFs, 0.0);

    for (int i = w - 1; i < n; ++i) {
        // 取窗口内数据
        Vector<double> window_data(w);
        for (int j = 0; j < w; ++j) {
            window_data[j] = input_data[i - w + 1 + j];
        }

        // 对窗口数据做 EMD（zeroPad=false：不补零，返回实际产出的 IMF）
        Vector<Vector<double>> win_imfs;
        if (_method == EMDMethod::VMD) {
            VMD vmd;
            VMD::Config cfg;
            cfg.K = _numIMFs;
            cfg.alpha = _alpha;
            cfg.tau = _tau;
            cfg.tol = _tol;
            win_imfs = vmd.decompose(window_data, cfg).imfs;
        } else if (_method == EMDMethod::CEEMDAN) {
            CEEMDAN ceemdan;
            CEEMDAN::Config cfg;
            cfg.numIMFs = _numIMFs;
            cfg.ensembles = _ensembles;
            cfg.noiseStd = _noiseStd;
            cfg.seed = 42;
            cfg.zeroPad = false;
            win_imfs = ceemdan.decompose(window_data, cfg).imfs;
        } else {
            EMD emd_algo;
            win_imfs = emd_algo.emd(window_data, _numIMFs, /*zeroPad=*/false);
        }

        // 只取窗口最后一个 bar 的 IMF 值（即当前 bar）
        // 不足 _numIMFs 的 IMF 延续前一窗口的值
        const int actual = static_cast<int>(win_imfs.size());
        for (int k = 0; k < _numIMFs; ++k) {
            if (k < actual && !win_imfs[k].empty()) {
                lastValid[k] = win_imfs[k].back();
            }
            out_imfs[k][i] = lastValid[k];
        }
    }

    return true;
}

// 计算 energy_velocity: rolling change of total IMF energy
Vector<double> EMDNode::computeEnergyVelocity(const Vector<Vector<double>>& imfs, int window) const {
    const int n = static_cast<int>(imfs[0].size());
    Vector<double> result(n, 0.0);

    // 计算总能量: E[t] = Σ IMF_k[t]^2
    Vector<double> total_energy(n, 0.0);
    for (auto& imf : imfs) {
        for (int i = 0; i < n; ++i) {
            total_energy[i] += imf[i] * imf[i];
        }
    }

    // rolling mean of energy（滚动和：每步一次加一次减）
    double sum = 0.0;
    for (int j = 0; j < window && j < n; ++j) sum += total_energy[j];
    for (int i = window; i < n; ++i) {
        double prev_mean = sum / window;  // 上一窗口 [i-window, i-1]
        sum += total_energy[i] - total_energy[i - window];
        double mean = sum / window;

        // velocity = diff(mean) / mean (即滚动变化率)
        if (prev_mean > 0) {
            result[i] = (mean - prev_mean) / prev_mean;
        }
    }

    return result;
}

// 计算 volume_regime: |IMF_low| / volume (最低频 IMF 能量占比)
Vector<double> EMDNode::computeVolumeRegime(const Vector<Vector<double>>& imfs,
                                             const Vector<double>& volume, int window) const {
    if (imfs.empty() || imfs.front().empty()) return Vector<double>{};

    const int n = static_cast<int>(imfs.front().size());
    if (static_cast<int>(volume.size()) != n) return Vector<double>{};

    Vector<double> result(n, 0.0);

    // 最低频 IMF 是最后一个
    const auto& imf_low = imfs.back();

    // rolling sum of |IMF_low| / volume
    double sum_imf = 0.0, sum_vol = 0.0;
    for (int j = 0; j < window && j < n; ++j) {
        sum_imf += std::abs(imf_low[j]);
        sum_vol += volume[j];
    }
    if (window - 1 < n && sum_vol > 0) {
        result[window - 1] = sum_imf / sum_vol;
    }
    for (int i = window; i < n; ++i) {
        sum_imf += std::abs(imf_low[i]) - std::abs(imf_low[i - window]);
        sum_vol += volume[i] - volume[i - window];
        if (sum_vol > 0) {
            result[i] = sum_imf / sum_vol;
        }
    }

    return result;
}

NodeProcessResult EMDNode::Process(const String& strategy, DataContext& context) {
    // OMP 并行遍历 _params 的 inputKey (每个 inputKey = 1 个 symbol).
    //
    // 并发约束：并行区内只读 DataContext，所有 set/add 留到循环之后串行执行。
    const size_t N = _params.size();
    Vector<String> inputKeys;
    inputKeys.reserve(N);
    for (const auto& [k, _] : _params) inputKeys.push_back(k);

    // ---- 并行计算：只写各自的 outs[idx] 槽位，不碰 context ----
    Vector<SymbolOutput> outs(N);
    Vector<NodeProcessResult> statuses(N, NodeProcessResult::Success);
    EMD_PERF_SPLIT(auto emdParallelStart = PerfClock::now();)
    #pragma omp parallel for schedule(dynamic, 1)
    for (int idx = 0; idx < N; ++idx) {
        statuses[idx] = processSymbol(inputKeys[idx], context, outs[idx]);
    }
    EMD_PERF_SPLIT(
        auto emdPublishStart = PerfClock::now();
        _tParallelMs += ms_since(emdParallelStart);
        for (const auto& o : outs) _tDerivedMs += o._derivedMs;
    )

    // ---- 串行发布：写入顺序与旧实现逐 key 一致 ----
    NodeProcessResult finalResult = NodeProcessResult::Success;
    for (size_t idx = 0; idx < N; ++idx) {
        if (statuses[idx] != NodeProcessResult::Success &&
            finalResult == NodeProcessResult::Success) {
            finalResult = statuses[idx];
        }
        SymbolOutput& out = outs[idx];
        if (out._prefix.empty()) continue;

        if (out._warmup) {
            const double nan = std::numeric_limits<double>::quiet_NaN();
            for (int i = 0; i < _numIMFs; ++i) {
                String outKey = out._prefix + _label + ".nimf_" + std::to_string(i);
                if (context.exist(outKey)) {
                    context.add(outKey, nan);
                } else {
                    context.set(outKey, Vector<double>(1, nan));
                }
            }
            if (_computeEnergyVelocity) {
                String k = out._prefix + _label + ".energy_velocity";
                if (context.exist(k)) context.add(k, nan);
                else context.set(k, Vector<double>(1, nan));
            }
            if (_computeVolumeRegime) {
                String k = out._prefix + _label + ".volume_regime";
                if (context.exist(k)) context.add(k, nan);
                else context.set(k, Vector<double>(1, nan));
            }
            continue;
        }

        if (!out._publish || !out._imfs_view) {
            // 分解失败（Skip）：输出 key 保持旧语义（空序列）。
            // 旧实现靠每 epoch 的预填达成，这里显式清一次。
            clearOutputs(context, out._prefix, 0, /*clearDerived=*/true);
            continue;
        }

        int published = 0;
        if (out._imfs_movable) {
            // 全局模式：_imfs_owned 是本 epoch 的临时结果，发布后不再需要 -> move
            for (auto& imf : out._imfs_owned) {
                if (published >= _numIMFs) break;
                context.set(out._prefix + _label + ".nimf_" + std::to_string(published),
                            std::move(imf));
                ++published;
            }
            out._imfs_owned.clear();
        } else if (out._imfs_incremental) {
            // 滚动模式（增量）：本 epoch 只新算出 1 个值，只把它追加进 context。
            //
            // 旧实现每 epoch 把整段历史 set 进 context：O(n) 拷贝 + 每 epoch 一次
            // 尺寸变大的 realloc（堆顶跟着长 → page fault），整轮 O(n²)。
            // 增量后每 epoch O(1)，序列长度与内容与旧实现逐元素一致：
            // bootstrap 建立的序列长度 = 当时的 bar 数，此后每 epoch +1，
            // 始终等于「已到 bar 数」。
            for (const auto& imf : *out._imfs_view) {
                if (published >= _numIMFs) break;
                String outKey = out._prefix + _label + ".nimf_" + std::to_string(published);
                // 失步自愈：context 里的长度比持久状态少 1 才说明只差本 epoch
                // 这一个值；否则（key 不存在 / 被清过）退回整段重写
                if (context.exist(outKey) &&
                    context.get<Vector<double>>(outKey).size() + 1 == imf.size()) {
                    context.add(outKey, out._imfs_new[published]);
                } else {
                    context.set(outKey, imf);
                }
                ++published;
            }
        } else {
            // 滚动模式（bootstrap）：整段写入一次，此后每 epoch 走增量分支
            for (const auto& imf : *out._imfs_view) {
                if (published >= _numIMFs) break;
                // imfs_view 是 const 引用 → 这里是拷贝（bootstrap 只发生一次）
                context.set(out._prefix + _label + ".nimf_" + std::to_string(published), imf);
                ++published;
            }
        }

        // 产出的 IMF 少于 _numIMFs 时，把没产出的 key 清成空序列（保持旧语义）
        if (published < _numIMFs) {
            clearOutputs(context, out._prefix, published, /*clearDerived=*/false);
        }

        if (_computeEnergyVelocity) {
            context.set(out._prefix + _label + ".energy_velocity",
                        std::move(out._energy_velocity));
        }
        if (out._has_volume_regime) {
            context.set(out._prefix + _label + ".volume_regime",
                        std::move(out._volume_regime));
        }
    }

    // 每 500 epoch 打一行内部耗时拆分，用来定位 EMD 的耗时花在哪一段
    EMD_PERF_SPLIT(
        _tPublishMs += ms_since(emdPublishStart);
        if (context.GetEpoch() > 0 && context.GetEpoch() % 500 == 0) {
            INFO("[EMDNode] epoch={} parallel={:.1f}ms derived={:.1f}ms publish={:.1f}ms",
                 context.GetEpoch(), _tParallelMs, _tDerivedMs, _tPublishMs);
        }
    )
    return finalResult;
}

// 清空某个 symbol 的输出 key（分解失败 / 产出少于 numIMFs 时保持旧语义）
void EMDNode::clearOutputs(DataContext& context, const String& prefix,
                           int fromImf, bool clearDerived) {
    for (int i = fromImf; i < _numIMFs; ++i) {
        context.set(prefix + _label + ".nimf_" + std::to_string(i), Vector<double>{});
    }
    if (clearDerived) {
        if (_computeEnergyVelocity) {
            context.set(prefix + _label + ".energy_velocity", Vector<double>{});
        }
        if (_computeVolumeRegime) {
            context.set(prefix + _label + ".volume_regime", Vector<double>{});
        }
    }
}

NodeProcessResult EMDNode::processSymbol(const String& inputKey, DataContext& context,
                                         SymbolOutput& out) {
    // 先匹配 symbol prefix：缺失 key 的 warmup 路径也要用它。
    // 修复 bug: 旧实现用 inputKey.find('.') 截取，对 "sz.000423.volume"
    // 会截成 "sz."（symbol 自身的 '.' 被吃掉）。改用 Init 时缓存的
    // _symbolPrefixes（"sz.000423."）按前缀匹配，避免被 symbol 中的 '.' 干扰。
    String prefix;
    for (auto& p : _symbolPrefixes) {
        if (inputKey.size() > p.size() &&
            inputKey.compare(0, p.size(), p) == 0) {
            prefix = p;
            break;
        }
    }
    if (prefix.empty()) {
        WARN("EMDNode: cannot determine symbol prefix for inputKey '{}'", inputKey);
        return NodeProcessResult::Skip;
    }
    out._prefix = prefix;

    // 实时模式下 QuoteInputNode 只要有一个标的有行情就返回 Success，本轮其余
    // 标的的 key 可能尚未写入（首包/停牌）。这里必须容忍缺失、不能抛异常：
    // processSymbol 运行在 OpenMP 并行区内，C++ 异常无法跨并行区传播，一旦
    // context.get() 抛出 out_of_range，libgomp 会直接 std::terminate。
    if (!context.exist(inputKey)) {
        out._warmup = true;
        return NodeProcessResult::Success;
    }

    // 从 DataContext 获取输入时间序列（避免拷贝，用 const 引用）
    auto& value = context.get(inputKey);
    const Vector<double>* pInput = std::get_if<Vector<double>>(&value);
    if (!pInput) {
        WARN("EMDNode input {} is not a time series", inputKey);
        return NodeProcessResult::Error;
    }
    const auto& input_data = *pInput;
    const int n = static_cast<int>(input_data.size());

    const int minLen = _windowSize > 0 ? _windowSize : 10;
    if (n < minLen) {
        // warmup 期：输出 NaN 占位，保持向量长度与输入同步。
        // 下游节点（FunctionNode/XGBoostNode）可读到 key，
        // 由 XGBoostNode 的 80% 有效性规则决定是否跳过推理。
        out._warmup = true;
        return NodeProcessResult::Success;
    }

    if (_windowSize > 0) {
        // ===== 滚动模式：增量计算，只处理最新窗口 =====
        // _rollingIMFs 在 Init 已预填该 key (空 entry), 此处取到的 ref 不会触发 map insert
        auto& stored = _rollingIMFs.at(inputKey);

        // 滚动状态必须与当前输入长度对齐
        assert(stored.empty() ||
               static_cast<int>(stored.front().size()) == n - 1);

        if (stored.empty()) {
            // 首次：计算全部位置（bootstrap）
            Vector<Vector<double>> imfs;
            if (!decomposeOne(input_data, imfs)) {
                WARN("EMDNode decomposition failed for input {}", inputKey);
                return NodeProcessResult::Skip;
            }
            stored = std::move(imfs);   // 分解结果直接搬进持久状态，不拷贝
            // bootstrap：整段发布一次，之后每 epoch 走增量分支
            out._imfs_incremental = false;
        } else {
            // 后续 epoch：只计算最新一个窗口（O(1) 而非 O(n)）
            const int w = _windowSize;
            Vector<double> window_data(w);
            for (int j = 0; j < w; ++j) {
                window_data[j] = input_data[n - w + j];
            }

            Vector<Vector<double>> win_imfs;
            if (_method == EMDMethod::VMD) {
                VMD vmd;
                VMD::Config cfg;
                cfg.K = _numIMFs; cfg.alpha = _alpha;
                cfg.tau = _tau; cfg.tol = _tol;
                win_imfs = vmd.decompose(window_data, cfg).imfs;
            } else if (_method == EMDMethod::CEEMDAN) {
                CEEMDAN ceemdan;
                CEEMDAN::Config cfg;
                cfg.numIMFs = _numIMFs; cfg.ensembles = _ensembles;
                cfg.noiseStd = _noiseStd; cfg.seed = 42;
                cfg.zeroPad = false;
                win_imfs = ceemdan.decompose(window_data, cfg).imfs;
            } else {
                EMD emd_algo;
                win_imfs = emd_algo.emd(window_data, _numIMFs, /*zeroPad=*/false);
            }

            // 追加最新值到持久存储
            // 不足 _numIMFs 的 IMF 延续前一值，避免虚假零值
            const int actual = static_cast<int>(win_imfs.size());
            out._imfs_new.assign(_numIMFs, 0.0);
            for (int k = 0; k < _numIMFs; ++k) {
                if (k >= static_cast<int>(stored.size())) {
                    stored.emplace_back(Vector<double>(n - 1, 0.0));
                }
                double val = (k < actual && !win_imfs[k].empty())
                    ? win_imfs[k].back()
                    : (stored[k].empty() ? 0.0 : stored[k].back());
                stored[k].push_back(val);
                out._imfs_new[k] = val;   // 本 epoch 的新值，增量发布用
            }
            out._imfs_incremental = true;
        }

        // 直接指向持久状态：整段历史不再拷进 SymbolOutput
        out._imfs_view = &stored;
    } else {
        // ===== 全局模式：每次完整分解 =====
        Vector<Vector<double>> imfs;
        if (!decomposeOne(input_data, imfs)) {
            WARN("EMDNode decomposition failed for input {}", inputKey);
            return NodeProcessResult::Skip;
        }
        out._imfs_owned = std::move(imfs);
        out._imfs_view = &out._imfs_owned;
        out._imfs_movable = true;
    }

    const Vector<Vector<double>>& imfs = *out._imfs_view;

    // 计算衍生特征（如果启用）：返回值是现算的新序列，发布时直接 move 进 context
    int window = _windowSize > 0 ? _windowSize : 20;
    EMD_PERF_SPLIT(auto derivedStart = PerfClock::now();)
    if (_computeEnergyVelocity) {
        out._energy_velocity =
            computeEnergyVelocity(imfs, window);
    }
    if (_computeVolumeRegime) {
        // 从当前 inputKey 推导同 symbol 的 volume key
        String volKey = prefix + "volume";
        try {
            const auto& vol = context.get<Vector<double>>(volKey);
            out._volume_regime =
                computeVolumeRegime(imfs, vol, window);
            out._has_volume_regime = true;
        } catch (...) {
            WARN("EMDNode: volume_regime requested but no volume input found for {}", prefix);
        }
    }
    EMD_PERF_SPLIT(out._derivedMs = ms_since(derivedStart);)

    out._publish = true;
    return NodeProcessResult::Success;
}

Map<String, ArgType> EMDNode::out_elements() {
    return _outputs;
}

void EMDNode::UpdateLabel(const String& label) {
    if (_label != label) {
        Map<String, ArgType> new_outputs;
        for (auto& item : _outputs) {
            String name = item.first;
            boost::algorithm::replace_all(name, _label, label);
            new_outputs[name] = item.second;
        }
        _outputs.swap(new_outputs);
        _label = label;
    }
}

const nlohmann::json EMDNode::getParams() {
    return {
        {"method", {
            {"type", "select"},
            {"default", "emd"},
            {"options", {
                {{"label", "EMD (标准)"}},
                {{"label", "CEEMDAN (完备集合)"}},
                {{"label", "VMD (变分)"}}
            }}
        }},
        {"numIMFs", {{"type", "number"}, {"default", 5}, {"min", 1}, {"max", 20}}},
        {"windowSize", {{"type", "number"}, {"default", 0}, {"min", 0}, {"max", 500},
                        {"description", "滚动窗口大小: 0=全序列一次分解, >0=滚动窗口EMD (建议120)"}}},
        {"能量变化率", {{"type", "label"}, {"default", ""},
                        {"description", "能量变化率输出标签（连接下游时自动填充）"}}},
        {"成交量体制", {{"type", "label"}, {"default", ""},
                        {"description", "成交量体制输出标签（连接下游时自动填充）"}}},
        {"ensembles", {{"type", "number"}, {"default", 50}, {"min", 10}, {"max", 200},
                       {"dependsOn", "method"}, {"dependsValue", "ceemdan"}}},
        {"noiseStd", {{"type", "number"}, {"default", 0.2}, {"min", 0.01}, {"max", 1.0},
                      {"dependsOn", "method"}, {"dependsValue", "ceemdan"}}},
        {"alpha", {{"type", "number"}, {"default", 2000}, {"min", 100}, {"max", 10000},
                   {"dependsOn", "method"}, {"dependsValue", "vmd"},
                   {"description", "带宽惩罚参数: 大=窄带, 小=宽带"}}},
        {"tau", {{"type", "number"}, {"default", 0}, {"min", 0}, {"max", 1}, "step", 0.1,
                 {"dependsOn", "method"}, {"dependsValue", "vmd"},
                 {"description", "对偶上升步长: 0=严格重构, 大=容忍噪声"}}},
        {"tol", {{"type", "number"}, {"default", 0.000001}, {"min", 1e-9}, {"max", 1e-3},
                 {"dependsOn", "method"}, {"dependsValue", "vmd"},
                 {"description", "收敛阈值: 越小越精确但迭代越多"}}}
    };
}
