#include "Algorithms/pls.h"

#include "Util/mathematics.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace pls {
namespace {

constexpr double kTiny = 1e-300;

}  // namespace

Result nipals(const Mat& X, const Vec& Y, int n_components, double tol, int max_iter) {
    Result out;
    const Eigen::Index n = X.rows();
    const Eigen::Index p = X.cols();
    if (n < 2 || p < 1 || Y.size() != n || n_components < 1) return out;

    Mat Xw = X;
    Vec Yw = Y;

    for (int ci = 0; ci < n_components; ++ci) {
        Component c;
        c._w = Vec::Zero(p);
        c._w(0) = 1.0;
        Vec u = Yw;
        double delta = std::numeric_limits<double>::infinity();
        bool broke = false;

        for (int it = 1; it <= max_iter; ++it) {
            c._iters = it;
            Vec wNew = Xw.transpose() * u;
            const double uu = u.dot(u);
            if (uu > 0.0) wNew /= uu;
            const double nrm = wNew.norm();
            if (!std::isfinite(nrm) || nrm < kTiny) {
                broke = true;
                break;
            }
            wNew /= nrm;
            delta = (wNew - c._w).norm();
            c._w = wNew;

            Vec t = Xw * c._w;
            const double ww = c._w.dot(c._w);
            if (ww > 0.0) t /= ww;
            Vec pLoad = Xw.transpose() * t;
            const double tt = t.dot(t);
            if (tt <= 0.0) {
                broke = true;
                break;
            }
            pLoad /= tt;
            const double q = Yw.dot(t) / tt;
            if (std::abs(q) < kTiny) {
                broke = true;
                break;
            }
            u = Yw * (q / (q * q));

            if (delta < tol) {
                c._converged = true;
                break;
            }
        }
        (void)broke;

        Vec t = Xw * c._w;
        const double ww = c._w.dot(c._w);
        if (ww > 0.0) t /= ww;
        Vec pLoad = Xw.transpose() * t;
        const double tt = t.dot(t);
        if (tt > 0.0) pLoad /= tt;
        double q = (tt > 0.0) ? Yw.dot(t) / tt : 0.0;

        double corr = (mathematics::populationStd(Yw) > 0.0)
                          ? mathematics::pearson(t, Yw)
                          : 0.0;
        if (corr < 0.0) {
            c._w = -c._w;
            t = -t;
            pLoad = -pLoad;
            q = -q;
            corr = -corr;
            c._flipped = true;
        }

        c._p = pLoad;
        c._q = q;
        c._t = t;
        c._delta = delta;
        c._corr = corr;
        out._components.push_back(c);

        Xw.noalias() -= t * pLoad.transpose();
        Yw.noalias() -= t * q;
    }

    const std::vector<ExplVar> ev = explainedVariance(X, Y, out._components);
    for (size_t i = 0; i < out._components.size() && i < ev.size(); ++i) {
        out._components[i]._expl_var_x = ev[i]._x;
        out._components[i]._expl_var_y = ev[i]._y;
    }
    if (!out._components.empty()) {
        out._expl_var_x = out._components.back()._expl_var_x;
        out._expl_var_y = out._components.back()._expl_var_y;
    }
    return out;
}

std::vector<ExplVar> explainedVariance(const Mat& X, const Vec& Y,
                                       const std::vector<Component>& comps) {
    std::vector<ExplVar> out;
    const Eigen::Index n = X.rows();
    const Eigen::Index p = X.cols();
    if (n < 1 || p < 1 || Y.size() != n) return out;

    Vec xMean = X.colwise().mean();
    const double yMean = Y.mean();
    double sstX = 0.0;
    for (Eigen::Index j = 0; j < p; ++j) {
        for (Eigen::Index i = 0; i < n; ++i) {
            const double d = X(i, j) - xMean(j);
            sstX += d * d;
        }
    }
    double sstY = 0.0;
    for (Eigen::Index i = 0; i < n; ++i) {
        const double d = Y(i) - yMean;
        sstY += d * d;
    }

    Mat xHat = Mat::Zero(n, p);
    Vec yHat = Vec::Zero(n);
    for (const Component& c : comps) {
        if (c._t.size() != n || c._p.size() != p) continue;
        xHat.noalias() += c._t * c._p.transpose();
        yHat.noalias() += c._t * c._q;
        ExplVar ev;
        if (sstX > 0.0) {
            double sse = 0.0;
            for (Eigen::Index j = 0; j < p; ++j) {
                for (Eigen::Index i = 0; i < n; ++i) {
                    const double d = X(i, j) - xHat(i, j);
                    sse += d * d;
                }
            }
            ev._x = 1.0 - sse / sstX;
        } else {
            ev._x = std::numeric_limits<double>::quiet_NaN();
        }
        if (sstY > 0.0) {
            double sse = 0.0;
            for (Eigen::Index i = 0; i < n; ++i) {
                const double d = Y(i) - yHat(i);
                sse += d * d;
            }
            ev._y = 1.0 - sse / sstY;
        } else {
            ev._y = std::numeric_limits<double>::quiet_NaN();
        }
        out.push_back(ev);
    }
    return out;
}

}  // namespace pls
