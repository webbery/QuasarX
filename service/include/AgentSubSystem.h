#pragma once
#include "KBarBuilder.h"
#include "MarketTiming.h"
#include "StrategyNode.h"
#include "Nodes/ProtectionNode.h"
#include "Nodes/ExecuteNode.h"
#include "Strategy.h"
#include "Util/datetime.h"
#include "Util/perf.h"
#include "Util/TradingCost.h"
#include "Bridge/StrategyCapital.h"
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>

// ── 策略图性能剖析宏 ──
//
// 剖析代码必须在 Release 下也能存活，否则跑 Release 回测时既没有节点级耗时，
// 也没有 DataContext 的原语统计 —— 什么都测不出来。
//
// 由 CMake 的 ENABLE_PERF_CPP 打开时一并定义 ENABLE_GRAPH_PERF=1（见 CMakeLists）：
//   未定义 ENABLE_GRAPH_PERF → 展开为空，Release 下零开销且不占内存
//   定义了 ENABLE_GRAPH_PERF → 保留插桩代码，回测时自动采集并输出 [Perf] 报告
//
// 两者绑在一起的原因：硬件计数器（HAVE_PERF_CPP）只在剖析档有意义，
// 而单独留墙钟插桩的收益有限，没必要再拆一个开关。
// 注意运行时仍会降级：计数器打不开（paranoid 过高）时只输出墙钟部分。
//
// Debug 档（_DEBUG）永远保留剖析代码，方便本地对照。
#if defined(_DEBUG) || defined(ENABLE_GRAPH_PERF)
    #define GRAPH_PERF(...) __VA_ARGS__
#else
    #define GRAPH_PERF(...)
#endif

class Server;
class RiskSubSystem;
class ExchangeManager;
enum class StatisticIndicator: char;
enum class OrderType: char;

class FlowSubsystem  {
    struct StrategyFlowInfo;
public:
    FlowSubsystem(Server* handle);
    ~FlowSubsystem();

    void Release();
    
    bool LoadFlow(const String& strategy, const List<QNode*>& topo_flow);
    void ClearFlow(const String& strategy);
    void OptimizeGraph(const String& strategy);

    void Start();
    void Stop(const String& strategy);

    /**
     * @brief 启动回测（多线程版本）
     * @param strategy 策略名称
     * @param symbols 标的列表
     * @param initialCapital 初始资金
     */
    run_id_t Start(const String& strategy, const Set<symbol_t>& symbols, double initialCapital = 100000.0);

    /**
     * @brief 启动已创建上下文的回测工作线程（多 Exchange 协调版本）
     * @param strategy 策略名称
     * @param runId 已分配的回测运行 ID
     * @param exchangeMgr Exchange 协调器
     */
    void StartBacktestWithExchangeMgr(const String& strategy, run_id_t runId, ExchangeManager* exchangeMgr);

    /**
     * @brief 设置策略为影子模式（在 LoadFlow 之前调用）
     * @note 不调用此方法时，策略默认跟随全局模式
     */
    void SetShadowMode(const String& strategy);

    void SetStrategyCapital(const String& strategy, double capital);

    /**
     * @brief 设置策略的两融配置（保证金比例、融资利率、融券费率等）
     *
     * 来源：策略 JSON 的 "margin" 段。日终邮件的"两融信用"区块按这份配置算。
     */
    void SetStrategyMarginConfig(const String& strategy, const MarginConfig& config);

    /**
     * @brief 读取策略的两融配置
     * @return 配置；策略不存在或未配置时返回默认配置
     */
    MarginConfig GetStrategyMarginConfig(const String& strategy) const;

    /// @brief 实盘每日计提两融持有成本（融券费 + 融资利息），并从账本可用资金扣除
    MarginHoldingCost AccrueLiveMarginHoldingCost(const String& strategy,
                                                   const Map<symbol_t, double>& closePrices,
                                                   const MarginConfig& marginCfg,
                                                   time_t curDay);

    /**
     * @brief 设置策略的费率档案（佣金/印花税/滑点…）
     *
     * 来源：策略 execution 节点的 commission / stampDuty / minFee / slippage 参数。
     * 日终邮件的"预估摩擦成本"与决策集里的 CostQuote 都按这份档案算，
     * 不再各自持有一份费率。
     */
    void SetStrategyCostProfile(const String& strategy, const CostProfile& profile);

    /**
     * @brief 读取策略的费率档案
     * @return 档案；策略不存在或未配置费率时返回未配置（known=false）的空档案
     */
    CostProfile GetStrategyCostProfile(const String& strategy) const;

    void SetStrategyTradeMode(const String& strategy, TradeMode mode);
    TradeMode GetStrategyTradeMode(const String& strategy) const;

    /**
     * @brief 启动实盘策略（K-bar 聚合驱动）
     */
    run_id_t StartRealtime(const String& strategy, const Set<symbol_t>& symbols, double initialCapital = 100000.0);

    /**
     * @brief 从策略图中获取需要的数据源集合
     */
    Set<contract_type> GetRequiredSources(const String& strategy) const;

    /**
     * @brief 检查策略图中是否存在 Manual 类型的 ExecuteNode（日终决策型策略）
     * @return true 表示该策略是日终策略（含 ExecuteType::Manual 的 ExecuteNode）
     */
    bool HasManualExecuteNode(const String& strategy) const;

    /**
     * @brief 获取策略图首个 ExecuteNode 的执行类型
     * @return ExecuteType 枚举值；若策略无 ExecuteNode，返回 ExecuteType::Shadow 作为默认值
     */
    ExecuteType GetExecType(const String& strategy) const;

    /**
     * @brief 检查策略是否正在运行
     */
    bool IsRunning(const String& strategy) const;

    /**
     * @brief 获取所有已载入的策略名称
     */
    List<String> GetFlowNames() const;

    /**
     * @brief 获取策略的 epoch 计数（回测总周期数或实盘执行次数）
     */
    uint64_t GetEpochCount(const String& strategy) const;

    /**
     * @brief 获取策略最后一次成功执行的时间戳（Unix time_t）
     */
    time_t GetLastHeartbeat(const String& strategy) const;

    /**
     * @brief 获取策略最后一次成功 evoke 的时间戳（Unix time_t）
     */
    time_t GetLastEvoke(const String& strategy) const;

    /**
     * @brief 获取策略的佣金率
     *
     * 从费率档案派生（不再单独存一份费率，避免两处数值漂移）。
     * @return 佣金率；策略未配置费率时返回默认值 9e-05（万0.9）
     */
    double GetStrategyCommissionRate(const String& strategy) const;

    /**
     * @brief 计算回测指标和 MonteCarlo 模拟，结果写入 flow._collections 和 flow._mcPaths
     * 
     * @param strategy      策略名称（用于日志）
     * @param flow          策略流信息（输出指标会写入 flow._collections 和 flow._mcPaths）
     * @param btContext     回测上下文（提供组合价值快照和资产快照）
     * @param exchangeMgr   Exchange 管理器（用于查询交易模式）
     * 
     * @note 此函数会：
     *       1. 从 btContext 提取组合价值序列
     *       2. 计算传统统计指标（收益、夏普、回撤等）
     *       3. 运行 20,000 次 MonteCarlo 模拟（含压力测试）
     *       4. 多资产时计算协方差诊断
     *       5. 将结果写入 flow._collections 和 flow._mcPaths
     */
    void ComputeBacktestMetrics(
        const String& strategy,
        StrategyFlowInfo& flow,
        BacktestContext* btContext,
        ExchangeManager* exchangeMgr
    );

    // void Create(const String& strategy, SignalGeneratorType type, const nlohmann::json& params);

    void RegistCollection(const String& strategy, const Set<String>& );

    void ClearCollections(const String& strategy);

    const Map<StatisticIndicator, std::variant<float, List<float>>>& GetCollection(const String& strategy) const;
    
    Set<symbol_t> GetPools(const String& strategy);

    /**
     * @brief 获取回测每日收益数据（回测结束后调用）
     */
    struct BacktestDailyReturns {
        Vector<time_t> dates;
        Vector<double> returns;
    };

    /**
     * @brief 训练数据收集流（独立于正常回测，XGBoost 训练专用）
     *
     * 流程：
     * 1. 在交易所创建临时 BacktestContext
     * 2. 启动 worker 线程，用上游子图驱动回测循环
     * 3. 回测结束后从 DataContext 收集所有 Vector<double> 输出
     * 4. 清理 BacktestContext，结果通过 outCollected 返回
     *
     * @param strategy 策略名称（用于日志）
     * @param upstreamGraph 上游子图节点列表（已拓扑排序）
     * @param requiredSources 需要启动的 Exchange 数据源
     * @param symbols 回测标的列表
     * @param initialCapital 初始资金
     * @param outCollected 输出：收集到的节点输出（变量名 → 时间序列）
     * @param outDates 输出：日期序列（与 outCollected 的时间索引对应）
     * @return 是否成功
     */
    bool RunTrainingCollect(
        const String& strategy,
        const List<QNode*>& upstreamGraph,
        const Set<contract_type>& requiredSources,
        const Set<symbol_t>& symbols,
        double initialCapital,
        Map<String, Vector<double>>& outCollected,
        Vector<String>& outDates,
        std::function<void(uint64_t epoch, uint64_t totalBars)> onProgress = nullptr,
        const String& startDate = String(),
        const String& endDate = String()
    );
    BacktestDailyReturns GetBacktestDailyReturns(const String& strategy) const;

    /**
     * @brief 获取 ProtectionNode 的风控触发事件记录（回测结束后供 summary 使用）
     */
    Vector<ProtectionNode::ProtectionEvent> GetProtectionEvents(const String& strategy) const;

    /**
     * @brief 蒙特卡洛模拟路径数据（供前端可视化）
     */
    struct McPathDetail {
        double total_return = 0;
        double max_drawdown = 0;
        double win_rate = 0;
        int longest_win_streak = 0;
        int longest_loss_streak = 0;
        size_t max_dd_bar_index = 0;
        double vol_ratio = 1.0;
        Vector<double> equity_curve;
    };

    struct BacktestMcPaths {
        Vector<McPathDetail> worst_paths;
        Vector<McPathDetail> best_paths;
        McPathDetail median_path;
        McPathDetail p10_path;
        McPathDetail p90_path;
    };

    BacktestMcPaths GetBacktestMcPaths(const String& strategy) const;

    String GetLastError(const String& strategy) const {
        auto it = _flows.find(strategy);
        if (it == _flows.end()) return "";
        return it->second._lastError;
    }

/**
     * @brief 日级策略执行（收盘后调用，异步模式）
     *
     * 内部启动线程执行策略图到最新数据，完成后通过回调通知。
     * 方案A：完整回测到最新 bar。
     *
     * @param strategy 策略名称
     * @param symbols 标的列表
     * @param onComplete 完成回调，参数为本次运行的决策集合
     */
    // simDate: 日终回放截止日期（"YYYY-MM-DD"，空 = 不截断，保持原有全窗口行为）。
    // 逐日模拟（POST /strategy/simulate/bar）必须传入推送当天，使回放窗口截止到
    // 当天，决策针对当天而非数据窗最后一根 bar。
    //
    // forceReload: 强制从 DB 重载行情缓存（回测路径）。日终回放必须为 true：
    // 缓存只在首次 Login 填充，否则新写入的 bar 进不了回放窗口。
    //
    // 回调参数是 DecisionSet 而非裸 JSON：一次运行 = 一个产物，
    // 下游（日报 / 持仓快照）从同一份产物读，不再各自重新解析一份 JSON。
    void StartDaily(const String& strategy, const Set<symbol_t>& symbols,
                    std::function<void(const DecisionSet&)> onComplete,
                    const String& simDate = String(),
                    bool forceReload = false);

private:

    /**
     * @brief 启动回测（内部方法，仅回测模式调用）
     */
    run_id_t StartBacktest(const String& strategy, const Set<symbol_t>& symbols, double initialCapital);

    // bool ImmediatelyBuy(const String& strategy, symbol_t symbol, double price, OrderType type);
    // bool ImmediatelySell(const String& strategy, symbol_t symbol, double price, OrderType type);

    // bool DailyBuy(const String& strategy, symbol_t symbol, const DataFeatures& features);
    // bool DailySell(const String& strategy, symbol_t symbol, const DataFeatures& features);

    // bool StrategySell(const String& strategyName, symbol_t symbol, const DataFeatures& features);
    bool IsNearClose(symbol_t symb);

    /**
     * @brief 执行策略图
     * @param hw 硬件计数器（可为 nullptr）。非空且已 open() 时，节点级硬件计数
     *            会被采集，用于判断瓶颈是访存受限还是分支受限。
     * @note 计数器必须由调用方在**本线程内**打开（perf_event_open 绑定线程）
     */
    bool RunGraph(const String& strategy, const StrategyFlowInfo& flow, DataContext& context,
                  PerfCppCounters* hw = nullptr);

    void RegistIndicator(const String& strategy);

    bool IsUseShareMemory(const StrategyFlowInfo& flow);

    /**
     * @brief 调用策略图中所有节点的 Done() 方法
     * @param strategy 策略名称（传递给节点的 Done 方法）
     * @param graph 策略图节点列表
     * @note 用于回测/实时模式结束时，确保 DebugNode 等节点输出数据
     */
    void NotifyNodesDone(const String& strategy, const List<QNode*>& graph);

    GRAPH_PERF(
    /**
     * @brief 重置策略图耗时剖析统计（回测循环开始前调用）
     */
    void ResetGraphPerf(StrategyFlowInfo& flow);

    /**
     * @brief 输出策略图耗时剖析日志，用于定位回测性能瓶颈
     * @param final true=回测结束的完整排名，false=运行中的 top 节点快照
     * @note 排名按节点累计耗时降序，并给出 graph vs data 推进的耗时对比
     */
    void LogGraphPerf(const String& strategy, const StrategyFlowInfo& flow, DataContext& context, bool final) const;
    )
    // RAII 守卫：确保 NotifyNodesDone 在 DataContext 析构前执行。
    // DataContext 是 worker 线程的栈局部变量，节点在 Prepare() 中缓存其裸指针。
    // 若 NotifyNodesDone 在 worker 退出后被调用（如 Stop()），指针已悬空 → 崩溃。
    // 将此 guard 放在 context 之后构造，利用栈 LIFO 保证 Done 在 context 存活时执行。
    struct DoneGuard {
        FlowSubsystem* _fs;
        String _strategy;
        List<QNode*>* _graph;
        bool _dismissed = false;

        DoneGuard(FlowSubsystem* fs, const String& s, List<QNode*>& g)
            : _fs(fs), _strategy(s), _graph(&g) {}
        ~DoneGuard() { if (!_dismissed) _fs->NotifyNodesDone(_strategy, *_graph); }
        void dismiss() { _dismissed = true; }

        DoneGuard(const DoneGuard&) = delete;
        DoneGuard& operator=(const DoneGuard&) = delete;
    };

    /**
     * @brief 设置策略级别的运行模式（在 LoadFlow 之前调用）
     */
    void SetStrategyRunningMode(const String& strategy, RuningType mode);

private:
    Server* _handle;

    struct StrategyFlowInfo {
        std::atomic_bool _running = false;
        std::thread* _worker = nullptr;
        // 日级执行线程（StartDaily，detach 线程的句柄），Stop/ClearFlow 时 join 避免悬空访问
        // unique_ptr + _flowMtx 保护并发访问（Stop/ClearFlow/StartDaily 在不同线程执行）
        std::mutex _flowMtx;
        std::unique_ptr<std::thread> _dailyWorker;

        // 策略级别的影子模式标志（默认 false，跟随全局模式）
        bool isShadowMode = false;

        Map<StatisticIndicator, std::variant<float, List<float>>> _collections;
        List<QNode*> _graph;
        // 策略配置资金（从策略 JSON "capital" 字段读取，供 StartDaily 实盘路径使用）
        double _capital = 0;
        // 策略两融配置（从策略 JSON "margin" 段读取，供 BuildDecisionSet 使用）
        MarginConfig _marginConfig;
        // 策略费率档案（从 execution 节点的 commission/stampDuty/minFee/slippage 读取）。
        // 佣金率由档案派生（commissionRate()），不再单独存一份，避免两处数值漂移。
        CostProfile _costProfile;
        TradeMode _tradeMode = TradeMode::Current;
        // 择时模块
        ITimingStrategy* _timing = nullptr;

        // 关联的回测运行 ID（多线程回测模式）
        uint16_t _backtestRunId = 0;

        // 每日收益率数据（回测结束后从 context 提取，供 BackTestHandler 使用）
        Vector<time_t> _returnDates;
        Vector<double> _dailyReturns;

        // 蒙特卡洛模拟路径数据（供前端可视化）
        BacktestMcPaths _mcPaths;

        // K-bar 聚合器（实盘模式）
        std::shared_ptr<KBarBuilder> _kbarBuilder;

        // 扩展字段：用于 GET /strategy 返回
        uint64_t _epochCount = 0;       // 总执行周期数
        time_t _lastHeartbeat = 0;      // 最后一次心跳的时间戳
        time_t _lastEvoke = 0;          // 最后一次成功执行的时间戳

        // 最近一次节点执行错误信息（RunGraph 中节点返回 Error 时设置）
        mutable String _lastError;

    GRAPH_PERF(
        // ── 策略图耗时剖析（仅用于回测性能瓶颈定位，不参与业务逻辑）──
        // 单个节点累计耗时；RunGraph 每次 Process 后累加
        struct NodePerfStat {
            String type;            // 节点类型名，如 "FunctionNode"
            uint64_t calls = 0;     // Process 调用次数
            double totalMs = 0;     // 累计耗时
            double maxMs = 0;       // 单次最大耗时（用于发现冷启动/初始化尖峰）
            // 硬件计数器累计（perf-cpp 可用时；不可用时全为 0）
            double hwCycles = 0;        // CPU 周期
            double hwInstructions = 0;  // 退休指令
            double hwCacheMisses = 0;   // 缓存失效
            double hwBranchMisses = 0;  // 分支预测失败
            double hwMaxCycles = 0;     // 单次最大周期数（发现尖峰）
        };
        struct PerfProfile {
            uint64_t epochs = 0;                // RunGraph 调用次数（≈回测 epoch 数）
            double graphMs = 0;                 // RunGraph 累计耗时（节点 + 图调度）
            double dataMs = 0;                  // 回测数据推进累计耗时（stepForward）
            // 硬件计数器：数据推进段（stepForward）的累计，与节点级分开统计
            double hwDataCycles = 0;
            double hwDataInstructions = 0;
            // 逐 epoch 采样（float：1 万 epoch 约 80KB），用于漂移与分位数分析
            Vector<float> epochGraphMs;
            Vector<float> epochDataMs;
            Map<uint32_t, NodePerfStat> nodes;  // key = 节点 id
        };
        // mutable：RunGraph 以 const 引用接收 flow，但需要就地累计耗时
        mutable PerfProfile _perf;
    )
    };

    Map<String, StrategyFlowInfo> _flows;
    Set<time_range> _stock_working_range;

    // 异步 join _dailyWorker：锁内 swap 转移所有权，detached monitor 线程完成 join + delete
    // 调用后 flow._dailyWorker 保证为 null，调用方可立即创建新线程或安全销毁 flow
    void joinDailyWorkerAsync(StrategyFlowInfo& flow, const String& strategy);
    // 同步 join _dailyWorker：阻塞直到 worker 线程结束，确保后续 delete 节点不会 UAF
    void joinDailyWorkerSync(StrategyFlowInfo& flow, const String& strategy);
};
