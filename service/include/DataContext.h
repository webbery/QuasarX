#pragma once
#include "std_header.h"
#include "Util/system.h"
#include "Util/perf.h"
#include "Nodes/ExecutionPlan.h"
#include "Bridge/exchange.h"
#include "Bridge/SIM/BacktestContext.h"
#include "RiskContext.h"

#include <chrono>
#include <stdexcept>
#include <unordered_map>

struct TradeReport;
class Server;
using crash_flow_t = List<Pair<symbol_t, TradeReport>>;

// 数据warmup期间的填充方式
enum class WarmupFillType: char {
    Skip,
    FillNan,    // 默认填充NAN
};

// 交易操作类型
enum class TradeAction: char {
    HOLD,
    BUY,
    SELL,
    EXEC,
};

// TradeAction 的字符串形式。决策动作只有这一套词汇，
// 日报 JSON / SSE / DuckDB 都从这里派生，不再各写各的。
inline const char* toString(TradeAction a) {
    switch (a) {
        case TradeAction::BUY:  return "BUY";
        case TradeAction::SELL: return "SELL";
        case TradeAction::EXEC: return "EXEC";
        case TradeAction::HOLD: break;
    }
    return "HOLD";
}

inline TradeAction parseTradeAction(const String& s) {
    if (s == "BUY")  return TradeAction::BUY;
    if (s == "SELL") return TradeAction::SELL;
    if (s == "EXEC") return TradeAction::EXEC;
    return TradeAction::HOLD;
}

enum class ExecuteType : char {
    ImmediatlyMarket,     // 立即执行(市价单)
    ImmediatlyLimit,      // 立即执行(限价单)
    VWAP,
    TWAP,
    Breakout,       // 突破入场
    LA,             // LiquidityAdaptive 流动性自适应
    MOC,
    Manual,               // 决策型：策略只产意图，不实际下单
    Shadow,               // 影子模式（未配置 type 时的默认值）
};

// 交易决策信号
class TradeSignal {
public:
    TradeSignal(symbol_t symbol, TradeAction act): _symbol(symbol), _action(act) {}

    virtual ~TradeSignal(){}

    // Symbol
    symbol_t GetSymbol() const { return _symbol; }

    // Action
    const TradeAction& GetAction() const { return _action; }
    void SetAction(TradeAction act) { _action = act; }

    unsigned char _flag = 0;  // 0=开仓, 1=平仓
    void SetFlag(unsigned char f) { _flag = f; }
    unsigned char GetFlag() const { return _flag; }

    // Quantity
    int GetQuantity() const { return _quantity; }
    void SetQuantity(int qty) { _quantity = qty; }

    // Price
    double GetPrice() const { return _price; }
    void SetPrice(double price) { _price = price; }

    // Executed
    void Consume() { _executed = true; }
    bool IsConsume() const { return _executed; }

    // Create time (system clock, only for realtime mode)
    std::chrono::system_clock::time_point GetCreateTime() const { return _create_time; }
    void SetCreateTime(std::chrono::system_clock::time_point t) { _create_time = t; }

    // Backtest time (bar time, only valid in backtest mode)
    time_t GetBacktestTime() const { return _backtestTime; }
    void SetBacktestTime(time_t t) { _backtestTime = t; }

    // 来源标识：区分 SignalNode 评估产生的信号 vs ExecuteNode 默认补的 HOLD
    void SetDefaultHold(bool v = true) { _isDefaultHold = v; }
    bool IsDefaultHold() const { return _isDefaultHold; }

    // 紧急平仓标记：ExecuteNode 遇到风控短路时产生的平仓腿会打上这个标，
    // 经 signal → ManualTiming 快照 → DecisionSet 一路带下来，
    // 是"这是强平、不是策略主动平仓"的唯一来源。
    void SetEmergencyClose(bool v = true) { _isEmergencyClose = v; }
    bool IsEmergencyClose() const { return _isEmergencyClose; }

    // 平仓成本价（持仓均价，原始价口径）；0 = 未知。
    // 紧急平仓的成本价由 ExecuteNode 在产生平仓腿时从持仓账本取，
    // 下游（ManualTiming / 邮件）不再自己摸账本。
    void SetCostPrice(double price) { _costPrice = price; }
    double GetCostPrice() const { return _costPrice; }

private:
    symbol_t _symbol;
    TradeAction _action;
    int _quantity = 0;           // 数量
    double _price = 0.0;         // 建议价格
    bool _executed: 1 = false;   // 是否已执行
    bool _isDefaultHold: 1 = false; // 是否 ExecuteNode 默认补的 HOLD（非 SignalNode 评估产生）
    bool _isEmergencyClose: 1 = false;  // 是否风控触发的紧急平仓
    double _costPrice = 0.0;     // 平仓成本价（持仓均价，原始价口径）
    std::chrono::system_clock::time_point _create_time;
    time_t _backtestTime = 0;    // 回测时间 (信号触发时的 Bar 时间)
};

// enum class SignalSource: char {
//     STRATEGY_DAILY,
//     STRATEGY_HOURLY,
//     STRATEGY_MINUTE,
//     MANUAL
// };

/**
    * @brief 获取 context_t 的实际类型名称
    * @param ctx 上下文数据
    * @return 类型名称字符串（如 "double", "vector<double>", "string" 等）
    */
String get_context_type_name(const context_t& ctx);

/**
    * @brief 格式化 context_t 的调试信息（类型 + 大小/值）
    * @param ctx 上下文数据
    * @return 格式化的调试信息字符串
    */
String format_context_info(const context_t& ctx);

class ITimingStrategy;
class DataContext;
class ISignalObserver {
public:
    virtual ~ISignalObserver(){}
    virtual void OnSignalConsume(const String& strategy, TradeSignal* , const DataContext &context) = 0;
    virtual void OnSignalAdded(TradeSignal* ) {};
    virtual void OnSignalExpired(TradeSignal*) {};
    virtual void RegistTimingStrategy(ITimingStrategy*) {};
    virtual void UnregistTimingStrategy(ITimingStrategy*) {};
};

// 数据上下文，用于管理节点间传输的数据
class DataContext {
public:
    DataContext(const String& strategy, Server* server);
    // 禁止复制和移动
    DataContext(const DataContext&) = delete;
    DataContext& operator=(const DataContext&) = delete;

    ~DataContext();

    // ── 性能剖析（回测排查用，默认关闭）──
    // DataContext 由策略 worker 线程独占访问（栈局部对象），计数无需原子操作。
    // 关闭时每个原语只多一次 bool 判断；开启时每次调用读两次 steady_clock（~25ns/次）。
    //
    // PerfCounter / PerfScope 已抽到 Util/perf.h 作为通用件（多阶段计算链路共用），
    // 这里保留别名，既有引用（如 AgentSubSystem.cpp）无需改动。
    using PerfCounter = ::PerfCounter;
    using PerfScope = ::PerfScope;

    struct PerfStat {
        bool enabled = false;
        PerfCounter get, set, add, exist;
        // get 未命中（key 不存在）次数。
        // 这些 miss 以前完全不可见：_outputs.at() 抛 std::out_of_range，
        // 控制流被异常打断，既不进 get 桶也不进 exist 桶。而 miss 在实时路径上
        // 是常态（partial bar epoch 访问尚未就绪的 key，见 AgentSubSystem.cpp
        // 对 out_of_range 的捕获），异常展开的成本比一次正常 get 高几个数量级。
        uint64_t getMiss = 0;
        // std::get<T> 类型不匹配次数（variant 装的是别的类型）
        uint64_t getBadType = 0;
        Map<String, uint64_t> missKeys;    // 未命中的 key → 次数
        Map<String, uint64_t> keyWrites;   // 写入的 key → 次数（set/add）
        uint64_t keys = 0;     // _outputs 的 key 数量（GetPerfStat 时刷新）
        uint64_t bytes = 0;    // _outputs 估算占用字节（key + 数值负载）

        uint64_t ops() const { return get.calls + set.calls + add.calls + exist.calls; }
        double totalMs() const { return get.totalMs + set.totalMs + add.totalMs + exist.totalMs; }

        /// 插桩自身累计开销（毫秒）—— 计时原语读时钟的成本
        double overheadMs() const {
            return get.overheadMs() + set.overheadMs() + add.overheadMs() + exist.overheadMs();
        }

        /// 扣掉插桩开销后的净耗时（毫秒）
        double netMs() const {
            double net = totalMs() - overheadMs();
            return net > 0 ? net : 0;
        }

        void reset() {
            get = {}; set = {}; add = {}; exist = {};
            getMiss = 0; getBadType = 0;
            missKeys.clear(); keyWrites.clear();
        }

        /// 记录一次未命中（key 不存在）
        void noteMiss(const String& name) { missKeys[name]++; }
        /// 记录一次写入（按 key 统计，用于定位"哪个序列在膨胀"）
        void noteWrite(const String& name) { keyWrites[name]++; }
    };

    void EnablePerfProfile(bool on) { _perf.enabled = on; }
    bool IsPerfProfileEnabled() const { return _perf.enabled; }
    void ResetPerfStat() { _perf.reset(); }
    /**
     * @brief 读取剖析结果；顺带刷新 _outputs 的 keys/bytes 规模快照
     * @note 只在快照输出时调用，遍历 _outputs 有一定成本，不要放在热路径
     */
    const PerfStat& GetPerfStat() {
        uint64_t bytes = 0;
        for (const auto& [key, value] : _outputs) {
            bytes += key.size() + sizeof(void*) * 2;  // key 字符串 + 容器节点开销
            bytes += ValueBytes(value);
        }
        _perf.keys = _outputs.size();
        _perf.bytes = bytes;
        return _perf;
    }

    /**
     * @brief 按占用字节排序的 top-N 序列
     *
     * 回测里的 O(n²) 症状几乎都来自"每 epoch append 的 Vector<double> 序列"：
     * 序列随 epoch 线性增长，扩容时的拷贝摊还 O(n)。只看总 bytes 看不出是哪个
     * key 在膨胀，这个列表直接回答。
     *
     * @note 遍历 _outputs 有成本，只在快照输出时调用
     */
    Vector<Pair<String, uint64_t>> TopKeysBySize(size_t n) const {
        Vector<Pair<String, uint64_t>> sized;
        sized.reserve(_outputs.size());
        for (const auto& [key, value] : _outputs) {
            sized.emplace_back(key, key.size() + sizeof(void*) * 2 + ValueBytes(value));
        }
        std::sort(sized.begin(), sized.end(),
                  [](const auto& a, const auto& b) { return a.second > b.second; });
        if (sized.size() > n) sized.resize(n);
        return sized;
    }

    // get 未命中 / 类型不匹配都单独计数，不让异常把控制流打断后无从归因。
    // 抛出的异常类型与原来 _outputs.at() 一致（std::out_of_range），
    // 调用方（如实时线程对 out_of_range 的捕获）行为不变。
    template<typename T>
    T& get(const String& name) {
        PerfScope scope(_perf.enabled, _perf.get);
        auto itr = _outputs.find(name);
        if (itr == _outputs.end()) {
            _perf.getMiss++;
            _perf.noteMiss(name);
            throw std::out_of_range("DataContext::get: unknown key: " + name);
        }
        if (T* p = std::get_if<T>(&itr->second)) {
            return *p;
        }
        _perf.getBadType++;
        throw std::bad_variant_access();
    }
    template<typename T>
    const T& get(const String& name) const {
        PerfScope scope(_perf.enabled, _perf.get);
        auto itr = _outputs.find(name);
        if (itr == _outputs.end()) {
            _perf.getMiss++;
            _perf.noteMiss(name);
            throw std::out_of_range("DataContext::get: unknown key: " + name);
        }
        if (const T* p = std::get_if<T>(&itr->second)) {
            return *p;
        }
        _perf.getBadType++;
        throw std::bad_variant_access();
    }

    context_t& get(const String& name) {
        PerfScope scope(_perf.enabled, _perf.get);
        auto itr = _outputs.find(name);
        if (itr == _outputs.end()) {
            _perf.getMiss++;
            _perf.noteMiss(name);
            throw std::out_of_range("DataContext::get: unknown key: " + name);
        }
        return itr->second;
    }

    // 两个重载并存，各管一类调用：
    //
    // 1) 转发引用 —— 不显式指定 T 的普通调用走这里。左值仍按拷贝赋值；右值
    //    （临时对象、std::move 的结果）直接 move 进 variant，省掉一次整段序列的
    //    拷贝。对 EMD 发布 nimf / energy_velocity 这类与回测等长的序列收益最明显，
    //    也让调用方既有的 std::move(...) 真正生效（此前被 const T& 静默退化成拷贝）。
    // 2) const T& —— 只在**显式指定 T** 且实参是左值/花括号初始化列表时可选，
    //    例如 context.set<Vector<double>>(k, {0.0}) / context.set<double>(k, global_signal)。
    //    T 被显式钉死成 Vector<double>/double 时转发重载会要求 rvalue 引用而无法绑定，
    //    所以这一版必须保留；显式指定 T 的调用也正是花括号初始化列表唯一可行的写法。
    template<typename T>
    void set(const String& name, T&& f) {
        PerfScope scope(_perf.enabled, _perf.set);
        if (_perf.enabled) _perf.noteWrite(name);
        _outputs[name] = std::forward<T>(f);
    }

    template<typename T>
    void set(const String& name, const T& f) {
        PerfScope scope(_perf.enabled, _perf.set);
        if (_perf.enabled) _perf.noteWrite(name);
        _outputs[name] = f;
    }

    void add(const String& name, context_t value);
    template<typename T>
    void add(const String& name, const T& value) {
        PerfScope scope(_perf.enabled, _perf.add);
        if (_perf.enabled) _perf.noteWrite(name);
        auto& item = _outputs[name];
        std::visit([&name, &value, this](auto&& v) {
            using CTX_T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<CTX_T, Vector<double>> && std::is_same_v<T, double>) {
                AppendEpochValue(name, v, std::move(value));
            }
            else {
                // 直接赋值而非调用 set()：避免同一操作被计入 add 与 set 两个桶
                _outputs[name] = value;
            }
            }, item);
    }

    bool exist(const String& name);

    void erase(const String& name);
    
    void SetEpoch(uint64_t epoch) {
        _epoch = epoch;
    }

    uint64_t GetEpoch() const {
        return _epoch;
    }

    // 日终决策锁定：仅最后一根 bar 产出 BUY/SELL；前置 epoch 用于节点 warmup，
    // 评估但不累积决策。回测路径每根都是决策（默认 true）。
    void SetDecisionBar(bool is) {
        _isDecisionBar = is;
    }
    bool IsDecisionBar() const {
        return _isDecisionBar;
    }

    // 策略执行类型（从ExecuteNode传递，供ProtectionNode判断邮件发送方式）
    void SetExecuteType(ExecuteType type) {
        _executeType = type;
    }
    ExecuteType GetExecuteType() const {
        return _executeType;
    }

    void SetTime(time_t t);
    const List<time_t>& GetTime() const;
    time_t Current();

    void EnableShareMemory(const String& name) {}

    const String& CurrentStrategy() const { return _strategy; }

    void AddSignal(TradeSignal* signal);

    void RegistSignalObserver(ISignalObserver*);

    void UnregisterObserver(ISignalObserver* observer);

    void ConsumeSignals();

    ExecutionPlan& GetExecutionPlan() {
        return _executionPlan;
    }

    RiskContext* GetRiskContext() {
        return &_risk_context;
    }

    // ============ 风控平仓冷却 ============

    // 登记某标的的冷却 bar 数（覆盖式写入）
    void SetRiskCooldown(symbol_t symbol, int bars) {
        _riskCooldown[symbol] = bars;
    }

    // 读取某标的剩余冷却 bar 数（不修改）
    int GetRiskCooldown(symbol_t symbol) const;

    // 冷却计数减 1（最小为 0）
    void ConsumeRiskCooldown(symbol_t symbol);

    double getAvailableCapital() const;

    void setInitialCapital(double capital);
    double getInitialCapital() const;
    // 策略资金管理（从资金池分配，同时用作收益率计算基准）
    void setCapital(double capital);
    double getCapital() const;
    void updateCapital(double delta);  // 成交时更新

    // QuoteInfo 存储和获取（用于影子模式）
    void SetQuote(symbol_t symbol, const QuoteInfo& quote);
    const QuoteInfo* GetQuote(symbol_t symbol) const;

    /**
     * @brief 取当前 Bar 的原始价（不复权）
     *
     * 读的是 QuoteInfo 缓存（回测 / 日终回放 / 实盘三条路径都会写入），
     * 不依赖 context 里的价格序列。口径说明见 raw_price()。
     */
    double GetRawPrice(symbol_t symbol) const;

    /**
     * @brief 取当前 Bar 的复权因子（复权价 / 原始价）
     *
     * 用于把原始价（如持仓成本）换算到复权口径；取不到时返回 1.0（等价于不复权）。
     */
    double GetAdjFactor(symbol_t symbol) const;

    // ============ 多线程回测支持 ============

    /**
     * @brief 设置关联的回测运行 ID
     */
    void setBacktestRunId(uint16_t runId) { _backtestRunId = runId; }

    /**
     * @brief 获取关联的回测运行 ID
     */
    uint16_t getBacktestRunId() const { return _backtestRunId; }

    /**
     * @brief 获取回测上下文（通过 server 查找）
     */
    BacktestContext* getBacktestContext();

    TradeSignal* getSignalBySymbol(symbol_t);

    /**
     * @brief 获取所有 signals（只读，用于 ExecuteNode 遍历检查）
     */
    const std::unordered_map<symbol_t, TradeSignal*>& getAllSignals() const { return _signals; }

    // ============ Warmup 管理 ============

    /**
     * @brief 设置预热期数（回测模式下 FunctionNode 需要预热的 epoch 数）
     */
    void SetWarmupEpochs(int epochs) { _warmupEpochs = epochs; }

    /**
     * @brief 获取预热期数
     */
    int GetWarmupEpochs() const { return _warmupEpochs; }

    /**
     * @brief 检查当前是否处于预热期
     */
    bool IsInWarmup() const { return _epoch <= (uint64_t)_warmupEpochs; }

    /**
     * @brief 获取排除 warmup 后的有效 epoch 计数
     *         warmup 期间返回 0
     */
    int GetEffectiveEpoch() const {
        if (_epoch <= (uint64_t)_warmupEpochs) return 0;
        return (int)(_epoch - _warmupEpochs);
    }

    // ============ 回测 Exchange 类型（策略初始化时设置，支持多个） ============

    void addExchangeType(ExchangeType type);
    const Set<ExchangeType>& getExchangeTypes() const { return _exchangeTypes; }

    // ============ 节点输出收集（XGBoost 训练用） ============

    /**
     * @brief 遍历 _outputs，将所有 Vector<double> 类型的值拷贝到 target
     */
    void CollectNumericOutputs(Map<String, Vector<double>>& target);

    ExecuteType GetExecuteType() { return _executeType; }
private:
    // 移除过期信号
    void cleanupExpiredSignals();


     // 标记信号为已执行
    bool markSignalExecuted(const std::string& signal_id);

    // context_t 数值负载的估算字节数（性能剖析用）
    static uint64_t ValueBytes(const context_t& value);

    /**
     * @brief 追加一个序列值，保证「每个 epoch 每个 key 至多一个值」
     *
     * 同一 epoch 内重复写入同一 key 时覆盖上一次的值，而不是再 append 一个：
     * 多输入节点图（如同时挂在 sz.800010 上的 1d / 1w 两个 input 节点）会让
     * 同一个序列被写两次，逐次 append 会让该列每个 epoch 增长多次，与
     * 「每 epoch 一行」的时间轴（DebugNode 导出、按长度判新数据）整体错位。
     */
    template<typename T>
    void AppendEpochValue(const String& name, Vector<T>& series, T value) {
        auto itr = _lastWriteEpoch.find(name);
        if (itr != _lastWriteEpoch.end() && itr->second == _epoch && !series.empty()) {
            series.back() = std::move(value);
            return;
        }
        series.emplace_back(std::move(value));
        _lastWriteEpoch[name] = _epoch;
    }

private:
    uint64_t _epoch = 0;
    const String _strategy;
    List<time_t> _times;

    // 各序列最后一次 append 所在的 epoch（配合 AppendEpochValue 做同 epoch 覆盖）
    std::unordered_map<String, uint64_t> _lastWriteEpoch;
    // _times 最后一次 append 所在的 epoch（多输入节点图里每个 input 节点都会
    // 调用 SetTime，时间轴同样只能每个 epoch 追加一次）
    uint64_t _lastTimeEpoch = 0;
    Server* _server;

    std::unordered_map<symbol_t, TradeSignal*> _signals;
    List<ISignalObserver*> _signalObservers;
    ExecutionPlan _executionPlan;

    // TODO: 节点的输出数据，待优化
    std::unordered_map<String, context_t> _outputs;

    // 当前 Bar 的 QuoteInfo（用于影子模式）
    Map<symbol_t, QuoteInfo> _quotes;

    // 风控上下文（独立于节点数据通道）
    RiskContext _risk_context;

    // 风控平仓后的冷却计数（跨 bar 保留，每根 bar 递减一次）
    Map<symbol_t, int> _riskCooldown;

    double _initialCapital = 0.0;
    // 策略级资金
    double _capital = 0.0;   // 从资金池分配的资金（同时用作收益率计算基准）

    // 关联的回测运行 ID（0 表示未关联）
    uint16_t _backtestRunId{0};

    // 预热期数（回测模式下 FunctionNode 需要预热的 epoch 数）
    int _warmupEpochs = 0;

    // 决策锁定标志（默认 true 兼容回测路径）
    bool _isDecisionBar = true;
    
    // 策略执行类型（从ExecuteNode传递）
    ExecuteType _executeType = ExecuteType::Shadow;

    // 策略初始化时设置的 Exchange 类型（支持股票+ETF 混合）
    Set<ExchangeType> _exchangeTypes;

    // 性能剖析统计（mutable：const get() 也要计时）
    mutable PerfStat _perf;
};
