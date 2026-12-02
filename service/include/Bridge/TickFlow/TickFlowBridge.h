#pragma once
#include "Bridge/exchange.h"
#include "Bridge/SIM/StockPositionManager.h"
#include "Bridge/LedgerStore.h"
#include "Util/finance.h"
#include "httplib.h"
#include <atomic>
#include <mutex>
#include <thread>

class TickFlowBridge : public ExchangeInterface {
public:
    TickFlowBridge(Server* server);
    ~TickFlowBridge() override;

    // ExchangeInterface 接口
    const char* Name() override;
    bool Init(const ExchangeInfo& handle) override;
    void SetFilter(const QuoteFilter& filter) override;
    void AddSymbols(const Set<String>& symbols) override;
    void RemoveSymbols(const Set<String>& symbols) override;
    bool Release() override;

    // 登录/登出（空操作）
    bool Login(AccountType t = AccountType::MAIN) override { return true; }
    bool IsLogin() override { return _login_success; }
    void Logout(AccountType t = AccountType::MAIN) override {}

    // 资金/持仓（模拟）
    void setLedger(LedgerStore* ledger) { _ledger = ledger; }
    void setStrategyName(const String& name) { _strategyName = name; }
    double GetAvailableFunds(run_id_t run_id) override;
    AccountAsset GetAsset() override;
    bool GetPosition(AccountPosition& pos) override;

    // 订单（模拟成交）
    order_id AddOrder(run_id_t run_id, const symbol_t& symbol, OrderContext* order) override;
    void OnOrderReport(order_id id, const TradeReport& report) override;
    Boolean CancelOrder(order_id id, OrderContext* order) override { return true; }
    bool GetOrders(SecurityType type, OrderList& ol) override { return true; }
    bool GetOrder(const String& sysID, Order& ol) override { return false; }

    // 行情（自治调度，QueryQuotes/StopQuery 改为空操作）
    void QueryQuotes() override {}
    void StopQuery() override {}
    QuoteInfo GetQuote(symbol_t symbol) override;

    // 其他
    bool GetCommission(symbol_t symbol, List<Commission>& comms) override { return false; }
    Boolean HasPermission(symbol_t symbol) override { return true; }
    void Reset() override {}
    int GetStockLimitation(char type) override { return 0; }
    bool SetStockLimitation(char type, int limitation) override { return true; }
    void GetFee(FeeInfo& fee, symbol_t symbol) override {}

    // ============ 合约信息查询接口 ============
    bool GetAllStockSymbols(List<SymbolInfo>& symbols) override;
    bool GetAllFundSymbols(List<SymbolInfo>& symbols) override { return false; }
    bool GetAllOptionSymbols(List<SymbolInfo>& symbols) override { return false; }
    SymbolInfo GetSymbolInfo(const String& code) override;
    void RefreshSymbolList() override {}

    bool GetSymbolExchanges(List<Pair<String, ExchangeName>>& info) override { return false; }

private:
    // 自治调度线程（nanomsg socket 的 init/use/destroy 都在此线程）
    void workerLoop();

    // HTTP 请求
    void FetchQuotes();
    void ParseResponse(const String& response);

    // 标的列表获取
    bool FetchStockSymbolsFromExchange(const String& exchangeCode, List<SymbolInfo>& symbols);

    // 符号转换
    String SymbolToTickFlow(symbol_t s);
    symbol_t TickFlowToSymbol(const String& code);

    // 错误处理
    void HandleApiError(const String& reason);

    // 订单邮件通知（含流动性指标）
    void SendOrderEmail(symbol_t symbol, const TradeReport& report);

    // 构建 HTTP 客户端
    void InitHttpClient();

    // 发布行情到 ExchangeManager 的统一分发队列
    void PublishQuote(const QuoteInfo& quote);

    // 收盘数据写入 stock_1d（15:00 后的第一个 tick 触发）
    void WriteCloseDataToStock1d(const QuoteInfo& quote);

    // ── 收盘数据写入熔断 ──────────────────────────────────────
    // stock_1d 写不进去时（最典型：DuckDB 实例被 invalidated），日终策略永远等不到
    // MarkSymbolReady，会一路静默到收盘结束 —— 上层既不报错也不发通知。
    // 这里连续失败达到阈值就熔断：停止每 10 秒重试 33 个标的（否则日志会被
    // "Failed to write close data" 刷满），并主动发邮件告警，把故障暴露出来。
    void HandleCloseWriteFailure(const String& symbol);
    void HandleCloseWriteSuccess(const String& symbol);
    // 熔断中且未到探测时间 → 返回 true，调用方应直接跳过写入
    bool CloseWriteBreakerBlocking();
    void SendCloseWriteAlert(int failCount, const String& lastSymbol, bool recovered);

    // 后复权因子: 从 stock_1d 最新 bar 查 adj_close/close，更新 _adjFactorCache
    void refreshAdjFactor(symbol_t sym);
    // 读缓存因子（无缓存时返回 1.0）
    double getAdjFactor(symbol_t sym) const;
    // 缓存里是否已有该标的的复权因子
    bool hasAdjFactor(symbol_t sym) const;

    // 成交量口径标定：返回写入前的缩放系数（1 = 已是股，100 = 源是手），
    // 判定不清时返回 1 并打 WARN
    // 返回归一化后的成交量（股），不是倍数
    int64_t normalizeVolume(symbol_t sym, int64_t volume, double turnover, double close);

private:
    String _api_key;
    String _base_url;
    Vector<String> _universes;
    int _interval_ms;

    // 行情缓存
    ConcurrentMap<symbol_t, QuoteInfo> _quotes;

    // 符号映射表
    Map<symbol_t, String> _symbol_to_code;
    Map<String, symbol_t> _code_to_symbol;

    // 请求频率控制（worker 线程内使用）
    std::chrono::steady_clock::time_point _last_request;
    std::atomic<bool> _login_success;

    // HTTP 客户端
    std::unique_ptr<httplib::Client> _http_client;

    // 错误处理状态
    int _error_count;
    int _pause_phase;  // 0=正常, 1=暂停1min, 2=暂停5min, 3=永久暂停
    std::atomic<bool> _paused;
    std::chrono::steady_clock::time_point _pause_until;
    std::mutex _error_mutex;

    // 模拟持仓
    StockPositionManager _positionMgr;
    LedgerStore* _ledger = nullptr;
    String _strategyName;

    // Tick历史缓冲区（用于流动性计算）
    struct TickRecord {
        time_t time;
        double price;
        uint64_t volume;
    };
    static constexpr size_t LIQUIDITY_WINDOW = 60;  // 最近60个tick
    Map<symbol_t, std::deque<TickRecord>> _tickHistory;
    mutable std::mutex _tickHistoryMutex;

    // 自治调度线程
    std::thread* _workerThread = nullptr;
    std::atomic<bool> _stop = false;

    // _filter._symbols 读写锁（worker 线程读，主线程写）
    mutable std::mutex _filterMtx;

    // 批次偏移（worker 线程内使用，记录当前请求到哪一批）
    int _offset = 0;

    // 后复权因子缓存: symbol → adj_close/close（收盘落库后刷新，盘中用旧值近似）
    Map<symbol_t, double> _adjFactorCache;
    mutable std::mutex _adjFactorMtx;
    // 上次刷新复权因子缓存的日期（按天取整）：与今天不同即为跨日，需要重刷
    time_t _adjFactorRefreshDay = 0;

    // 成交量口径标定结果（按标的 + 按交易日缓存）
    struct VolumeScaleState {
        String _date;
        unsigned _scale : 7 = 1;      // 1 = 已是股，100 = 源是手
        bool _decided : 1 = false;    // 是否已判定出明确口径
        bool _warned : 1 = false;     // 判定不清时只告警一次
        unsigned _attempts : 3 = 0;   // 当日标定尝试次数（0~7）
    };
    Map<symbol_t, VolumeScaleState> _volumeScaleCache;
    mutable std::mutex _volumeScaleMtx;

    // ── 收盘数据写入熔断状态 ──────────────────────────────────
    // 阈值：连续这么多次写库失败即熔断。DuckDB 整体失效时一轮 5 个标的就会
    // 失败 5 次，两轮（~20s）就该触顶，再往下刷只是噪声。
    static constexpr int kCloseWriteFailThreshold = 10;
    // 熔断后每隔多久放行一次探测写入：库被修好（重启 service）后能自愈
    static constexpr int kCloseWriteProbeIntervalSec = 300;
    // 持续故障时的重复告警间隔，避免每小时一封变成骚扰
    static constexpr int kCloseWriteAlertIntervalSec = 3600;
    std::mutex _closeWriteMtx;
    int _closeWriteFailCount = 0;
    bool _closeWriteBreakerOpen = false;
    std::chrono::steady_clock::time_point _closeWriteNextProbe;
    time_t _closeWriteLastAlert = 0;
};
