#include "Nodes/Portfolio/ReversalPolicy.h"

namespace portfolio {

ReversalMode parseReversalMode(const String& text, bool& ok) {
    ok = true;
    if (text == "two_bar") {
        return ReversalMode::TwoBar;
    }
    if (text == "same_bar") {
        return ReversalMode::SameBar;
    }
    ok = false;
    return ReversalMode::TwoBar;
}

ReversalPlan TwoBarReversal::resolve(int64_t curQty, int targetDir, int64_t openQty) const {
    if (targetDir == 0) {
        if (curQty > 0) return ReversalPlan::Make(TradeAction::SELL, curQty, false);
        if (curQty < 0) return ReversalPlan::Make(TradeAction::BUY, -curQty, false);
        return ReversalPlan::None();
    }

    if (targetDir > 0) {
        if (curQty < 0) return ReversalPlan::Make(TradeAction::BUY, -curQty, false);
        if (curQty == 0) return ReversalPlan::Make(TradeAction::BUY, openQty, true);
        return ReversalPlan::None();
    }

    if (curQty > 0) return ReversalPlan::Make(TradeAction::SELL, curQty, false);
    if (curQty == 0) return ReversalPlan::Make(TradeAction::SELL, openQty, true);
    return ReversalPlan::None();
}

}  // namespace portfolio
