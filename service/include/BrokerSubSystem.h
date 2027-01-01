#pragma once
#include "std_header.h"
#include "Bridge/exchange.h"
#include "Bridge/LedgerStore.h"
#include "Bridge/BrokerLedger.h"
#include "Bridge/StrategyCapital.h"
#include "Util/datetime.h"
#include "Util/system.h"
#include "Util/lmdb.h"
#include "json.hpp"
#include <cstdint>
#include <functional>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <condition_variable>
#include "Decision.h"
#include <boost/lockfree/queue.hpp>

// 账本文件名（位于 broker 的 db 目录下，即 <db_path>/ledger.json）
#define LEDGER_FILE_NAME "ledger.json"

// class Broker {
// public:
//   virtual ~Broker() {}

//   virtual int Buy(const String& strategy, symbol_t, const Order& order, TradeInfo& detail) = 0;

//   virtual int Sell(const String& strategy, symbol_t, const Order& order, TradeInfo& detail) = 0;

//   virtual double Put(symbol_t, const Order& order)  {return 0; }

//   virtual double Call(symbol_t, const Order& order) { return 0; }

//   // 行权
//   virtual int Exercise(symbol_t, const Order& order, TradeInfo& info) { return 0; }

//   virtual uint32_t Statistic(float confidence, int N, std::shared_ptr<DataGroup> group, nlohmann::json& indexes) = 0;

//   // 异步下单
//   virtual int64_t AddOrder(symbol_t, const Order& order, std::function<void(const TradeReport&)> cb) = 0;
//   // 查询订单
//   virtual bool QueryOrders(OrderList& ol) = 0;
//   virtual int QueryOrder(uint32_t orderID, Order& order) = 0;
//   virtual void CancelOrder(order_id id) = 0;
// };

enum class StatisticIndicator: char {
  VaR,
  ES,
  MaxDrawDown,
  AnualReturn,
  AnualSharp,
  Sharp,
  Calmar,
  Infomation,
  WinRate,
  NumTrades,
  Extreme,
  TotalReturn,
  AnnualVol,    // 年化波动率

  // Bootstrap 蒙特卡洛风险分析指标
  BootRuinProb50,       // 爆仓概率 (<50%)
  BootRuinProb30,       // 爆仓概率 (<30%)
  BootReturnP5,         // 收益率 5% 分位数
  BootReturnP50,        // 收益率中位数
  BootReturnP95,        // 收益率 95% 分位数
  BootMaxDDP50,         // 最大回撤中位数
  BootMaxDDP95,         // 最大回撤 95% 分位数
  BootMedianAnnualRet,  // 中位数年化收益
  BootTail1PctAvgDD,    // 最差 1% 平均回撤
  BootMethod,           // 0=Standard, 1=Block
  BootBlockSize,        // Block 大小
  BootAutocorrelation,  // 自相关系数
  BootNSimulations,     // 模拟次数
  // 压力测试（基础：波动率 × N）
  BootStressRuinProb50,
  BootStressRuinProb30,
  BootStressReturnP5,
  BootStressReturnP50,
  BootStressMaxDDP50,
  // 流动性压力测试（尾部收益率折扣）
  BootLiqStressRuinProb50,
  BootLiqStressReturnP5,
  BootLiqStressMaxDDP50,
  // 波动率聚集压力测试（更大 Block Size）
  BootVolClusterStressRuinProb50,
  BootVolClusterStressReturnP5,
  BootVolClusterStressMaxDDP50,
  R2,  // 样本外拟合能力 (组合价值对时间线性回归的 R²)
  // 协方差诊断
  CovConditionNumber,    // 条件数
  CovMinCorr,            // 最小相关系数
  CovMaxCorr,            // 最大相关系数
  CovPositiveDefinite,   // 是否正定 (0/1)
  CovObservations,       // 有效观测数
  CovNAzets,            // 资产数
  CovNearCollinear,      // |ρ| > 0.95 配对数
  DragCostToReturn,      // 拖累成本/收益比 = 总摩擦成本 / 总收益绝对值

  // CUSUM 变点检测指标
  CUSUMChangePoints,     // 变点次数
  CUSUMMaxDrift,         // 最大漂移量
  CUSUMLastChangeIndex,  // 最后变点索引（0 表示未触发）
  AdaptiveVaR,           // 自适应 VaR（95% 或 99%）
  EWMA_VaR,              // EWMA VaR（用于对比）

  // 凸性 VaR（两种口径必须分开存储，禁止跨序列比较）
  VaRConvexityPortfolio, // 组合口径：策略日收益 → 与 VaR/ES/EWMA_VaR 同源
  VaRConvexityAsset,     // 资产口径：标的日收益 → 与 CUSUM/峰度同源
  CUSUMDriftRatio,       // 当前归一化漂移 |S+-S-|/h（实时，0~1，资产口径）
  ExcessKurtosis,        // 超额峰度（驱动 α 自动推断，资产口径）
  AvgWinLossRatio,       // 平均盈亏比（前端策略类型推断用）

  // 回测有效性自检
  TradeCount,            // 成交笔数（OrderReport 累计，0 表示全程无成交）
  ZeroTrade,             // 零成交标记：1 = 零成交，风险指标为 0 属"无交易"而非"无风险"
  HoldingCostToReturn,   // 两融持有成本/收益比 = 总持有成本 / 总收益绝对值

  // 摩擦成本（交易时点：佣金 + 印花税 + 滑点）
  FrictionTotal,         // 摩擦成本合计
  FrictionCommission,    // 佣金合计
  FrictionStampDuty,     // 印花税合计
  FrictionSlippage,      // 滑点合计
  FrictionRatio,         // 摩擦成本 / 初始资金
  FrictionPerTrade,      // 摩擦成本 / 成交笔数
  HoldingCostTotal,      // 两融持有成本合计（融资利息 + 融券费）
  HoldingCostRatio,      // 两融持有成本 / 初始资金
};

class ICommission {
public:
  virtual double GetCommission(symbol_t symbol, int64_t size) = 0;
};

class StockCommission : public ICommission {
public:
  StockCommission();

  virtual double GetCommission(symbol_t symbol, int64_t size);

public:
  double _min = 5;
  double _fee = 0.00001345;
};

class FutureCommission : public ICommission {
public:
  virtual double GetCommission(symbol_t symbol, int64_t size) { return 0; }
};

class OptionCommission: public ICommission {
public:
  virtual double GetCommission(symbol_t symbol, int64_t size) { return 0; }
};

class IndexCommission: public ICommission {
public:
  virtual double GetCommission(symbol_t symbol, int64_t size) { return 0; }
};

using SymbolTrades = Map<symbol_t, List<Transaction>>;

// 每个 run_id 的私有数据，带锁保护
struct RunIdData {
    mutable std::mutex mtx;
    SymbolTrades trades;
};

class BrokerSubSystem {
public:
    using predictions_t = List<Pair<fixed_time_range, int>>;

    // 开启模拟则全部使用模拟
    BrokerSubSystem(Server* server, bool is_simulation);

    virtual ~BrokerSubSystem() { Release(); }

    bool Init(const nlohmann::json& config, const Map<ExchangeType, ExchangeInterface*>& brokers);

    void Release();
    
    // 账本访问
    LedgerStore* GetLedger() { return &_ledger; }
    const LedgerStore* GetLedger() const { return &_ledger; }

    // 策略资金访问
    StrategyCapital* GetStrategyCapital(const String& strategy);
    const StrategyCapital* GetStrategyCapital(const String& strategy) const;

    // 获取所有策略的总持仓（用于全局风控）
    AccountPosition GetAllStrategyPositions() const;

    // 创建或获取策略资金实例
    StrategyCapital* CreateStrategyCapital(const String& strategy, double allocated,
                                           const MarginConfig& marginConfig = MarginConfig{});

    // 初始化账本：读取本地账本文件；文件缺失时用成交流水与旧资金池文件重建一次。
    // 同时从 DecisionDB 播种决策 id 计数器（PRIMARY KEY 撞号会覆盖成交记录）
    void initLedger(double initialCapital, const String& ledgerPath);

    // 注册券商账本提供者。未注册时使用本地账本。
    void SetBrokerLedger(IBrokerLedger* ledger) { _brokerLedger = ledger; }

    // 显式持久化账本（用 _dbpath + "/" + LEDGER_FILE_NAME，与 Release() 保持一致）
    void PersistLedger();

    // 通知订单处理线程：订单状态有变化（成交回执到达）。
    // 成交回执由交易所线程回调，不经过订单队列，若不唤醒 broker 线程，
    // 已成交的订单要等下一次订单推送才会被记账，账本会滞后。
    void NotifyOrderUpdate() { _cv.notify_all(); }

    // 从本地账本文件重新载入内存账本（与 PersistLedger 对称）。
    // 磁盘上的 json 是内存账本的滞后快照：只有成交、手动回写、策略注册、进程退出
    // 才会落盘，reclaim/reclaim_all 只改内存。因此本接口是"回到最后一次快照"，
    // 不是"撤销最近一次内存改动"。仅供测试在运行期替换账本文件后生效。
    bool ReloadLedger();

    [[deprecated("使用异步版本 Buy(strategy, symbol, order, callback)")]]
    order_id Buy(const String& strategy, symbol_t symbol, const Order& order, TradeInfo& detail);

    [[deprecated("使用异步版本 Sell(strategy, symbol, order, callback)")]]
    order_id Sell(const String& strategy, symbol_t symbol, const Order& order, TradeInfo& detail);

    order_id Buy(run_id_t run_id, const String& strategy, symbol_t symbol, const Order& order, std::function<void (const TradeReport&)> cb);

    order_id Sell(run_id_t run_id, const String& strategy, symbol_t symbol, const Order& order, std::function<void (const TradeReport&)> cb);
    order_id Exercise(run_id_t run_id, const String& strategy, symbol_t symbol, const Order& order, std::function<void (const TradeReport&)> cb);

    int64_t AddOrder(run_id_t run_id, symbol_t, const Order& order, std::function<void(const TradeReport&)> cb);

    virtual bool QueryOrders(SecurityType type, OrderList& ol);
    virtual int QueryOrder(const String& sysID, Order& order);
    virtual void CancelOrder(order_id& id, symbol_t symbol, std::function<void (const TradeReport&)> cb);
    // 记录交易（从 OrderContext 中获取 backtest_run_id）
    void RecordTrade(const OrderContext& context);
    // 清除历史交易信息
    void CleanStrategyRecord();
    // 清除指定 run_id 的历史交易记录（防止多次回测累积）
    void ClearHistoryTrades(run_id_t run_id);
    // 持久化指定 run_id 的交易记录
    void PersistTrades(run_id_t run_id);

    // ─── 决策管理 ───
    // 添加决策记录（内存 + DuckDB 持久化），返回分配的 id
    // asOf：决策归属日（"YYYY-MM-DD"）。日终回放时是推送的模拟日；不传则用墙钟。
    //   decisions.timestamp 的日期部分就是 GET /trade/decisions?date= 的过滤条件，
    //   写墙钟会把 "2025-01-15" 的决策记成今天，按归属日查询永远为空。
    int AddDecision(const String& strategy, symbol_t symbol, DecisionAction action,
                    int64_t quantity, double price, int epoch,
                    const String& asOf = "");
    // 查询指定归属日的决策列表（date 格式 "YYYY-MM-DD"）
    Vector<DecisionRecord> GetDecisions(const String& date);
    // 查询最新归属日的一批决策（不指定日期时的默认口径）。
    // 决策按归属日（被回放的交易日）落库，与墙钟日期差一天是常态，
    // 按"今天"查会把上一交易日的待下单决策整批漏掉。
    // outDate 可选：回填实际使用的归属日（"YYYY-MM-DD"）。
    Vector<DecisionRecord> GetLatestDecisions(String* outDate = nullptr);
    // 把进程内已执行/已确认的状态合并进 DuckDB 查询结果
    Vector<DecisionRecord> MergeDecisionState(Vector<DecisionRecord> records);
    // 标记决策已执行
    bool MarkDecisionExecuted(int id, int64_t exec_qty, double exec_price);
    // 标记决策已确认（关闭，不执行）
    bool MarkDecisionClosed(int id);
    // 清除指定日期的决策记录（内存 + DuckDB），返回删除行数
    int ClearDecisions(const String& date);
    // 清除某策略的内存决策缓存（DuckDB 侧由 DecisionDB::deleteByStrategy 负责）
    // 策略被删除时必须调用，否则 _todayDecisions 里的残留会通过兜底查询
    // 重新暴露给 GET /trade/decisions，随后 PUT 关闭时报 404
    int PurgeStrategyDecisions(const String& strategy);
    // 回测直接模拟成交（取 QuoteDB 最新 close）
    TradeReport SimulateFill(symbol_t symbol, int64_t quantity, double price, TradeAction side);

    // ── 手动成交回报（OrderDesk → BrokerSubSystem 写入路径） ─────────
    // 用户在券商 App 实际成交后，OrderDesk 调此接口把成交结果回写到
    // service 的运行时状态（资金/持仓/决策记录/历史快照）。
    //
    // amount 口径（默认 B，与 manual_order_desk_design.md 一致）：
    //   BUY 净支出  = qty × price × (1 + commissionRate + slippageRate)
    //   SELL 净收入 = qty × price × (1 - commissionRate - slippageRate)
    //
    // 副作用：
    //   1) 账本 ApplyFill：现金、持仓、两融敞口
    //   2) DecisionDB::markExecuted(decisionId, qty, price) 关联今日决策
    //   3) DecisionDB::insertDailyPosition(...) UPSERT 持仓快照
    //   4) PersistLedger() 立即落盘
    //
    // returns: 写入是否成功
    bool RecordManualFill(const String& strategy,
                          symbol_t symbol,
                          DecisionAction action,
                          int64_t quantity,
                          double price,
                          int decisionId = -1,
                          double commissionRate = 9e-05,
                          double slippageRate = 0.0005);

    // 查询策略在某 symbol 上的累计持仓数量（FIFO 后）
    int64_t GetHoldingQuantity(const String& strategy, symbol_t symbol);

    // 注册统计指标
    void RegistIndicator(const String& strategy, StatisticIndicator indicator);
    void UnRegistIndicator(const String& strategy, StatisticIndicator indicator);
    void CleanAllIndicators(const String& strategy);
    const Set<StatisticIndicator> GetIndicatorsName(const String& strategy) const { return _indicators.at(strategy); }
    StringView GetIndicatorName(StatisticIndicator indicator);

    double GetProfitLoss();

    // 设置滑点
    void SetSlip(float val) { _slip = val; }
    // 
    void PredictWithDays(symbol_t symb, int N, int op);
    bool GetNextPrediction(symbol_t symb, fixed_time_range& tr, int& op);
    void DoneForecast(symbol_t symb, int operation);

    const predictions_t& QueryPredictionOfHistory(symbol_t symb);
    const Map<symbol_t, predictions_t>& QueryPredictionOfHistory() { return _predictions; }

    void DeletePrediction(symbol_t, int index);

    List<Transaction> GetHistoryTrades(run_id_t run_id, symbol_t);

    // 获取所有交易记录（用于持久化）
    std::shared_ptr<RunIdData> GetAllHistoryTrades(run_id_t run_id);

    // 交易查询结构
    struct TradeQueryResult {
        List<Transaction> trades;
        size_t totalCount = 0;
    };

    // 通用交易查询接口
    TradeQueryResult QueryTrades(symbol_t symbol,
                                const String& strategy = "",
                                time_t start = 0,
                                time_t end = 0,
                                size_t offset = 0,
                                size_t limit = 0);

    // 净值查询结果
    struct NavResult {
        Vector<time_t> dates;
        Vector<double> values;
    };

    // 根据交易记录动态计算净值曲线
    NavResult QueryNav(run_id_t runId, time_t start, time_t end);

    void ProcessOrderSuccess(const String& strategy, symbol_t symbol, const TradeReport& report);

private:
    order_id AddOrderBySide(run_id_t run_id, const String& strategy, symbol_t symbol, const Order& order, TradeInfo& detail, int side);
    order_id AddOrderBySide(run_id_t run_id, const String& strategy, symbol_t symbol, const Order& order, int side, std::function<void (const TradeReport&)> cb);

    order_id AddOrderAsync(run_id_t run_id, OrderContext* order);

private:
    void run();

    // 账本文件缺失时，用成交流水与旧资金池文件重建一次
    void _rebuildLedgerFromOrderLog(const String& ledgerPath);
    // 券商账本校验
    void _syncBrokerLedger(const String& strategy);
    // 按订单信用类型构造账本成交记录
    LedgerFill _makeLedgerFill(const String& strategy, symbol_t symbol, int64_t quantity,
                               double price, time_t when, CreditOrderType creditType);

    void flush(MDB_txn* txn, MDB_dbi dbi);

    MDB_dbi GetDBI(int portfolid_id, MDB_txn* txn);

    void InitHistory(MDB_txn* txn, MDB_dbi);
    void InitPrediction(MDB_txn* txn, MDB_dbi);

    nlohmann::json GetHistoryJson();
    nlohmann::json GetPrediction();

    nlohmann::json LoadJson(const String& name, MDB_txn* txn, MDB_dbi);
    void SaveJson(const String& name, MDB_txn* txn, MDB_dbi, const nlohmann::json& jsn);

    ICommission* GetCommision(symbol_t symbol);

private:
    Server* _server;
    bool _simulation;
    // 账户账本：资金 / 持仓 / 两融敞口的唯一权威副本
    LedgerStore _ledger;
    // 券商账本提供者，未注册时使用本地账本
    IBrokerLedger* _brokerLedger = nullptr;
    // 交易记录 - 双层索引：run_id -> symbol -> trades
    ConcurrentMap<run_id_t, std::shared_ptr<RunIdData>> _historyTrades;

    std::mutex _indMtx;
    Map<String, Set<StatisticIndicator>> _indicators;

    std::shared_mutex _predMtx;
    Map<symbol_t, predictions_t> _predictions;
    Map<symbol_t, Pair<fixed_time_range, int>> _symbolOperation;

    Map<int, MDB_dbi> _dbis;
    // 交易手续费（已剔除，费率在策略中配置）
    Map<symbol_t, Commission> _future;
    Map<symbol_t, ICommission*> _commissions;

    bool _update : 1;
    bool _exit : 1;
    float _slip;
    String _dbpath;
    String _modename;
    
    // 策略级资金实例（账本的只读投影）
    Map<String, std::unique_ptr<StrategyCapitalImpl>> _strategyCapitals;
    mutable std::mutex _capitalMutex;
    
    std::thread* _thread;
    std::mutex _mutex;
    std::condition_variable _cv;

    // 订单队列
    boost::lockfree::queue<OrderContext*> _order_queue;
    //
    static Map<ExchangeType, ExchangeInterface*> _exchanges;

    // 决策管理
    std::mutex _decisionMtx;
    Vector<DecisionRecord> _todayDecisions;
    std::atomic<int> _decisionIdCounter{0};

};