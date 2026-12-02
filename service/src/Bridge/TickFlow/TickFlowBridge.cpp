#include "Bridge/TickFlow/TickFlowBridge.h"
#include "Bridge/SIM/BacktestContext.h"
#include "ExchangeManager.h"
#include "Util/QuoteDB.h"
#include "Util/data.h"
#include "Util/datetime.h"
#include "StrategySubSystem.h"
#include "Util/finance.h"
#include "Util/log.h"
#include "Util/string_algorithm.h"
#include "Util/system.h"
#include "json.hpp"
#include "server.h"
#include <algorithm>
#include <cctype>
#include <format>
#include "BrokerSubSystem.h"
#include <deque>
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
#include <openssl/x509.h>
#endif

#define TICKFLOW_URL    "https://api.tickflow.org"

namespace {
// 成交量口径判定容差：turnover/(volume*close) 的历史中位数记作 r_hist（≈ VWAP/收盘价）。
// 同口径时新值与 r_hist 相等，源是「手」时新值是 r_hist 的 100 倍。
// 两个候选口径相差 100 倍，25% 的容差足以区分，又不会被单日 VWAP 偏离带偏。
constexpr double kVolumeRatioTolerance = 0.25;
// 复权因子容差：最新 bar 的 adj/close 与近端中位数偏离超过此比例即判定最新 bar 复权价被写坏
constexpr double kAdjFactorTolerance = 0.20;
}   // namespace

TickFlowBridge::TickFlowBridge(Server* server)
    : ExchangeInterface(server),
      _base_url(TICKFLOW_URL),
      _universes{"CN_Equity_A"},
      _interval_ms(10000),
      _login_success(false),
      _error_count(0),
      _pause_phase(0),
      _paused(false),
      _workerThread(nullptr),
      _stop(false) {
}

TickFlowBridge::~TickFlowBridge() {
    _stop = true;
    if (_workerThread && _workerThread->joinable()) {
        _workerThread->join();
    }
    if (_workerThread) {
        delete _workerThread;
    }
    _workerThread = nullptr;
}

const char* TickFlowBridge::Name() {
    return TICKFLOW_QUOTE_API;
}

bool TickFlowBridge::Init(const ExchangeInfo& handle) {
    // API Key 拼接：_username 存前缀（如 "tk_"），_passwd 存 32 位主体
    // 完整 token 形如: tk_xxx
    _api_key = String(handle._username) + String(handle._passwd, 32);
    if (_api_key.empty()) {
        FATAL("TickFlow API key is empty, bridge disabled");
        return false;
    }

    _base_url = TICKFLOW_URL;
    _interval_ms = 10000;

    InitHttpClient();

    // 配置 A 股交易时段：9:30-11:30, 13:00-15:00
    // 使用 GetWorkingRange 获取交易所标准交易时间，再设置到 ExchangeInterface
    auto workingRanges = GetWorkingRange(MT_Shanghai);
    for (const auto& range : workingRanges) {
        // time_range 存储为秒数，需要解析回 hour/minute
        int startSec = range.Start();
        int endSec = range.End();
        char startH = startSec / 3600;
        char startM = (startSec % 3600) / 60;
        char endH = endSec / 3600;
        char endM = (endSec % 3600) / 60;
        SetWorkingRange(startH, endH, startM, endM);
    }
    // 扩展工作时段到 15:30，用于捕获盘后收盘数据（方案C：NextTick 触发）
    SetWorkingRange(15, 15, 0, 30);
    INFO("[TickFlow] Working hours configured: exchange hours + post-close 15:00-15:30");

    // 启动自治调度线程（nanomsg socket 的 init/use/destroy 都在此线程内）
    _workerThread = new std::thread(&TickFlowBridge::workerLoop, this);

    // 等待 worker 线程就绪（避免竞态：主线程在 RegisterExchange 中调用 GetAllStockSymbols 时 _login_success 尚未被设置）
    // workerLoop 开头会设置 _login_success = true，这里最多等 1s
    for (int i = 0; i < 200 && !_login_success; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (!_login_success) {
        WARN("TickFlowBridge worker thread failed to initialize after 1s timeout");
        return false;
    }

    INFO("TickFlowBridge initialized, api_key loaded, worker thread started");
    return true;
}

void TickFlowBridge::SetFilter(const QuoteFilter& filter) {
    std::lock_guard<std::mutex> lock(_filterMtx);
    _filter = filter;

    // 统一转为 TickFlow 格式（600000.SH），兼容内部格式输入（sh.600000）
    Set<String> converted;
    for (const auto& code : filter._symbols) {
        if (!code.empty() && std::isdigit(code[0])) {
            converted.insert(code);
        } else {
            symbol_t sym = to_symbol(code);
            if (!is_null(sym)) {
                String tf = SymbolToTickFlow(sym);
                converted.insert(tf);
                _symbol_to_code[sym] = tf;
                _code_to_symbol[tf] = sym;
            }
        }
    }
    _filter._symbols = std::move(converted);

    _interval_ms = 10000;
    INFO("SetFilter: {} symbols, interval={}ms", _filter._symbols.size(), _interval_ms);

    // 初始化后复权因子缓存
    for (const auto& code : _filter._symbols) {
        symbol_t sym = TickFlowToSymbol(code);
        if (!is_null(sym)) refreshAdjFactor(sym);
    }
}

void TickFlowBridge::AddSymbols(const Set<String>& symbols) {
    std::lock_guard<std::mutex> lock(_filterMtx);
    int added = 0;
    for (const auto& code : symbols) {
        // 输入为内部格式（sh.600000），转为 TickFlow 格式（600000.SH）存储
        String tfCode;
        symbol_t sym;
        if (!code.empty() && std::isdigit(code[0])) {
            tfCode = code;
            sym = TickFlowToSymbol(code);
        } else {
            sym = to_symbol(code);
            if (is_null(sym)) continue;
            tfCode = SymbolToTickFlow(sym);
        }
        if (_filter._symbols.insert(tfCode).second) {
            _symbol_to_code[sym] = tfCode;
            _code_to_symbol[tfCode] = sym;
            added++;
        }
    }
    if (added > 0) {
        INFO("AddSymbols: +{} symbols, total={}", added, _filter._symbols.size());
        for (const auto& code : symbols) {
            symbol_t sym = (!code.empty() && std::isdigit(code[0]))
                ? TickFlowToSymbol(code) : to_symbol(code);
            if (!is_null(sym) && _filter._symbols.count(SymbolToTickFlow(sym)))
                refreshAdjFactor(sym);
        }
    }
}

void TickFlowBridge::RemoveSymbols(const Set<String>& symbols) {
    std::lock_guard<std::mutex> lock(_filterMtx);
    int removed = 0;
    for (const auto& code : symbols) {
        // 输入可能为内部格式，转为 TickFlow 格式后再删除
        String tfCode = (!code.empty() && std::isdigit(code[0]))
            ? code : SymbolToTickFlow(to_symbol(code));
        if (_filter._symbols.erase(tfCode)) {
            removed++;
        }
    }
    if (removed > 0) {
        INFO("RemoveSymbols: -{} symbols, total={}", removed, _filter._symbols.size());
    }
}

// 从 stock_1d 最新 bar 查 adj_close/close 作为后复权因子，更新缓存
void TickFlowBridge::refreshAdjFactor(symbol_t sym) {
    auto& quoteDB = QuoteDB::instance();
    if (!quoteDB.isInitialized() || is_null(sym)) {
        WARN("[TickFlow] refreshAdjFactor: skipped (QuoteDB init={}, sym null={})",
             quoteDB.isInitialized(), is_null(sym));
        return;
    }

    RecentBars recent;
    if (!LoadRecentBars(sym, recent)) {
        WARN("[TickFlow] refreshAdjFactor: stock_1d has NO usable bar for {} (无数据或无复权价), "
             "factor stays at previous value",
             get_symbol(sym));
        return;
    }

    INFO("[TickFlow] refreshAdjFactor: {} latest bar: date={}, close={:.4f}, adj_close={:.4f}, "
         "open={:.4f}, adj_open={:.4f}, total_bars={}",
         get_symbol(sym), recent._lastDate, recent._lastClose, recent._lastAdjClose,
         recent._lastOpen, recent._lastAdjOpen, recent._samples);

    // 原始价污染探针：日线相邻两根 bar 的收盘价不可能跳 50% 以上
    // （A 股涨跌幅上限 ±10%/±20%，除权除息由复权因子处理，不改原始价）。
    // 出现这种跳变，几乎只有一个解释：close 列被写成了后复权价 ——
    // 历史上就发生过（不复权 CSV 缺失时用后复权价顶替，sh.600176 的
    // 2026-11-06 bar：27.45 → 429.40，×15.64），随后所有滚动特征失真。
    // 这里必须喊出来：脏数据静默流进日终回放，比直接失败更贵。
    if (recent._prevClose > 0 && recent._lastClose > 0) {
        const double ratio = recent._lastClose / recent._prevClose;
        if (ratio >= 1.5 || ratio <= 0.667) {
            WARN("[TickFlow] refreshAdjFactor: {} 原始价疑似被复权污染："
                 "prev_close({})={:.4f} → close({})={:.4f}，倍数={:.3f}。"
                 "若 close 列写入了后复权价，日终回放的所有滚动特征都会失真。"
                 "请检查该 bar 的不复权数据是否缺失。",
                 get_symbol(sym), recent._lastDate.substr(0, 10), recent._prevClose,
                 recent._lastDate.substr(0, 10), recent._lastClose, ratio);
        }
    }

    // 最新 bar 的复权因子与近端中位数偏离过大 → 最新 bar 的复权价与整段历史不是一个基准
    // （新 bar 用了别的口径的因子，整条复权序列会当场断开），改用近端中位数兜底
    double factor = recent._factorLast;
    if (recent._factorMedian > 0) {
        const double dev = recent._factorLast / recent._factorMedian - 1.0;
        if (std::abs(dev) > kAdjFactorTolerance) {
            WARN("[TickFlow] refreshAdjFactor: {} 最新 bar({}) 的复权因子 {:.6f} 与近端中位数 {:.6f} "
                 "偏离 {:+.2f}%，判定复权基准不一致，改用中位数",
                 get_symbol(sym), recent._lastDate.substr(0, 10),
                 recent._factorLast, recent._factorMedian, dev * 100.0);
            factor = recent._factorMedian;
        }
    }

    if (factor > 0) {
        std::lock_guard<std::mutex> lock(_adjFactorMtx);
        double old_factor = _adjFactorCache.count(sym) ? _adjFactorCache[sym] : -1.0;
        _adjFactorCache[sym] = factor;
        INFO("[TickFlow] refreshAdjFactor: {} factor={:.6f} (was {:.6f}, delta={:.6f})",
             get_symbol(sym), factor, old_factor, factor - old_factor);
    } else {
        WARN("[TickFlow] refreshAdjFactor: {} factor NOT updated", get_symbol(sym));
    }
}

// 成交量口径标定：TickFlow 的 snapshot volume 是「手」，库里（BaoStock）是「股」。
// 用 turnover/(volume*close) 这个无量纲比值与历史近端的同一比值对比来判定，不写死系数：
// 比值与历史一致 → 已经是股；比值是历史的 100 倍 → 源是手，写入前 ×100。
// 返回：**归一化后的成交量（股）**，不是倍数。调用方直接当 volume 用。
int64_t TickFlowBridge::normalizeVolume(symbol_t sym, int64_t volume,
                                        double turnover, double close) {
    // 无成交（停牌）/无成交额/无价格：无从标定，保持原值
    if (volume <= 0 || turnover <= 0 || close <= 0) {
        return volume;
    }

    const String today = ToString(DateOnly(Now()), "%Y-%m-%d");
    {
        std::lock_guard<std::mutex> lock(_volumeScaleMtx);
        auto it = _volumeScaleCache.find(sym);
        if (it != _volumeScaleCache.end() && it->second._date == today &&
            (it->second._decided || it->second._attempts >= 7)) {
            return volume * static_cast<int64_t>(it->second._scale);
        }
    }

    const double r_new = turnover / (static_cast<double>(volume) * close);
    RecentBars recent;
    const double r_hist = LoadRecentBars(sym, recent) ? recent._turnRatio : 0.0;

    unsigned scale = 1;
    bool decided = false;
    if (r_hist > 0) {
        const double k = r_new / r_hist;
        if (std::abs(k - 1.0) <= kVolumeRatioTolerance) {
            scale = 1;
            decided = true;
        } else if (std::abs(k / 100.0 - 1.0) <= kVolumeRatioTolerance) {
            scale = 100;
            decided = true;
        }
    }

    int64_t result = volume * static_cast<int64_t>(scale);
    {
        std::lock_guard<std::mutex> lock(_volumeScaleMtx);
        auto& st = _volumeScaleCache[sym];
        st._date = today;
        st._scale = scale;
        st._decided = decided;
        if (decided) {
            INFO("[TickFlow] normalizeVolume: {} 成交量口径标定：源比值={:.4f} vs 历史基准={:.4f} "
                 "→ 源是「{}」，×{}，volume {} → {}（历史样本 {} 根）",
                 get_symbol(sym), r_new, r_hist, scale == 100 ? "手" : "股", scale,
                 volume, result, recent._samples);
        } else {
            // 判定不清（源既不像股也不像手）：不硬猜倍数，改用成交额反推
            // volume = turnover / (r_hist * close)（r_hist ≈ VWAP/收盘价），
            // 至少保证量级与历史同源；两者都不可用时才保留原值。
            if (r_hist > 0 && close > 0) {
                result = static_cast<int64_t>(turnover / (r_hist * close));
            }
            if (st._attempts < 7) {
                ++st._attempts;
            }
            if (!st._warned) {
                st._warned = true;
                WARN("[TickFlow] normalizeVolume: {} 成交量口径判定不清"
                     "（源 volume={} turnover={:.2f} close={:.4f} → 比值={:.4f}，"
                     "历史基准={:.4f}，历史样本 {} 根）—— 改用成交额反推 volume={}，"
                     "该 bar 的成交量精度可能略低于其他 bar",
                     get_symbol(sym), volume, turnover, close, r_new, r_hist,
                     recent._samples, result);
            }
        }
    }
    return result;
}

double TickFlowBridge::getAdjFactor(symbol_t sym) const {
    std::lock_guard<std::mutex> lock(_adjFactorMtx);
    auto it = _adjFactorCache.find(sym);
    // 无缓存（如盘中首次 tick、stock_1d 尚无数据）时因子为 1.0，adj_close = 原始价
    return (it != _adjFactorCache.end()) ? it->second : 1.0;
}

bool TickFlowBridge::hasAdjFactor(symbol_t sym) const {
    std::lock_guard<std::mutex> lock(_adjFactorMtx);
    return _adjFactorCache.count(sym) > 0;
}

bool TickFlowBridge::Release() {
    _login_success = false;
    _quotes.clear();
    return true;
}

void TickFlowBridge::InitHttpClient() {
    _http_client = std::make_unique<httplib::Client>("https://api.tickflow.org");
    _http_client->set_connection_timeout(10);
    _http_client->set_read_timeout(15);
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
#ifdef _WIN32
    // Windows: 从系统证书存储加载根证书到 X509_STORE
    auto* store = X509_STORE_new();
    if (store && httplib::detail::load_system_certs_on_windows(store)) {
        _http_client->set_ca_cert_store(store);
        //INFO("SSL: loaded {} certs from Windows system store",
        //     X509_STORE_get_num_certificates(store));
    } else {
        if (store) X509_STORE_free(store);
        WARN("SSL: failed to load Windows system certificates");
    }
#else
    const char* ca_path = "/etc/ssl/certs/ca-certificates.crt";
    if (std::filesystem::exists(ca_path)) {
        _http_client->set_ca_cert_path(ca_path);
        INFO("SSL CA cert loaded from: {}", ca_path);
    } else {
        WARN("SSL CA cert file not found: {}. SSL verification may fail.", ca_path);
    }
#endif
#endif
}

// ==================== 符号转换 ====================

String TickFlowBridge::SymbolToTickFlow(symbol_t s) {
    // 回退：手动构造
    const Map<char, String> exchange_rev = {
        {MT_Shenzhen, "SZ"}, {MT_Shanghai, "SH"}, {MT_Beijing, "BJ"}
    };
    char exchange_code[3] = "SH";
    auto exc_it = exchange_rev.find(s._exchange);
    if (exc_it != exchange_rev.end()) {
        exchange_code[0] = exc_it->second[0];
        exchange_code[1] = exc_it->second[1];
    }
    return std::format("{:06d}.{}", (uint32_t)s._symbol, exchange_code);
}

symbol_t TickFlowBridge::TickFlowToSymbol(const String& code) {
    auto it = _code_to_symbol.find(code);
    if (it != _code_to_symbol.end()) {
        return it->second;
    }

    // TickFlow 格式: 600000.SH -> 翻转为 SH.600000 再调用 to_symbol
    List<String> tokens;
    split(code, tokens, ".");
    String adapted = (tokens.size() == 2) ? (tokens.back() + "." + tokens.front()) : code;
    symbol_t sym = to_symbol(adapted);

    // 缓存映射
    _code_to_symbol[code] = sym;
    _symbol_to_code[sym] = code;
    return sym;
}

// ==================== 资金/持仓 ====================

double TickFlowBridge::GetAvailableFunds(run_id_t run_id) {
    if (_ledger && !_strategyName.empty()) {
        return _ledger->GetAvailable(_strategyName);
    }
    return 0.0;
}

AccountAsset TickFlowBridge::GetAsset() {
    return _positionMgr.GetAsset();
}

bool TickFlowBridge::GetPosition(AccountPosition& pos) {
    return _positionMgr.GetPosition(pos);
}

// ==================== 订单模拟成交 ====================

order_id TickFlowBridge::AddOrder(run_id_t run_id, const symbol_t& symbol, OrderContext* order) {
    String side = order->_order._side == 0 ? "BUY" : "SELL";
    String symbol_str = SymbolToTickFlow(symbol);

    INFO("Order (no-op): {} {} @ {:.4f} volume={}", side, symbol_str, order->_order._price, order->_order._volume);

    // 更新模拟持仓并从账本扣/加资金
    double price = order->_order._price;
    int64_t qty = order->_order._volume;
    if (order->_order._side == 0) {
        TradeFees fees = _positionMgr.Buy(symbol, qty, price);
        if (_ledger && !_strategyName.empty()) {
            double amount = qty * price;
            _ledger->UpdateAvailable(_strategyName, -(amount + fees.total()));
        }
    } else {
        auto result = _positionMgr.Sell(symbol, qty, price);
        if (_ledger && !_strategyName.empty()) {
            _ledger->UpdateAvailable(_strategyName, result.proceeds);
        }
    }

    // 构造成交回报
    TradeReport report{};
    report._status = OrderStatus::OrderSuccess;
    report._price = price;
    report._quantity = qty;
    report._time = std::time(nullptr);
    report._type = static_cast<char>(OrderType::Limit);
    report._side = order->_order._side;
    report._flag = order->_order._flag;

    // 发送订单邮件通知（含流动性指标）
    SendOrderEmail(symbol, report);

    // 触发基类回调（持仓更新等）
    OnOrderReport({}, report);

    // 标记订单成功
    order->_flag = true;
    order->_success = true;
    try {
        order->_promise.set_value(true);
    } catch (...) {}

    // 唤醒 broker 线程，让它立刻把成交记进账本（不等下一次订单推送）
    if (_server) {
        if (auto broker = _server->GetBrokerSubSystem()) {
            broker->NotifyOrderUpdate();
        }
    }

    return order_id{};
}

void TickFlowBridge::SendOrderEmail(symbol_t symbol, const TradeReport& report) {
    if (!_server) return;

    String symbol_str = SymbolToTickFlow(symbol);

    // 构建基础订单信息
    String content;
    if (report._side == 0) {
        content = std::format("Buy {} @ {:.4f}  volume={}\n",
                             symbol_str, report._price, report._quantity);
    } else {
        content = std::format("Sell {} @ {:.4f}  volume={}\n",
                             symbol_str, report._price, report._quantity);
    }

    // 计算流动性指标
    std::lock_guard<std::mutex> lock(_tickHistoryMutex);
    auto it = _tickHistory.find(symbol);
    if (it != _tickHistory.end() && it->second.size() >= 2) {
        const auto& history = it->second;
        Vector<double> prices;
        Vector<int64_t> volumes;
        prices.reserve(history.size());
        volumes.reserve(history.size());
        for (const auto& tick : history) {
            prices.push_back(tick.price);
            volumes.push_back(tick.volume);
        }

        double kyle = finance::kyles_lambda(prices, volumes, report._side, report._quantity);
        double amihud = finance::amihud_illiquidity(prices, volumes);

        content += "\n--- Liquidity Metrics ---\n";
        content += std::format("Kyle's Lambda:    {:.6e}\n", kyle);
        content += std::format("Amihud Illiquid:  {:.6e}\n", amihud);

        // 流动性评级（基于 Kyle's Lambda）
        if (kyle < 1e-7) {
            content += "Liquidity Level:  HIGH (Liquid)\n";
        } else if (kyle < 1e-6) {
            content += "Liquidity Level:  MEDIUM\n";
        } else if (kyle < 1e-5) {
            content += "Liquidity Level:  LOW (Illiquid)\n";
        } else {
            content += "Liquidity Level:  VERY LOW (Highly Illiquid)\n";
        }

        content += std::format("Tick Window:    {} bars\n", history.size());
    } else {
        content += "\n--- Liquidity Metrics ---\n";
        content += "Insufficient tick data for calculation\n";
    }

    if (!content.empty()) {
        _server->SendEmail(content);
    }
}

void TickFlowBridge::OnOrderReport(order_id id, const TradeReport& report) {
    // 基类回调：由 BrokerSubSystem 等调用，此处保留空实现
    // 邮件通知已移至 AddOrder 中的 SendOrderEmail
}

// ==================== 自治调度线程 ====================

/**
 * workerLoop: 自治调度线程
 * - 按 _interval_ms 周期轮询 TickFlow API
 * - 检查工作时间 + 暂停状态
 * - 行情发布通过 ExchangeManager::QueueToPublish 统一到 dispatch 线程发送
 */
void TickFlowBridge::workerLoop() {
    using Clock = std::chrono::steady_clock;

    // 行情发布已统一到 ExchangeManager 的 dispatch 线程，本线程不再创建 pub socket
    _login_success = true;

    auto nextWakeup = Clock::now();

    while (!_stop && !Server::IsExit()) {
        // 检查当前时间
        time_t curr = _server ? Now() : std::time(nullptr);

        // 检查工作时间（测试模式跳过）
        static bool isTestMode = _server && _server->GetConfig().IsTestMode();
        if (!isTestMode && (!IsWorking(curr) || !IsTradingDay(curr))) {
            // 非工作时间，暂停 5s 再检查
            std::this_thread::sleep_for(std::chrono::seconds(5));
            continue;
        }

        // 检查暂停状态
        {
            std::lock_guard<std::mutex> lock(_error_mutex);
            if (_paused) {
                auto now = Clock::now();
                if (now < _pause_until) {
                    long remaining = std::chrono::duration_cast<std::chrono::seconds>(_pause_until - now).count();
                    if (remaining % 60 == 0 || remaining <= 30) {
                        INFO("[TickFlow] Paused, resuming in {}s", remaining);
                    }
                    std::this_thread::sleep_for(std::chrono::seconds(std::min(remaining, 5L)));
                    continue;
                } else {
                    _paused = false;
                    _error_count = 0;
                    INFO("[TickFlow] Pause expired, resuming");
                }
            }
        }

        // 检查频率控制
        {
            std::lock_guard<std::mutex> lock(_error_mutex);
            auto now = Clock::now();
            auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - _last_request).count();
            auto wait = _interval_ms - elapsed;
            if (wait > 0) {
                // 等待到下一个请求窗口，但每 1s 检查一次 _stop
                auto deadline = Clock::now() + std::chrono::milliseconds(wait);
                while (Clock::now() < deadline && !_stop && !Server::IsExit()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(std::min(1000L,
                        (long)std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count())));
                }
                if (_stop) break;
            }
            _last_request = Clock::now();
        }

        // 检查标的列表
        {
            std::lock_guard<std::mutex> lock(_filterMtx);
            if (_filter._symbols.empty()) {
                std::this_thread::sleep_for(std::chrono::seconds(5));
                continue;
            }
        }

        // 跨日刷新复权因子缓存：夜间下载会把整段历史的复权基准换掉，
        // 缓存不跟着换，盘中 QuoteInfo 的 adj 价与收盘落库的 bar 就带着旧基准
        {
            const time_t today = DateOnly(Now());
            const bool crossDay = (today != _adjFactorRefreshDay);
            if (crossDay) {
                _adjFactorRefreshDay = today;
                Vector<symbol_t> syms;
                {
                    std::lock_guard<std::mutex> lock(_filterMtx);
                    for (const auto& code : _filter._symbols) {
                        const symbol_t sym = TickFlowToSymbol(code);
                        if (!is_null(sym)) {
                            syms.push_back(sym);
                        }
                    }
                }
                for (const auto& sym : syms) {
                    refreshAdjFactor(sym);
                }
                INFO("[TickFlow] 跨日刷新复权因子缓存: {} 个标的", syms.size());
            }
        }

        // 执行 HTTP 请求 + 发布行情（同线程内 nanomsg 安全）
        FetchQuotes();

        // 诊断：每 5 分钟输出一次 worker 存活日志
        {
            static time_t last_log = 0;
            time_t now_t = _server ? Now() : std::time(nullptr);
            if (now_t - last_log >= 300) {
                INFO("[TickFlow] Worker alive: symbols={}, offset={}",
                     _filter._symbols.size(), _offset);
                last_log = now_t;
            }
        }

        // 下一轮唤醒
        nextWakeup += std::chrono::milliseconds(_interval_ms);
        auto sleepDur = nextWakeup - Clock::now();
        if (sleepDur.count() > 0) {
            std::this_thread::sleep_for(sleepDur);
        } else {
            nextWakeup = Clock::now() + std::chrono::milliseconds(_interval_ms);
        }
    }
}

// ==================== 行情 ====================

QuoteInfo TickFlowBridge::GetQuote(symbol_t symbol) {
    QuoteInfo quote{};
    _quotes.visit(symbol, [&quote](std::pair<const symbol_t, QuoteInfo>& entry) {
        quote = entry.second;
    });
    return quote;
}

void TickFlowBridge::PublishQuote(const QuoteInfo& quote) {
    if (!_server) return;
    auto* exchMgr = _server->GetExchangeManager();
    if (!exchMgr) return;
    exchMgr->QueueToPublish(quote);
}

// ==================== 收盘数据写入 ====================

void TickFlowBridge::WriteCloseDataToStock1d(const QuoteInfo& quote) {
    // 只处理 15:00 后的数据
    time_t now = quote._time;
    std::tm* ltm = localtime(&now);
    if (ltm->tm_hour < 15) return;

    // 熔断中：stock_1d 写不进去，继续重试只会刷屏（实测一次故障刷出 142 条
    // "Failed to write close data"），而且日终策略必然等不到数据。
    // 这里直接短路，连 refreshAdjFactor 的查询也一并省掉。
    if (CloseWriteBreakerBlocking()) return;

    auto& quoteDB = QuoteDB::instance();
    if (!quoteDB.isInitialized()) {
        WARN("[TickFlow] QuoteDB not initialized, cannot write close data");
        return;
    }

    // 构建 QuoteBar（成交量已在 ParseResponse 统一到「股」，与 BaoStock 历史同口径）
    QuoteBar bar;
    bar.symbol = get_symbol(quote._symbol);
    bar.datetime = ToString(now, "%Y-%m-%d 00:00:00");  // 日线用当天日期
    bar.open = quote._open;
    bar.close = quote._close;
    bar.high = quote._high;
    bar.low = quote._low;
    bar.volume = static_cast<int64_t>(quote._volume);
    bar.turnover = static_cast<double>(quote._turnover);
    bar.ext = (bar.volume == 0) ? 0x01 : 0;  // 停牌标记（成交量归一化不改变是否为 0）

    // 复权因子取自库里现存序列（refreshAdjFactor 从 stock_1d 最新 bar 读出），
    // 新 bar 与整条序列同基准；不按分红事件重算整段历史
    if (!hasAdjFactor(quote._symbol)) {
        refreshAdjFactor(quote._symbol);
    }
    const double factor = getAdjFactor(quote._symbol);
    bar.adj_open  = bar.open  * factor;
    bar.adj_close = bar.close * factor;
    bar.adj_high  = bar.high  * factor;
    bar.adj_low   = bar.low   * factor;

    if (!quoteDB.upsertBar("stock_1d", bar)) {
        HandleCloseWriteFailure(bar.symbol);
        return;
    }
    INFO("[TickFlow] WriteCloseData: {} | path=db-factor | factor={:.6f} "
         "close={:.4f} adj_close={:.4f} volume={} turnover={:.2f}",
         bar.symbol, factor, bar.close, bar.adj_close,
         static_cast<long long>(bar.volume), bar.turnover);

    // 写成功 → 连续失败计数清零 / 熔断关闭
    HandleCloseWriteSuccess(bar.symbol);

    // 刷新复权因子缓存（次日盘中 QuoteInfo._adj_close 用新因子）
    refreshAdjFactor(quote._symbol);

    // 通知策略子系统：该标的数据已就绪
    // 归属日取 bar 的交易日（行情时间戳），不取挂钟日期
    if (_server) {
        auto* strategySys = _server->GetStrategySystem();
        if (strategySys) {
            strategySys->MarkSymbolReady(to_symbol(bar.symbol), bar.datetime.substr(0, 10));
        }
    }
}

// ==================== 收盘数据写入熔断 ====================

void TickFlowBridge::HandleCloseWriteFailure(const String& symbol) {
    int failCount = 0;
    bool needAlert = false;
    bool reopened = false;

    {
        std::lock_guard<std::mutex> lock(_closeWriteMtx);
        failCount = ++_closeWriteFailCount;

        if (failCount < kCloseWriteFailThreshold) {
            WARN("[TickFlow] Failed to write close data for {} ({} consecutive failures)",
                 symbol, failCount);
            return;
        }

        time_t nowTs = Now();
        if (!_closeWriteBreakerOpen) {
            // 首次触顶：熔断打开
            _closeWriteBreakerOpen = true;
            _closeWriteNextProbe = std::chrono::steady_clock::now()
                                   + std::chrono::seconds(kCloseWriteProbeIntervalSec);
            _closeWriteLastAlert = nowTs;
            needAlert = true;
            reopened = true;
        } else if (nowTs - _closeWriteLastAlert >= kCloseWriteAlertIntervalSec) {
            // 持续故障：按小时重复告警，别让第一次邮件被淹没
            _closeWriteLastAlert = nowTs;
            needAlert = true;
        } else {
            // 熔断中的探测失败：已被告警覆盖，这里只留 DEBUG 痕迹，不刷屏
            DEBUG_INFO("[TickFlow] close write still failing ({} consecutive), breaker open",
                      failCount);
        }
    }

    if (needAlert) {
        // 邮件在锁外发：SendEmail 会阻塞几秒（跑 python + TLS），别占着锁
        if (reopened) {
            SPDLOG_ERROR("[TickFlow] 收盘数据写入连续失败 {} 次，已熔断（停止写入 stock_1d）。"
                         "日终策略将等不到行情数据，不会产出决策与通知邮件。"
                         "请检查 QuoteDB（data/quote）是否可用，必要时重启 service。",
                         failCount);
        } else {
            SPDLOG_ERROR("[TickFlow] 收盘数据写入仍然失败（累计 {} 次），熔断未解除。", failCount);
        }
        SendCloseWriteAlert(failCount, symbol, false);
    }
}

void TickFlowBridge::HandleCloseWriteSuccess(const String& symbol) {
    bool recovered = false;
    {
        std::lock_guard<std::mutex> lock(_closeWriteMtx);
        if (_closeWriteBreakerOpen) {
            _closeWriteBreakerOpen = false;
            _closeWriteLastAlert = 0;
            recovered = true;
        }
        _closeWriteFailCount = 0;
    }
    if (recovered) {
        // 恢复也告警：运维需要确认「已恢复」而不只是「曾经坏过」
        SPDLOG_INFO("[TickFlow] 收盘数据写入已恢复（探测写入成功），熔断关闭。");
        SendCloseWriteAlert(0, symbol, true);
    }
}

bool TickFlowBridge::CloseWriteBreakerBlocking() {
    std::lock_guard<std::mutex> lock(_closeWriteMtx);
    if (!_closeWriteBreakerOpen) return false;

    auto now = std::chrono::steady_clock::now();
    if (now < _closeWriteNextProbe) return true;

    // 到探测时间：放行一次写入尝试。成功 → HandleCloseWriteSuccess 关熔断；
    // 失败 → HandleCloseWriteFailure 继续熔断，并顺延下次探测时间。
    _closeWriteNextProbe = now + std::chrono::seconds(kCloseWriteProbeIntervalSec);
    return false;
}

void TickFlowBridge::SendCloseWriteAlert(int failCount, const String& lastSymbol, bool recovered) {
    String msg = std::format(
        "[TickFlow] 收盘数据写入熔断告警{}\n"
        "\n"
        "状态: {}\n"
        "连续失败次数: {}\n"
        "最近失败标的: {}\n"
        "时间: {}\n"
        "\n"
        "影响:\n"
        "  - 当日 stock_1d 缺失收盘 bar\n"
        "  - 日终策略等不到行情数据（MarkSymbolReady 不会被调用），\n"
        "    因此不会产出决策，也不会发出日终决策通知邮件\n"
        "  - 行情列表接口 (/v0/quote) 可能返回空\n"
        "\n"
        "常见原因:\n"
        "  1. DuckDB 实例已失效（invalidated）—— 日志中会出现\n"
        "     \"[QuoteDB] ★ DuckDB 实例已失效\"，后续所有行情读写都失败\n"
        "  2. stock_1d 表缺失或索引损坏（ART index corrupted）\n"
        "\n"
        "处置:\n"
        "  1. 重启 service 重新打开 quote.db（服务会每 {} 秒自动探测恢复）\n"
        "  2. 若重启后仍失败，需重建索引（DROP INDEX + CREATE INDEX）\n"
        "  3. 确认 data/quote 目录存在且可写\n",
        recovered ? "（已恢复）" : "",
        recovered ? "已恢复" : "已熔断，停止写入 stock_1d",
        failCount,
        lastSymbol,
        ToString(Now(), "%Y-%m-%d %H:%M:%S"),
        kCloseWriteProbeIntervalSec);

    if (_server) {
        _server->SendEmail(msg.c_str());
    }
}

// ==================== HTTP 请求 ====================

void TickFlowBridge::FetchQuotes() {
    Vector<String> symbols;
    {
        std::lock_guard<std::mutex> lock(_filterMtx);
        if (!_login_success || _filter._symbols.empty()) return;
        symbols.assign(_filter._symbols.begin(), _filter._symbols.end());
    }

    // _offset 到达末尾后重置，每轮请求只发送一个批次
    if (_offset >= static_cast<int>(symbols.size())) {
        _offset = 0;
    }

    constexpr int BATCH_SIZE = 5;
    int upper = std::min(static_cast<int>(symbols.size()), _offset + BATCH_SIZE);
    int offset = upper - _offset;
    if (offset <= 0) return;

    Vector<String> batch;
    batch.reserve(upper - _offset);
    for (int i = _offset; i < upper; ++i) {
        batch.push_back(symbols[i]);  // _filter._symbols 已存储为 TickFlow 格式
    }
    _offset = upper;

    // 构建请求体
    nlohmann::json body;
    body["symbols"] = batch;

    String body_str = body.dump();

    // 发送 POST 请求
    httplib::Headers headers = {
        {"Content-Type", "application/json"},
        { "x-api-key", _api_key }
    };

    DEBUG_INFO("[TickFlow] POST /v1/quotes | key_prefix={} | symbols={}",
                _api_key.empty() ? "(empty)" : _api_key.substr(0, 8), body_str);

    auto res = _http_client->Post("/v1/quotes", headers, body_str.c_str(), body_str.size(), "application/json");

    if (!res) {
        auto err = res.error();
        const char* err_str = "Unknown";
        switch (err) {
            case httplib::Error::Connection: err_str = "Connection"; break;
            case httplib::Error::ConnectionTimeout: err_str = "ConnectionTimeout"; break;
            case httplib::Error::Read: err_str = "Read"; break;
            case httplib::Error::Write: err_str = "Write"; break;
            case httplib::Error::SSLConnection: err_str = "SSLConnection"; break;
            case httplib::Error::Canceled: err_str = "Canceled"; break;
            case httplib::Error::ProxyConnection: err_str = "ProxyConnection"; break;
            default: break;
        }
        WARN("HTTP request failed: error={}({})", err_str, static_cast<int>(err));
        HandleApiError(std::format("HTTP error: {}({})", err_str, static_cast<int>(err)).c_str());
        return;
    }

    DEBUG_INFO("[TickFlow] Response: status={} body_len={}", res->status, res->body.size());
    if (res->status != 200) {
        INFO("[TickFlow] Response body: {}", res->body);
    }

    if (res->status == 200) {
        ParseResponse(res->body);
        std::lock_guard<std::mutex> lock(_error_mutex);
        _error_count = 0;
        _pause_phase = 0;
    } else if (res->status == 429 || res->status == 401 || res->status == 403) {
        String msg = std::format("TickFlow API error: status={}, body={}", res->status, res->body);
        WARN("{}", msg.c_str());
        HandleApiError(msg.c_str());
        return;
    } else {
        WARN("Unexpected status: {}", res->status);
        HandleApiError(std::format("HTTP {}", res->status).c_str());
        return;
    }

}

void TickFlowBridge::ParseResponse(const String& response) {
    try {
        auto json = nlohmann::json::parse(response);
        if (!json.contains("data") || !json["data"].is_array()) {
            // API 可能返回错误信息（如 FREE_TIER_RESTRICTED），输出具体原因
            if (json.contains("code")) {
                WARN("[TickFlow] API error: code={}, message={}",
                     json.value("code", ""), json.value("message", ""));
            } else {
                WARN("[TickFlow] Invalid response format: {}", response.substr(0, 200));
            }
            return;
        }

        for (auto& item : json["data"]) {
            QuoteInfo quote{};

            String code = item.value("symbol", "");
            quote._symbol = TickFlowToSymbol(code);
            // INFO("quote {}", item.dump());
            quote._time = (size_t)item["timestamp"]/1000;
            quote._open = item.value("open", 0.0);
            quote._close = item.value("last_price", 0.0);
            quote._high = item.value("high", 0.0);
            quote._low = item.value("low", 0.0);
            const double rawAmount = item.value("amount", 0.0);
            quote._turnover = rawAmount;

            // 成交量口径归一化：TickFlow 的 volume 是「手」，库里（BaoStock）是「股」。
            // 在入口统一一次，日线落库与分钟线聚合（KBarBuilder）共用同一口径。
            const int64_t rawVolume = item.value<int64_t>("volume", 0);
            // 返回的是归一化后的成交量（股），可直接当 volume 用
            const int64_t volume = normalizeVolume(quote._symbol, rawVolume,
                                                   rawAmount, quote._close);
            quote._volume = static_cast<uint64_t>(volume);

            // 涨跌停价：未知，填 0
            quote._upper = 0.0;
            quote._lower = 0.0;

            // 买卖 5 档：API 不提供，填充 0
            quote._bidPrice.fill(0);
            quote._bidVolume.fill(0);
            quote._askPrice.fill(0);
            quote._askVolume.fill(0);

            quote._source = 'T';  // TickFlow 来源标记
            quote._confidence = 100;

            // 后复权价格: 原始价 × 复权因子（指标/XGBoost 默认用，与训练数据一致）
            double factor = getAdjFactor(quote._symbol);
            quote._adj_open  = quote._open  * factor;
            quote._adj_close = quote._close * factor;
            quote._adj_high  = quote._high  * factor;
            quote._adj_low   = quote._low   * factor;

            // 诊断日志：当 factor ≈ 1.0 时输出警告，便于排查复权因子未生效
            if (std::abs(factor - 1.0) < 1e-9) {
                WARN("[TickFlow] ParseResponse: {} factor=1.0 (adj=raw). "
                     "close={:.4f} adj_close={:.4f} | cache may be stale or recalc failed",
                     get_symbol(quote._symbol), quote._close, quote._adj_close);
            } else {
                DEBUG_INFO("[TickFlow] ParseResponse: {} factor={:.6f} close={:.4f} -> adj_close={:.4f}",
                           get_symbol(quote._symbol), factor, quote._close, quote._adj_close);
            }

            _quotes.insert({quote._symbol, quote});

            // 记录tick历史（用于流动性计算）
            {
                std::lock_guard<std::mutex> lock(_tickHistoryMutex);
                auto& history = _tickHistory[quote._symbol];
                history.push_back(TickRecord{quote._time, quote._close, quote._volume});
                // 保留最近 LIQUIDITY_WINDOW + 1 个tick
                if (history.size() > LIQUIDITY_WINDOW + 1) {
                    history.pop_front();
                }
            }

            // 发布到 URI_RAW_QUOTE，供 RecordHandler 等订阅者使用
            PublishQuote(quote);

            // 15:00 后的第一个 tick 写入 stock_1d（方案C：NextTick 触发）
            WriteCloseDataToStock1d(quote);
        }
    } catch (const std::exception& e) {
        WARN("Parse error: {}", e.what());
    }
}

// ==================== 错误处理 ====================

void TickFlowBridge::HandleApiError(const String& reason) {
    std::lock_guard<std::mutex> lock(_error_mutex);
    _error_count++;

    // 3次→暂停1分钟 → 3次→暂停5分钟 → 3次→邮件通知并永久暂停
    if (_error_count >= 3) {
        if (_pause_phase == 0) {
            _pause_phase = 1;
            _paused = true;
            _pause_until = std::chrono::steady_clock::now() + std::chrono::minutes(1);
            WARN("3 consecutive errors, pausing for 1 minute. Reason: {}", reason.c_str());
        } else if (_pause_phase == 1) {
            _pause_phase = 2;
            _paused = true;
            _pause_until = std::chrono::steady_clock::now() + std::chrono::minutes(5);
            WARN("3 consecutive errors after resume, pausing for 5 minutes. Reason: {}", reason.c_str());
        } else if (_pause_phase == 2) {
            _pause_phase = 3;
            _paused = true;
            String msg = std::format("[TickFlowBridge] Bridge permanently paused due to persistent errors: {}", reason);
            FATAL("{}", msg.c_str());
            _server->SendEmail(msg.c_str());
        }

        _error_count = 0;
    }
}

// ==================== 合约信息查询 ====================

bool TickFlowBridge::GetAllStockSymbols(List<SymbolInfo>& symbols) {
    if (!_login_success) {
        WARN("TickFlowBridge not logged in");
        return false;
    }

    // 依次获取 SH、SZ、BJ 三大交易所
    static const Vector<String> exchanges = {"SH", "SZ", "BJ"};

    for (const auto& exch : exchanges) {
        size_t before = symbols.size();
        if (FetchStockSymbolsFromExchange(exch, symbols)) {
            INFO("Fetched {} stock symbols from exchange {}", symbols.size() - before, exch);
        } else {
            WARN("Failed to fetch stock symbols from exchange {}", exch);
        }
    }

    INFO("Total loaded {} stock symbols from TickFlow", symbols.size());
    return !symbols.empty();
}

bool TickFlowBridge::FetchStockSymbolsFromExchange(const String& exchangeCode, List<SymbolInfo>& symbols) {
    // 构建 URL: /v1/exchanges/{exchange}/instruments
    String url = std::format("/v1/exchanges/{}/instruments", exchangeCode);

    httplib::Headers headers = {
        {"x-api-key", _api_key}
    };

    auto res = _http_client->Get(url.c_str(), headers);

    if (!res) {
        auto err = res.error();
        const char* err_str = "Unknown";
        switch (err) {
            case httplib::Error::Connection: err_str = "Connection"; break;
            case httplib::Error::ConnectionTimeout: err_str = "ConnectionTimeout"; break;
            case httplib::Error::Read: err_str = "Read"; break;
            case httplib::Error::Write: err_str = "Write"; break;
            case httplib::Error::SSLConnection: err_str = "SSLConnection"; break;
            default: break;
        }
        WARN("HTTP request failed for exchange {}: error={}", exchangeCode, err_str);
        return false;
    }

    if (res->status != 200) {
        WARN("TickFlow API error for exchange {}: status={}, body={}", exchangeCode, res->status, res->body);
        return false;
    }

    try {
        auto json = nlohmann::json::parse(res->body);
        if (!json.contains("data") || !json["data"].is_array()) {
            WARN("Invalid response format for exchange {}", exchangeCode);
            return false;
        }

        // 交易所代码映射
        static const Map<String, ExchangeName> exchangeMap = {
            {"SH", MT_Shanghai},
            {"SZ", MT_Shenzhen},
            {"BJ", MT_Beijing}
        };

        auto exchange_it = exchangeMap.find(exchangeCode);
        ExchangeName exName = (exchange_it != exchangeMap.end()) ? exchange_it->second : MT_Unknow;

        for (const auto& item : json["data"]) {
            SymbolInfo info;
            String tfCode = item.value("code", "");
            info._name = item.value("name", "");
            info._exchange = exName;
            info._type = static_cast<char>(ContractType::AStock);

            // 过滤空代码
            if (tfCode.empty()) {
                continue;
            }

            // TickFlow 格式 "000001.SZ" → 内部格式 "sz.000001"
            List<String> codeTokens;
            split(tfCode, codeTokens, ".");
            if (codeTokens.size() == 2) {
                String exchLower = exchangeCode;
                for (auto& c : exchLower) c = std::tolower(c);
                info._code = exchLower + "." + codeTokens.front();
            } else {
                info._code = tfCode;
            }

            symbols.push_back(info);
        }

        return true;
    } catch (const std::exception& e) {
        WARN("Parse error for exchange {}: {}", exchangeCode, e.what());
        return false;
    }
}

SymbolInfo TickFlowBridge::GetSymbolInfo(const String& code) {
    SymbolInfo info;
    info._code = code;
    info._type = static_cast<char>(ContractType::AStock);

    // 根据代码推断交易所
    auto dotPos = code.rfind('.');
    if (dotPos != String::npos && dotPos + 2 <= code.size()) {
        String exch = code.substr(dotPos + 1);
        if (exch == "SH") info._exchange = MT_Shanghai;
        else if (exch == "SZ") info._exchange = MT_Shenzhen;
        else if (exch == "BJ") info._exchange = MT_Beijing;
    }

    return info;
}
