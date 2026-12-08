#pragma once
#include "Bridge/exchange.h"
#include "Bridge/PositionEvent.h"
#include "Util/system.h"
#include <mutex>

// 股票模拟持仓信息
// 统一使用 system.h 中的 Position（含两融字段），此处仅保留别名以兼容既有调用点。
using StockPosition = Position;

// 交易费用明细（Buy/Sell 返回给调用方，由调用方扣资金）
struct TradeFees {
    double commission = 0.0;   // 佣金
    double stampTax = 0.0;     // 印花税（仅卖出）
    double total() const { return commission + stampTax; }
};

/**
 * @brief 股票持仓管理器（纯持仓管理，不管理资金）
 *
 * 设计目标：
 * 1. 单一职责：只负责持仓增减、成本计算、T+1 控制
 * 2. 可复用：回测/实盘仿真/TickFlowBridge 共用同一逻辑
 * 3. 资金由外部管理：Buy/Sell 返回费用明细，调用方负责扣/加资金
 */
class StockPositionManager {
public:
    StockPositionManager();
    ~StockPositionManager() = default;

    // === 持仓操作 ===

    /// @brief 买入（增加多头持仓；有空仓时为买券还券，返回费用明细）
    TradeFees Buy(symbol_t symbol, int64_t qty, double price);

    /// @brief 卖出（平多 / 开空，返回费用明细和实际卖出数量）
    struct SellResult {
        TradeFees fees;
        int64_t actualQty = 0;  // 实际卖出数量（可能因 T+1 或持仓不足而减少）
        double proceeds = 0.0;  // 净收入 = amount - fees
        bool isShortOpen = false;  // true = 本次卖出开出了空仓（融券卖出）
    };
    ///
    /// allowShort=false（默认）时，无多仓的卖出直接拒绝 —— 保持既有"只做多"行为，
    /// RealTimeSimulation / TickFlowBridge 两个调用方不受影响。
    /// allowShort=true 且当前无多仓时，本次卖出开出负仓（融券卖出）。
    SellResult Sell(symbol_t symbol, int64_t qty, double price, bool allowShort = false);

    /// @brief 调整持仓（通用：delta > 0 买入，delta < 0 卖出）
    /// @param filledDelta 输出实际成交的 delta（正=买入，负=卖出）。
    ///        被拒（无仓且 allowShort=false）、受 T+1 限制或持仓不足时都会与入参不同，
    ///        调用方必须用它而不是入参 delta 做资金记账，否则未成交的委托也会动现金。
    TradeFees AdjustPosition(symbol_t symbol, int64_t delta, double price,
                            bool allowShort = false, int64_t* filledDelta = nullptr);

    /// @brief 应用持仓事件（分红/送股等被动事件，不走 Buy/Sell 路径）
    /// 不产生佣金/印花税，不触发 T+1
    /// @return 实际效果（调用方负责现金变动）
    PositionEffect ApplyEvent(symbol_t symbol, const IPositionEvent& event, double currentPrice);

    // === 查询 ===

    /// @brief 获取某标的持仓数量
    int64_t GetPosition(symbol_t symbol) const;

    /// @brief 设置持仓数量（直接覆盖，回测初始化用）
    void SetPosition(symbol_t symbol, int64_t qty);

    /// @brief 获取某标的持仓成本（均价）
    double GetPositionCost(symbol_t symbol) const;

    /// @brief 获取账户资产（仅持仓信息，不含资金）
    AccountAsset GetAsset() const;

    /// @brief 获取所有持仓
    bool GetPosition(AccountPosition& pos) const;

    // === 配置 ===

    /// @brief 设置佣金费率（默认 0.0003）
    void SetCommission(double rate) { _commissionRate = rate; }

    /// @brief 设置印花税率（默认 0.001，仅卖出收取）
    void SetStampTax(double rate) { _stampTaxRate = rate; }

    /// @brief 设置单笔最低佣金（元，默认 0 = 不设下限）
    void SetMinCommission(double fee) { _minCommission = fee; }

    /// @brief 重置（用于策略重启）
    void Reset();

    /// @brief 每日开盘前调用，重置当日买入记录（T+1 控制用）
    void OnDayChange();

private:
    /// @brief 计算交易费用（佣金 + 印花税）
    TradeFees CalcFees(double amount, bool isSell) const;

    mutable std::mutex _mutex;
    Map<symbol_t, position_t> _positions;
    double _commissionRate;  // 佣金费率
    double _stampTaxRate;    // 印花税率（仅卖出）
    double _minCommission = 0.0;  // 单笔最低佣金（元）

    // T+1 控制：当日买入不能当日卖出
    Map<symbol_t, int64_t> _todayBuyQty;  // 当日买入数量
};
