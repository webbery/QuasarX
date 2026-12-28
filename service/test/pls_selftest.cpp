/// PLS 内核对拍（独立可执行程序，不进 service 的 CMake 目标）
///
/// 读黄金参考文件（由 Python 侧 lab/simulation/research/build_sentiment_index.py
/// 的 pls_nipals 生成），跑 C++ 的 pls::nipals 并逐项比对。
///
/// 编译（MSVC）：
///   cl /EHsc /std:c++17 /I include /I third_party/include ^
///      test\pls_selftest.cpp src\Algorithms\pls.cpp /Fe:pls_selftest.exe
/// 编译（gcc/clang）：
///   g++ -std=c++17 -I include -I third_party/include -DEIGEN_DONT_ALIGN \
///       -DEIGEN_MALLOC_ALREADY_ALIGNED=0 test/pls_selftest.cpp src/Algorithms/pls.cpp -o pls_selftest
/// 运行：
///   pls_selftest service/test/reference/pls_nipals_golden.json

#include <cmath>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "Algorithms/pls.h"
#include "json.hpp"

namespace {

int g_failures = 0;

void checkVec(const std::string& label, const pls::Vec& got,
              const nlohmann::json& expected, double tol) {
    if (!expected.is_array() || static_cast<Eigen::Index>(expected.size()) != got.size()) {
        printf("  [FAIL] %-34s 维度不符 got=%d expected=%d\n", label.c_str(),
               static_cast<int>(got.size()),
               expected.is_array() ? static_cast<int>(expected.size()) : -1);
        ++g_failures;
        return;
    }
    double worst = 0.0;
    Eigen::Index worstIdx = -1;
    for (Eigen::Index i = 0; i < got.size(); ++i) {
        const double want = expected[static_cast<size_t>(i)].get<double>();
        const double diff = std::fabs(got(i) - want);
        if (diff > worst) {
            worst = diff;
            worstIdx = i;
        }
    }
    if (worst > tol) {
        printf("  [FAIL] %-34s 最大偏差 %.3e (idx=%d) 容差 %.1e\n", label.c_str(),
               worst, static_cast<int>(worstIdx), tol);
        ++g_failures;
    } else {
        printf("  [ok]   %-34s 最大偏差 %.3e\n", label.c_str(), worst);
    }
}

void checkScalar(const std::string& label, double got, double expected, double tol) {
    const double diff = std::fabs(got - expected);
    if (!std::isfinite(diff) || diff > tol) {
        printf("  [FAIL] %-34s got=%.17g expected=%.17g diff=%.3e\n", label.c_str(),
               got, expected, diff);
        ++g_failures;
    } else {
        printf("  [ok]   %-34s diff=%.3e\n", label.c_str(), diff);
    }
}

void checkInt(const std::string& label, int got, int expected) {
    if (got != expected) {
        printf("  [FAIL] %-34s got=%d expected=%d\n", label.c_str(), got, expected);
        ++g_failures;
    } else {
        printf("  [ok]   %-34s %d\n", label.c_str(), got);
    }
}

void checkBool(const std::string& label, bool got, bool expected) {
    if (got != expected) {
        printf("  [FAIL] %-34s got=%d expected=%d\n", label.c_str(),
               static_cast<int>(got), static_cast<int>(expected));
        ++g_failures;
    } else {
        printf("  [ok]   %-34s %d\n", label.c_str(), static_cast<int>(got));
    }
}

}  // namespace

int main(int argc, char* argv[]) {
    std::string path = "service/test/reference/pls_nipals_golden.json";
    if (argc >= 2) path = argv[1];

    std::ifstream ifs(path);
    if (!ifs.is_open()) {
        printf("打不开参考文件: %s\n", path.c_str());
        return 2;
    }
    nlohmann::json ref;
    try {
        ifs >> ref;
    } catch (const std::exception& e) {
        printf("参考文件解析失败: %s\n", e.what());
        return 2;
    }
    if (!ref.contains("X") || !ref.contains("Y") || !ref.contains("comps")) {
        printf("参考文件缺字段\n");
        return 2;
    }

    const auto& jx = ref["X"];
    const auto& jy = ref["Y"];
    const Eigen::Index n = static_cast<Eigen::Index>(jy.size());
    const Eigen::Index p = static_cast<Eigen::Index>(jx[0].size());
    pls::Mat X(n, p);
    pls::Vec Y(n);
    for (Eigen::Index i = 0; i < n; ++i) {
        Y(i) = jy[static_cast<size_t>(i)].get<double>();
        for (Eigen::Index j = 0; j < p; ++j) {
            X(i, j) = jx[static_cast<size_t>(i)][static_cast<size_t>(j)].get<double>();
        }
    }

    const pls::Result res = pls::nipals(X, Y, 2);
    if (res._components.size() != 2) {
        printf("成分数不对: %d\n", static_cast<int>(res._components.size()));
        return 1;
    }

    const auto& jc = ref["comps"];
    const double kTol = 1e-9;
    for (size_t ci = 0; ci < res._components.size(); ++ci) {
        const pls::Component& c = res._components[ci];
        const nlohmann::json& e = jc[ci];
        const std::string tag = "comp" + std::to_string(ci + 1) + ".";
        checkVec(tag + "w", c._w, e.at("w"), kTol);
        checkVec(tag + "p", c._p, e.at("p"), kTol);
        checkVec(tag + "t", c._t, e.at("t"), kTol);
        checkScalar(tag + "q", c._q, e.at("q").get<double>(), kTol);
        checkInt(tag + "iters", c._iters, e.at("iters").get<int>());
        checkBool(tag + "converged", c._converged, e.at("converged").get<bool>());
        checkBool(tag + "flipped", c._flipped, e.at("flipped").get<bool>());
        checkScalar(tag + "delta", c._delta, e.at("delta").get<double>(), 1e-12);
        checkScalar(tag + "corr_with_target", c._corr,
                    e.at("corr_with_target").get<double>(), kTol);
    }

    if (ref.contains("expl")) {
        const auto& je = ref["expl"];
        for (size_t ci = 0; ci < res._components.size() && ci < je.size(); ++ci) {
            const std::string tag = "expl" + std::to_string(ci + 1) + ".";
            checkScalar(tag + "expl_var_x", res._components[ci]._expl_var_x,
                        je[ci].at("expl_var_x").get<double>(), kTol);
            checkScalar(tag + "expl_var_y", res._components[ci]._expl_var_y,
                        je[ci].at("expl_var_y").get<double>(), kTol);
        }
    }

    printf("\n%s（失败 %d 项）\n", g_failures == 0 ? "PASS" : "FAIL", g_failures);
    return g_failures == 0 ? 0 : 1;
}
