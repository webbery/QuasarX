#pragma once

/// NIPALS PLS（偏最小二乘）内核
///
/// 输入 X、Y 需为已标准化的 z 分数，内部不再做中心化。
/// 与 Python 侧 lab/simulation/research/build_sentiment_index.py 的
/// pls_nipals / _explained_variance 同序同口径。

#include <Eigen/Dense>

#include <vector>

namespace pls {

using Mat = Eigen::MatrixXd;
using Vec = Eigen::VectorXd;

/// 单个 PLS 成分
struct Component {
    Vec    _w;                          ///< 权重（单位化）
    Vec    _p;                          ///< 载荷
    double _q        = 0.0;             ///< Y 侧标量
    Vec    _t;                          ///< 成分分数
    int    _iters    = 0;               ///< 迭代次数
    bool   _converged = false;          ///< 是否收敛
    double _delta    = 0.0;             ///< 末轮 ||w_new - w||
    double _corr     = 0.0;             ///< 与目标的相关
    bool   _flipped  = false;           ///< 是否整体取负
    double _expl_var_x = 0.0;           ///< 累计解释 X 方差（含本成分）
    double _expl_var_y = 0.0;           ///< 累计解释 Y 方差（含本成分）
};

/// 一次 PLS 拟合的完整结果
struct Result {
    std::vector<Component> _components;
    double _expl_var_x = 0.0;  ///< 累计解释 X 方差
    double _expl_var_y = 0.0;  ///< 累计解释 Y 方差
};

/// 单成分的解释方差
struct ExplVar {
    double _x = 0.0;
    double _y = 0.0;
};

// ════════════════════════════════════════════════════════════════════════════
// 核心算法
// ════════════════════════════════════════════════════════════════════════════

/// NIPALS PLS 分解
///
/// @param X            特征矩阵（n×p）
/// @param Y            目标（n）
/// @param n_components 成分数
/// @param tol          收敛阈值（||w_new - w|| < tol）
/// @param max_iter     单成分最大迭代次数
/// @return 成分列表 + 累计解释方差；输入非法时返回空结果
Result nipals(const Mat& X, const Vec& Y, int n_components,
              double tol = 1e-8, int max_iter = 200);

/// 各成分（含累计）的解释方差比例
///
/// @param comps 成分列表（按累计顺序）
/// @return 与 comps 等长的解释方差序列
std::vector<ExplVar> explainedVariance(const Mat& X, const Vec& Y,
                                       const std::vector<Component>& comps);

}  // namespace pls
