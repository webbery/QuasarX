#pragma once

/// 通用数学工具
///
/// 只依赖 Eigen + std，不引入 std_header.h，可被算法内核直接引用。

#include <Eigen/Dense>

#include <limits>

namespace mathematics {

using Mat = Eigen::MatrixXd;
using Vec = Eigen::VectorXd;

/// NaN 常量
inline constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

/// 无穷大常量
inline constexpr double kInf = std::numeric_limits<double>::infinity();

/// 均值；空向量返回 NaN
double mean(const Vec& v);

/// 总体标准差（ddof = 0）
double populationStd(const Vec& v);

/// 样本标准差（ddof = 1）；样本不足 2 个时返回 0
double sampleStd(const Vec& v);

/// Pearson 相关系数；样本不足或分母为 0 时返回 0
double pearson(const Vec& a, const Vec& b);

/// 中位数（排序后取中位，偶数个取中间两数均值）；空向量返回 NaN
double median(const Vec& v);

/// 列是否恒定
bool isConstantColumn(const Vec& col);

/// 列归一化后的条件数；矩阵退化时返回 inf
double conditionNumber(const Mat& A);

/// 正则化不完全 Beta 函数 I_x(a, b)
double regularizedIncompleteBeta(double a, double b, double x);

/// 双侧 student-t p 值：p = I_{df/(df+t^2)}(df/2, 1/2)
double studentTTwoSidedP(double t, double df);

}  // namespace mathematics
