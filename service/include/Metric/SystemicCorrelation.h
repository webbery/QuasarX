#pragma once
#include "std_header.h"
#include "json.hpp"

/// 系统性相关因子 (Systemic Correlation by Simple Counting)
/// 复现 Hansen & Zheng (2026) arXiv:2611.36747 的口径:
///
///   每日系统一致性   τ̂• = (M·B² - 1)/(M-1),  B = (U-D)/M,  M = U+D
///   指数一致性       τ̂⋆ = sgn(R)·B,  R = 等权指数收益
///   Proposition 1    τ̂• = (M·τ̂⋆² - 1)/(M-1)      (免分布恒等式)
///   score-driven     η_{t+1} = ω + β·η_t + α·s_t,
///                    s_t = (q̂_t - q_t)/√(q_t(1-q_t)),  q_t = σ(η_t)
///   相关尺度映射     ρ(τ•) = sin(π/2 · τ•)
///
/// 成员变量一律带 `_` 前缀 (项目硬规则, 见 .engineering-discipline/lessons.json
/// 的 cpp-member-var-underscore-prefix)。

/// 单日截面统计量 (论文 Section 2)
struct SystemicDailyStat {
    time_t _date = 0;            ///< 交易日
    int _up = 0;                 ///< 上涨家数 U
    int _down = 0;               ///< 下跌家数 D
    int _total = 0;              ///< 有效数 M = U + D
    double _breadth = 0.0;       ///< 广度 B = (U-D)/M
    double _index_ret = 0.0;     ///< 等权指数收益 R (对当日有收益的标的取均值)
    double _tau_sys = 0.0;       ///< τ̂• = (M·B²-1)/(M-1)
    double _tau_idx = 0.0;       ///< τ̂⋆ = sgn(R)·B
    double _q_sys = 0.0;         ///< q̂• = (1+τ̂•)/2
};

/// score-driven 二项模型参数 (论文式 (3))
struct ScoreDrivenParams {
    double _omega = 0.0;   ///< 无条件漂移 (锚点); 长期均衡 η* = ω/(1-β)
    double _alpha = 0.1;   ///< 对当日意外 s_t 的反应增益
    double _beta = 0.98;   ///< 状态持续性 (AR 系数)

    /// 冲击半衰期(交易日) = ln(0.5)/ln(β); β 非法时返回 0
    double HalfLife() const;

    nlohmann::json ToJson() const;
};

/// 过滤后的单日因子 (API 返回的观测点)
struct SystemicFactorPoint {
    time_t _date = 0;
    double _rho = 0.0;       ///< ρ(τ•) 相关尺度
    double _tau = 0.0;       ///< τ• 系统一致性 (过滤后)
    double _tau_raw = 0.0;   ///< τ̂• 原始截面一致性 (M·B²-1)/(M-1), 未滤波
    double _eta = 0.0;       ///< η_t 状态量 (一致概率的 log-odds)
    double _q = 0.0;         ///< q_t = σ(η_t)
    double _breadth = 0.0;   ///< 当日广度 |B|
    int _up = 0;             ///< 当日上涨家数
    int _down = 0;           ///< 当日下跌家数
    int _n_stocks = 0;       ///< 当日有效标的数
};

/// 截面加载结果: 逐日统计量 + 参与统计的标的数
struct SystemicPanel {
    std::vector<SystemicDailyStat> _stats;   ///< 逐日截面统计量
    std::vector<std::string> _symbols;       ///< 成功载入的标的
    std::vector<std::string> _missing;       ///< 找不到文件的标的
    int _min_stocks = 0;                     ///< 每日有效标的数下限 (不足则该日剔除)
};

/// logistic 函数 σ(x)
double systemic_sigmoid(double x);

/// 由当日各标的收益计算截面统计量。
/// returns: 各标的当日收益; NaN 表示该标的当日无有效收益(停牌/未上市), 会被剔除。
/// 零收益计入"有效"但既不算涨也不算跌 (与论文 M = U+D 的口径一致)。
SystemicDailyStat compute_systemic_daily_stat(time_t date, const std::vector<double>& returns);

/// Proposition 1 的逐日误差: |τ̂• - (M·τ̂⋆²-1)/(M-1)|。恒等式成立时应为 0。
double proposition1_error(const SystemicDailyStat& stat);

/// score-driven 递推滤波器 (可增量推进: 每来一个交易日只需 Advance 一次)
class ScoreDrivenFilter {
public:
    ScoreDrivenFilter() = default;
    ScoreDrivenFilter(const ScoreDrivenParams& params, double eta1);

    /// 用当日观测 q̂ 推进一步 (更新内部 η)
    void Advance(double qhat);

    double Eta() const { return _eta; }   ///< η_t
    double Q() const;                     ///< q_t = σ(η_t)
    double Tau() const;                   ///< τ = 2q-1
    double Rho() const;                   ///< ρ = sin(π/2·τ)

    const ScoreDrivenParams& Params() const { return _params; }
    void SetParams(const ScoreDrivenParams& params) { _params = params; }
    void SetEta(double eta) { _eta = eta; }

private:
    ScoreDrivenParams _params;
    double _eta = 0.0;
};

/// QML 估计 (论文 Section 3): 最大化 Σ_t [X_t·log q_t + (N_t-X_t)·log(1-q_t)]
/// qhat:   当日一致率 q̂_t = X_t/N_t
/// trials: 当日试验数 N_t
/// 失败时返回 false, 并把"原因 + 正确改法"写进 err (见 engineering-discipline 纪律 3.4)。
bool estimate_score_driven(const std::vector<double>& qhat,
                           const std::vector<double>& trials,
                           ScoreDrivenParams& out,
                           String* err = nullptr);

/// 端到端过滤: 截面统计量序列 -> 逐日因子序列。
/// eta1: 初始 log-odds (通常取样本前两个月的平均一致率)。
std::vector<SystemicFactorPoint> filter_systemic_series(const std::vector<SystemicDailyStat>& stats,
                                                         const ScoreDrivenParams& params,
                                                         double eta1);

/// 由 q̂ 序列反推初始 log-odds (前 n_init 个观测的平均一致率)
double initial_eta(const std::vector<double>& qhat, size_t n_init);

/// 从 {data_dir}/{symbol}.csv 载入后复权收盘价, 逐日算截面统计量。
///
/// 文件格式: 表头必须是 `datetime,open,close,high,low,volume,amount,turnover_rate`,
/// close 取第 3 列 (col[2]) —— 与 tools/download_quote_bs.py 的输出一致。
/// 停牌日(该标的当日无行)按前值填充 => 收益 0; 连续停牌超过 max_stale 个交易日
/// 视为退市, 不再前值填充。
///
/// 失败时返回 false, 并把"原因 + 正确改法"写进 err。
bool load_systemic_panel(const String& data_dir,
                          const std::vector<String>& symbols,
                          const String& start_date,
                          const String& end_date,
                          int max_stale,
                          int min_stocks,
                          SystemicPanel& out,
                          String* err = nullptr);
