#include "Util/mathematics.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace mathematics {
namespace {

/// 正则化不完全 Beta 的连分式（Lentz 法）
double betacf(double a, double b, double x) {
    const int    kMaxIter = 200;
    const double kEps     = 3e-16;
    const double kFpMin   = 1e-300;

    const double qab = a + b;
    const double qap = a + 1.0;
    const double qam = a - 1.0;
    double c = 1.0;
    double d = 1.0 - qab * x / qap;
    if (std::abs(d) < kFpMin) d = kFpMin;
    d = 1.0 / d;
    double h = d;

    for (int m = 1; m <= kMaxIter; ++m) {
        const int m2 = 2 * m;
        double aa = m * (b - m) * x / ((qam + m2) * (a + m2));
        d = 1.0 + aa * d;
        if (std::abs(d) < kFpMin) d = kFpMin;
        c = 1.0 + aa / c;
        if (std::abs(c) < kFpMin) c = kFpMin;
        d = 1.0 / d;
        h *= d * c;

        aa = -(a + m) * (qab + m) * x / ((a + m2) * (qap + m2));
        d = 1.0 + aa * d;
        if (std::abs(d) < kFpMin) d = kFpMin;
        c = 1.0 + aa / c;
        if (std::abs(c) < kFpMin) c = kFpMin;
        d = 1.0 / d;
        const double del = d * c;
        h *= del;
        if (std::abs(del - 1.0) < kEps) break;
    }
    return h;
}

}  // namespace

double mean(const Vec& v) {
    return v.size() > 0 ? v.mean() : kNaN;
}

double populationStd(const Vec& v) {
    const int n = static_cast<int>(v.size());
    if (n < 2) return 0.0;
    const double m = v.mean();
    return std::sqrt((v.array() - m).square().sum() / static_cast<double>(n));
}

double sampleStd(const Vec& v) {
    const int n = static_cast<int>(v.size());
    if (n < 2) return 0.0;
    const double m = v.mean();
    return std::sqrt((v.array() - m).square().sum() / static_cast<double>(n - 1));
}

double pearson(const Vec& a, const Vec& b) {
    const int n = static_cast<int>(a.size());
    if (n < 2 || b.size() != a.size()) return 0.0;
    const double ma = a.mean();
    const double mb = b.mean();
    double saa = 0.0;
    double sbb = 0.0;
    double sab = 0.0;
    for (int i = 0; i < n; ++i) {
        const double da = a(i) - ma;
        const double db = b(i) - mb;
        saa += da * da;
        sbb += db * db;
        sab += da * db;
    }
    if (saa <= 0.0 || sbb <= 0.0) return 0.0;
    return sab / std::sqrt(saa * sbb);
}

double median(const Vec& v) {
    const int n = static_cast<int>(v.size());
    if (n == 0) return kNaN;
    std::vector<double> buf(v.data(), v.data() + n);
    std::sort(buf.begin(), buf.end());
    return (n % 2) ? buf[n / 2] : 0.5 * (buf[n / 2 - 1] + buf[n / 2]);
}

bool isConstantColumn(const Vec& col) {
    if (col.size() == 0) return true;
    const double v0 = col(0);
    for (int i = 1; i < col.size(); ++i) {
        if (std::abs(col(i) - v0) > 1e-12) return false;
    }
    return true;
}

double conditionNumber(const Mat& A) {
    if (A.cols() < 2 || A.rows() < 2) return 0.0;
    Mat S = A;
    for (int j = 0; j < S.cols(); ++j) {
        const double nrm = S.col(j).norm();
        if (nrm > 1e-12) S.col(j) /= nrm;
    }
    Eigen::JacobiSVD<Mat> svd(S);
    const Vec sv = svd.singularValues();
    const double smin = sv(sv.size() - 1);
    return smin > 0.0 ? sv(0) / smin : kInf;
}

double regularizedIncompleteBeta(double a, double b, double x) {
    if (!(a > 0.0) || !(b > 0.0)) return kNaN;
    if (x <= 0.0) return 0.0;
    if (x >= 1.0) return 1.0;

    const double lbeta = std::lgamma(a) + std::lgamma(b) - std::lgamma(a + b);
    const double front = std::exp(a * std::log(x) + b * std::log1p(-x) - lbeta);
    if (x < (a + 1.0) / (a + b + 2.0)) {
        return front * betacf(a, b, x) / a;
    }
    return 1.0 - std::exp(b * std::log1p(-x) + a * std::log(x) - lbeta) *
                     betacf(b, a, 1.0 - x) / b;
}

double studentTTwoSidedP(double t, double df) {
    if (!std::isfinite(t) || !(df > 0.0)) return kNaN;
    if (t == 0.0) return 1.0;
    const double x = df / (df + t * t);
    return regularizedIncompleteBeta(df / 2.0, 0.5, x);
}

}  // namespace mathematics
