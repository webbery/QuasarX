#include "Bridge/StrategyCapital.h"

void MarginHoldingCost::Add(const MarginHoldingCost& other) {
    _borrowedValue += other._borrowedValue;
    _lendingFee += other._lendingFee;
    _financingInterest += other._financingInterest;
    _total += other._total;
}

MarginHoldingCost EvaluateMarginHoldingCost(const MarginConfig& cfg,
                                            const Map<symbol_t, int64_t>& borrowedShares,
                                            const Map<symbol_t, double>& closePrices,
                                            double borrowedCash,
                                            double days) {
    MarginHoldingCost result;

    // 借券市值 = 在借股数 × 收盘价
    for (const auto& [symbol, shares] : borrowedShares) {
        if (shares <= 0) continue;
        auto it = closePrices.find(symbol);
        if (it == closePrices.end() || it->second <= 0.0) continue;
        result._borrowedValue += static_cast<double>(shares) * it->second;
    }

    result._lendingFee = cfg.securitiesLendingFee(result._borrowedValue, days);
    result._financingInterest = cfg.financingInterest(borrowedCash, days);
    result._total = result._lendingFee + result._financingInterest;
    return result;
}

MarginAccrualResult AccrueMarginHoldingCost(const MarginConfig& cfg,
                                            const StrategyCreditState& creditState,
                                            const Map<symbol_t, double>& closePrices,
                                            time_t curDay,
                                            time_t& lastAccrualDay) {
    MarginAccrualResult result;
    if (curDay <= 0) return result;

    // 首个计提日只登记基准日
    if (lastAccrualDay == 0) {
        lastAccrualDay = curDay;
        return result;
    }
    if (curDay <= lastAccrualDay) return result;

    result._days = MarginAccrualDays(lastAccrualDay, curDay);
    lastAccrualDay = curDay;

    // 计提基数：借券市值 = 在借股数 × 收盘价；融资利息基数 = 借入现金余额
    result._cost = EvaluateMarginHoldingCost(
        cfg, creditState._borrowedShares, closePrices, creditState._borrowedCash, result._days);
    return result;
}

CostProfile CostProfile::WithHoldingRates(double financingRate,
                                          double securitiesLendingRate) const {
    CostProfile profile = *this;
    profile._holdingFees.clear();

    if (financingRate > 0.0) {
        FeeItem financing;
        financing._kind = CostKind::Financing;
        financing._basis = CostBasis::BorrowedCash;
        financing._timing = CostTiming::PerDay;
        financing._rate = financingRate;
        profile._holdingFees.push_back(financing);
    }
    if (securitiesLendingRate > 0.0) {
        FeeItem lending;
        lending._kind = CostKind::SecuritiesLending;
        lending._basis = CostBasis::BorrowedValue;
        lending._timing = CostTiming::PerDay;
        lending._rate = securitiesLendingRate;
        profile._holdingFees.push_back(lending);
    }
    if (!profile._holdingFees.empty()) {
        profile._known = true;
    }
    return profile;
}
