#pragma once
#include "std_header.h"
#include "DataContext.h"
#include "json.hpp"

namespace portfolio {

/// 反手（目标方向与当前持仓相反）的处理方式
enum class ReversalMode : char {
    TwoBar,   ///< 拆两根 bar：本 bar 平仓，下一根 bar 开反向
    SameBar,  ///< 同 bar 净额反手（未实现，选中时初始化失败）
};

/// 配置字符串 → 枚举；无法识别时 ok 置 false
ReversalMode parseReversalMode(const String& text, bool& ok);

/// 本 bar 对该标的的委托；_valid=false 表示不动作
struct ReversalPlan {
    TradeAction _action   = TradeAction::HOLD;
    int64_t     _quantity = 0;   ///< 正数
    bool        _valid    : 1;   ///< 是否有委托
    bool        _isOpen   : 1;   ///< true=开仓(flag 0)，false=平仓(flag 1)

    ReversalPlan() : _valid(false), _isOpen(false) {}

    static ReversalPlan None() { return ReversalPlan{}; }

    static ReversalPlan Make(TradeAction action, int64_t qty, bool isOpen) {
        ReversalPlan plan;
        plan._action = action;
        plan._quantity = qty;
        plan._valid = true;
        plan._isOpen = isOpen;
        return plan;
    }
};

/// 反手策略基类：给定目标方向与当前持仓，产出本 bar 的委托
class ReversalPolicy {
public:
    virtual ~ReversalPolicy() = default;

    virtual const char*  name() const = 0;
    virtual ReversalMode mode() const = 0;

    /// @param curQty    当前持仓（正=多，负=空，0=空仓）
    /// @param targetDir 目标方向（-1 / 0 / +1）
    /// @param openQty   sizing 模型给出的开仓数量（正数）
    virtual ReversalPlan resolve(int64_t curQty, int targetDir, int64_t openQty) const = 0;
};

/// 反手拆两根 bar：本 bar 只平仓，下一根 bar 由目标方向开出反向仓
class TwoBarReversal : public ReversalPolicy {
public:
    const char*  name() const override { return "two_bar"; }
    ReversalMode mode() const override { return ReversalMode::TwoBar; }

    ReversalPlan resolve(int64_t curQty, int targetDir, int64_t openQty) const override;
};

}  // namespace portfolio
