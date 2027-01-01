#pragma once
#include "std_header.h"
#include "Bridge/exchange.h"
#include "Bridge/SIM/StockPositionManager.h"
#include "Bridge/LedgerStore.h"
#include "Bridge/StrategyCapital.h"  // MarginConfig
#include "Util/TradingCost.h"        // CostKind
#include "Metric/CUSUMDetector.h"
#include <boost/lockfree/queue.hpp>
#include <atomic>
#include <shared_mutex>

#define BACKTEST_INITIAL_CAPITAL    500000

/**
 * @brief 订单信息结构（前向声明）
 */
struct OrderInfo {
    size_t _id;
    OrderContext* _order;
};

/**
 * @brief 回测上下文 - 每个回测实例的私有状态
 *
 * 设计目标：
 * 1. 完全隔离：每个回测有自己的时间游标、资金、持仓
 * 2. 轻量级：不包含大数据，只保存状态索引
 * 3. 线程安全：无共享可变状态
 */
class BacktestContext {
public:
    BacktestContext(run_id_t run_id, const String& strategy_name);
    ~BacktestContext();

    // 禁止复制和移动
    BacktestContext(const BacktestContext&) = delete;
    BacktestContext& operator=(const BacktestContext&) = delete;

    // 时间游标 - 每个标的独立推进
    uint32_t getCurIndex(symbol_t symbol) const;
    void setCurIndex(symbol_t symbol, uint32_t index);
    uint32_t incrementCurIndex(symbol_t symbol);

    // 持仓跟踪（委托给 StockPositionManager）
    int64_t getPosition(symbol_t symbol) const;
    void setPosition(symbol_t symbol, int64_t qty);
    
    /// @brief 调整持仓（通用：delta > 0 买入，delta < 0 卖出）
    /// 成交时自动从账本扣/加资金
    ///
    /// credit：信用成交类型。
    ///   ShortSell —— 允许在无多仓时开出负仓（融券卖出）。只有显式的融券委托
    ///                能产生负仓，普通卖单在无持仓时仍被拒绝（保持既有只做多行为）。
    ///   MarginBuy —— 资金占用按保证金比例计，其余部分记为借入现金
    ///                （与 StrategyCapitalImpl::recordFill 的口径一致）。
    ///   CoverShort —— 买券还券，减少在借股数。
    /// @return 本次实际收取的费用明细（佣金 + 印花税）
    TradeFees adjustPosition(symbol_t symbol, int delta, double price,
                             CreditAction credit = CreditAction::None, double marginRatio = 1.0);

    // 资金管理（委托给账本）
    void setLedger(LedgerStore* ledger) { _ledger = ledger; }
    void setStrategyName(const String& name) { _strategyNameForCapital = name; }
    // 标记本上下文是否为该策略在账本中建立了注册。
    // true 时析构自动归还；由 InitStrategy/长生命周期策略持有的注册必须保持 false，
    // 否则一次回测结束会把策略的资金注册一起注销掉。
    void setCapitalReserved(bool reserved) { _capitalReserved = reserved; }
    double getCapital() const;
    double getAvailableFunds() const;
    void setCapital(double capital);  // 初始化策略资金

    // 报价缓存（当前 Bar 的数据）
    QuoteInfo* getQuote(symbol_t symbol);
    const QuoteInfo* getQuote(symbol_t symbol) const;
    void setQuote(symbol_t symbol, const QuoteInfo& quote);

    // 策略交易方式：Current=信号日收盘成交，NextTrade=T+1 成交
    TradeMode getTradeMode() const { return _tradeMode; }
    void setTradeMode(TradeMode mode) { _tradeMode = mode; }

    // 订单队列（每个标的独立）
    boost::lockfree::queue<OrderInfo>* getOrCreateOrderQueue(symbol_t symbol);
    boost::lockfree::queue<OrderInfo>* getOrderQueue(symbol_t symbol);

    // 订单报告
    void addOrderReport(size_t order_id, OrderContext* ctx);
    OrderContext* getOrderReport(size_t order_id);

    // 回测元数据
    run_id_t getRunId() const { return _runId; }
    const String& getStrategyName() const { return _strategy_name; }

    // 进度
    double getProgress() const;
    void setTotalBars(size_t bars) { _totalBars = bars; }
    size_t getTotalBars() const { return _totalBars; }

    // 完成状态
    bool isFinished() const { return _finished; }
    void setFinished(bool finished) { _finished = finished; }

    // 共同时间范围（多标的时间对齐）
    time_t getCommonStartTime() const { return _commonStartTime; }
    void setCommonStartTime(time_t t) { _commonStartTime = t; }
    time_t getCommonEndTime() const { return _commonEndTime; }
    void setCommonEndTime(time_t t) { _commonEndTime = t; }

    // 交易起点偏移：数据窗起点 → backtest.start 之间的 bar 数。
    // 作为 warmup 下限交给 FlowSubsystem（与推断 warmup 取 max），
    // 保证 Signal/Execution/Portfolio 不早于 backtest.start 执行。
    int getWarmupEpochsHint() const { return _warmupEpochsHint; }
    void setWarmupEpochsHint(int n) { _warmupEpochsHint = n; }

    // 跨日检测（T+0/T+1 控制用）
    time_t getLastTradeDay() const { return _lastTradeDay; }
    void setLastTradeDay(time_t day) { _lastTradeDay = day; }
    void onDayChange() { _positionMgr.OnDayChange(); }

    // === 持仓事件处理（分红/送股等被动事件）===

    /// @brief 设置标的的持仓事件列表（createBacktestContext 时调用）
    void setPositionEvents(symbol_t symbol, Vector<std::unique_ptr<IPositionEvent>> events) {
        _positionEvents[symbol] = std::move(events);
        _nextEventIdx[symbol] = 0;
    }

    /// @brief 处理到指定日期为止的所有待触发事件
    /// 在 stepForward 的跨日检测之后调用
    void processPositionEvents(time_t barDate, double currentPrice);

    // 涉及的所有标的
    void addSymbol(symbol_t symbol);
    const Set<symbol_t>& getSymbols() const {
        return _symbols;  // 返回副本，避免并发修改导致迭代器损坏
    }

    // === 每日收益率记录（SoA 布局，零锁，单线程调用）===
    // 预分配容量，避免反复 realloc
    void reserveDailySnapshots(size_t n) {
        _dates.reserve(n);
        _portfolioValues.reserve(n);
    }

    // 当前时间点的调整系数（stepForward 每轮计算并覆盖）
    // 计算方式：当前时间点 后复权价格 / 原始价格
    // 用途：持仓市值 = 数量 × 后复权价格 / 调整系数（归一化到原始价格体系）
    void setCurrentAdjRatio(symbol_t symbol, double ratio) noexcept { _currentAdjRatios[symbol] = ratio; }
    double getCurrentAdjRatio(symbol_t symbol) const noexcept {
        auto it = _currentAdjRatios.find(symbol);
        return (it != _currentAdjRatios.end()) ? it->second : 1.0;
    }

    // 完美转发 emplace，避免拷贝
    void recordDailySnapshot(time_t date, double portfolio_value) noexcept {
        _dates.emplace_back(date);
        _portfolioValues.emplace_back(portfolio_value);
    }

    // 只读访问（无锁，因为 stepForward 单线程调用）
    size_t dailySnapshotCount() const noexcept { return _dates.size(); }
    const Vector<time_t>& getDates() const noexcept { return _dates; }
    const Vector<double>& getPortfolioValues() const noexcept { return _portfolioValues; }

    // 直接 move 取出（BackTestHandler 收集结果时调用，此后不再访问）
    Vector<time_t> takeDates() noexcept { return std::move(_dates); }
    Vector<double> takePortfolioValues() noexcept { return std::move(_portfolioValues); }

    // 存储计算后的日收益率（AgentSubSystem 计算后存入，BackTestHandler 读取）
    void setDailyReturns(Vector<time_t> dates, Vector<double> returns) noexcept {
        _returnDates = std::move(dates);
        _dailyReturns = std::move(returns);
    }
    const Vector<time_t>& getReturnDates() const noexcept { return _returnDates; }
    const Vector<double>& getDailyReturns() const noexcept { return _dailyReturns; }
    Vector<time_t> takeReturnDates() noexcept { return std::move(_returnDates); }
    Vector<double> takeDailyReturns() noexcept { return std::move(_dailyReturns); }

    // === 多资产每日快照（按标的独立记录持仓市值）===
    void reserveDailyAssetSnapshots(size_t n) {
        _assetValues.reserve(n);
    }
    void recordDailyAssetSnapshot(time_t date, const Map<symbol_t, double>& asset_values) noexcept {
        _assetSnapshotDates.emplace_back(date);
        _assetValues.emplace_back(asset_values);
    }
    size_t assetSnapshotCount() const noexcept { return _assetSnapshotDates.size(); }
    const Vector<time_t>& getAssetSnapshotDates() const noexcept { return _assetSnapshotDates; }
    const Vector<Map<symbol_t, double>>& getAssetValues() const noexcept { return _assetValues; }

    // === 摩擦成本累计（按费用种类分项）===
    // 交易时点摩擦按 CostKind 分项累计：佣金 / 印花税 / 滑点。
    void addFrictionCost(CostKind kind, double amount) {
        if (amount == 0.0) return;
        std::lock_guard<std::mutex> lock(_frictionMtx);
        _frictionByKind[kind] += amount;
    }

    /// @brief 取某一类摩擦成本
    double getFrictionCost(CostKind kind) const {
        std::lock_guard<std::mutex> lock(_frictionMtx);
        auto it = _frictionByKind.find(kind);
        return it != _frictionByKind.end() ? it->second : 0.0;
    }

    Map<CostKind, double> getFrictionByKind() const {
        std::lock_guard<std::mutex> lock(_frictionMtx);
        return _frictionByKind;
    }

    double getTotalFrictionCost() const {
        std::lock_guard<std::mutex> lock(_frictionMtx);
        double sum = 0.0;
        for (const auto& [kind, amount] : _frictionByKind) sum += amount;
        return sum;
    }

    // === 持有期成本累计（融资利息 + 融券费）===
    void addHoldingCost(const MarginHoldingCost& cost) noexcept { _holdingCost.Add(cost); }
    double getTotalHoldingCost() const noexcept { return _holdingCost._total; }

    /// @brief 应用策略费率档案到成交费用（佣金/印花税/最低佣金）
    /// 回测费用改读策略 execution 节点配置，不再用持仓管理器内的固定费率。
    void applyCostProfile(double commissionRate, double stampDutyRate, double minCommission);

    /// @brief 按日计提两融持有成本（融券费 + 融资利息），并从账本可用资金扣除。
    ///
    /// 计提基数：
    ///   融券费   = 在借股数 × 当日收盘价（借券市值）
    ///   融资利息 = 借入现金余额
    /// 计提天数：与上次计提之间的实际日历天数（跨周末、长假自然摊薄）。
    ///
    /// @param closePrices 当日收盘价（按标的）
    /// @param marginCfg   策略两融配置（费率）
    /// @param curDay      当前交易日（已归一化到零点）
    /// @return 本次计提金额（未计提时为 0）
    double accrueMarginHoldingCost(const Map<symbol_t, double>& closePrices,
                                   const MarginConfig& marginCfg,
                                   time_t curDay);

    // === 两融信用状态 ===
    /// @brief 获取当前信用状态（融资余额、融券在借数量等）
    const StrategyCreditState& getCreditState() const noexcept { return _creditState; }
    /// @brief 设置信用状态（从账本恢复时调用）
    void setCreditState(const StrategyCreditState& state) noexcept { _creditState = state; }
    /// @brief 应用信用成交（融资买入/融券卖出/买入平空）
    void applyCreditFill(symbol_t symbol, CreditAction action, int64_t quantity,
                         double price, double marginRatio);

    // === CUSUM 变点检测 ===
    /// @brief 推送当日收益率到 CUSUM 检测器
    /// @param daily_return 当日组合收益率
    /// @return 是否检测到变点
    /// @note 前 min_obs 个数据用于校准 mu/sigma，之后用实际统计量更新 detector 配置
    bool updateCUSUM(double daily_return) noexcept {
        _cusum_returns.push_back(daily_return);

        // 收集足够数据后自适应校准：用实际收益率的 mu/sigma 替换默认值
        if (!_cusum_calibrated &&
            _cusum_returns.size() >= _cusum_detector.get_config()._min_obs) {
            double n = static_cast<double>(_cusum_returns.size());
            double mu = 0.0, sigma = 0.0;
            for (double r : _cusum_returns) mu += r;
            mu /= n;
            for (double r : _cusum_returns) {
                double d = r - mu;
                sigma += d * d;
            }
            // 样本标准差 (ddof=1)，与 Python np.std(ddof=1) 一致
            sigma = std::sqrt(sigma / (n - 1.0));
            if (sigma < 1e-10) sigma = 1e-10;  // 防止除零

            // 用实际统计量重置 detector 并重喂历史数据
            CUSUMConfig cfg = _cusum_detector.get_config();
            cfg._mu = mu;
            cfg._sigma = sigma;
            _cusum_detector.set_config(cfg);  // set_config 内部会 reset()
            CUSUMStepResult last_step{};
            for (double r : _cusum_returns) {
                last_step = _cusum_detector.update(r);
            }
            _cusum_calibrated = true;
            // 重喂已包含 current return，直接返回，避免二次处理
            return last_step._change_point;
        }

        return _cusum_detector.update(daily_return)._change_point;
    }

    const CUSUMDetector& getCUSUMDetector() const noexcept { return _cusum_detector; }
    const Vector<double>& getCUSUMReturns() const noexcept { return _cusum_returns; }

    // === 成交计数（零成交自检）===
    /// @brief 记一笔成交（由 HistorySimulationBase::OrderReport 调用，是回测唯一成交落点）
    /// @note 回测里"零成交"会让组合日收益恒为 0，进而使 VAR/ES/EWMA/自适应 VaR/凸性
    ///       全部为 0。这些 0 表示"没交易"而不是"没风险"，必须在指标层显式标记。
    void recordFill(size_t n = 1) noexcept { _fillCount.fetch_add(n, std::memory_order_relaxed); }
    size_t getFillCount() const noexcept { return _fillCount.load(std::memory_order_relaxed); }

private:
    run_id_t _runId;                    // 回测运行 ID
    String _strategy_name;              // 策略名称

    // 每个标的独立的时间游标
    Map<symbol_t, std::atomic<uint32_t>*> _curIndices;
    mutable std::mutex _indexMtx;

    // 持仓状态（由 StockPositionManager 统一管理）
    StockPositionManager _positionMgr;

    // 资金管理（委托给账本，不拥有）
    LedgerStore* _ledger = nullptr;
    String _strategyNameForCapital;  // 用于账本查询的策略名
    bool _capitalReserved = false;   // true：该策略的资金注册由本上下文建立，析构时归还
    double _initialCapital = 0.0;    // 策略初始资金（从账本分配）

    // 当前 Bar 的报价（每个线程私有，无需锁）
    Map<symbol_t, QuoteInfo> _quotes;
    mutable std::mutex _quoteMtx;

    // 策略交易方式（由策略 JSON 根路径 trade_mode 注入）
    TradeMode _tradeMode = TradeMode::Current;

    // 订单队列（每个标的独立）
    Map<symbol_t, boost::lockfree::queue<OrderInfo>*> _orderQueues;
    mutable std::mutex _orderQueueMtx;

    // 订单报告
    Map<size_t, OrderContext*> _orderReports;
    mutable std::mutex _orderReportMtx;

    // 进度跟踪
    std::atomic<size_t> _totalBars{0};
    std::atomic<bool> _finished{false};

    // 共同时间范围（多标的时间对齐）
    time_t _commonStartTime = 0;
    time_t _commonEndTime = 0;
    int _warmupEpochsHint = 0;   // 交易起点偏移（数据窗起点 → backtest.start 的 bar 数）

    // 上一个交易日（用于跨日检测）
    time_t _lastTradeDay = 0;

    // 涉及的标的列表
    Set<symbol_t> _symbols;

    // 每日收益率记录（SoA 布局，零锁，单线程调用）
    Vector<time_t> _dates;
    Vector<double> _portfolioValues;

    // 当前时间点调整系数（stepForward 每轮计算并覆盖）
    Map<symbol_t, double> _currentAdjRatios;

    // 计算后的日收益率（AgentSubSystem → BackTestHandler 传递）
    Vector<time_t> _returnDates;
    Vector<double> _dailyReturns;

    // 多资产每日快照（每个标的独立的持仓市值）
    Vector<time_t> _assetSnapshotDates;
    Vector<Map<symbol_t, double>> _assetValues;

    // 摩擦成本累计（按费用种类分项：佣金 / 印花税 / 滑点）
    Map<CostKind, double> _frictionByKind;
    mutable std::mutex _frictionMtx;

    // 持有期成本累计（融资利息 + 融券费）
    MarginHoldingCost _holdingCost;

    // 上次计提两融持有成本的交易日（日历日）
    time_t _lastAccrualDay = 0;

    // 两融信用状态（融资余额、融券在借数量等）
    StrategyCreditState _creditState;

    // === CUSUM 变点检测 ===
    CUSUMDetector _cusum_detector;
    Vector<double> _cusum_returns;      // 用于自适应校准的返回值缓存
    bool _cusum_calibrated = false;     // 是否已完成 mu/sigma 校准

    // === 成交计数 ===
    std::atomic<size_t> _fillCount{0};  // OrderReport 累计成交笔数（零成交自检用）

    // === 持仓事件（分红/送股等被动事件）===
    Map<symbol_t, Vector<std::unique_ptr<IPositionEvent>>> _positionEvents;
    Map<symbol_t, size_t> _nextEventIdx;  // 每个标的下一个待处理事件索引
};

