#include "DataContext.h"
#include "ExchangeManager.h"
#include "Util/system.h"
#include "server.h"
#include "BrokerSubSystem.h"
#include "Bridge/SIM/StockHistorySimulation.h"
#include "Bridge/SIM/HistorySimulationBase.h"
#include "Bridge/SIM/BacktestContext.h"

DataContext::~DataContext() {
    for (auto& item: _signalObservers) {
        delete item;
    }
    for (auto& item: _signals) {
        delete item.second;
    }
}

DataContext::DataContext(const String& strategy, Server* server):_strategy(strategy), _server(server) {
    // 初始化该策略的历史记录
}

void DataContext::addExchangeType(ExchangeType type) {
    _exchangeTypes.insert(type);
}

void DataContext::CollectNumericOutputs(Map<String, Vector<double>>& target) {
    for (auto& [key, value] : _outputs) {
        if (auto* vec = std::get_if<Vector<double>>(&value)) {
            target[key] = *vec;
        }
    }
}

// context_t& DataContext::get(const String& name) {
//     return _outputs[name];
// }

// const context_t& DataContext::get(const String& name) const {
//     return _outputs.at(name);
// }

uint64_t DataContext::ValueBytes(const context_t& value) {
    return std::visit([](const auto& v) -> uint64_t {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, Vector<double>> ||
                      std::is_same_v<T, Vector<float>> ||
                      std::is_same_v<T, Vector<uint64_t>>) {
            return v.size() * sizeof(typename T::value_type);
        }
        else if constexpr (std::is_same_v<T, List<symbol_t>>) {
            return v.size() * sizeof(symbol_t);
        }
        else if constexpr (std::is_same_v<T, String>) {
            return v.size();
        }
        else {
            return sizeof(T);
        }
    }, value);
}

void DataContext::add(const String& name, context_t value) {
    PerfScope scope(_perf.enabled, _perf.add);
    if (_perf.enabled) _perf.noteWrite(name);
    std::visit([this, &name, &value](auto&& v) {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, double> || std::is_same_v<T, uint64_t>) {
            auto itr = _outputs.find(name);
            if (itr == _outputs.end()) {
                _outputs[name] = Vector<T>{std::get<T>(value)};
                } else { [[likely]]
                    AppendEpochValue(name, std::get<Vector<T>>(itr->second), std::get<T>(value));
                }
        }
        else if constexpr (std::is_same_v<T, uint64_t>){
            set(name, value);
        }
    }, value);
}

bool DataContext::exist(const String& name) {
    PerfScope scope(_perf.enabled, _perf.exist);
    return _outputs.contains(name);
}

void DataContext::erase(const String& name) {
    _outputs.erase(name);
}

// void DataContext::set(const String& name, const context_t& f) {
//     _outputs[name] = f;
// }

void DataContext::SetTime(time_t t) {
    // 一个 epoch 只保留一个时间戳：回测里每个 input 节点都会调用 SetTime，
    // 逐次 push 会让时间轴长度是 epoch 数的整数倍，与「每个 epoch 一行」的
    // 序列（DebugNode 导出按此对齐）错位。
    if (_lastTimeEpoch == _epoch && !_times.empty()) {
        _times.back() = t;
        return;
    }
    _times.push_back(t);
    _lastTimeEpoch = _epoch;
}

const List<time_t>& DataContext::GetTime() const {
    return _times;
}

time_t DataContext::Current() {
    if (_times.empty())
        return 0;
    return _times.back();
}

TradeSignal* DataContext::getSignalBySymbol(symbol_t symbol) {
    auto itr = _signals.find(symbol);
    if (itr == _signals.end())
        return nullptr;
    return itr->second;
}

void DataContext::AddSignal(TradeSignal* signal) {
    _signals[signal->GetSymbol()] = signal;
}

void DataContext::cleanupExpiredSignals() {
    for (auto& item: _signals) {
    }
}

void DataContext::RegistSignalObserver(ISignalObserver* obs) {
    _signalObservers.push_back(obs);
}

void DataContext::UnregisterObserver(ISignalObserver* observer) {
    for (auto itr = _signalObservers.begin(); itr != _signalObservers.end(); ++itr) {
        if (*itr == observer) {
            _signalObservers.erase(itr);
            break;
        }
    }
}

void DataContext::ConsumeSignals() {
    cleanupExpiredSignals();
    // TODO: portfolio

    // TODO: risk

    Set<symbol_t> erases;
    for (auto& item: _signals) {
        // signal execution
        for (auto obs: _signalObservers) {
            obs->OnSignalConsume(_strategy, item.second, *this);
        }
        erases.insert(item.first);
    }
    for (auto key: erases) {
        delete _signals[key];
        _signals.erase(key);
    }
}

double DataContext::getAvailableCapital() const
{
    // 优先从 Exchange 获取实际可用资金（回测模式下 BacktestContext/PositionManager 管理）
    const auto& exchangeMgr = *_server->GetExchangeManager();
    if (_server->GetRunningMode() == RuningType::Backtest) {
        // 与下面的实盘分支同一口径：只要 Exchange 给出了资金数（无论正负），
        // 它就是答案，不再用 `> 0` 过滤后回退到 _capital。
        // HistorySimulationBase::GetAvailableFunds 对"无该 run 的 context"返回 0.0，
        // 那是"没有数据"而不是"没有钱"，所以 0 仍走 fallback；负值则是真实的超额占用。
        for (auto* exchange : exchangeMgr.GetActiveExchanges()) {
            double funds = exchange->GetAvailableFunds(_backtestRunId);
            if (funds != 0.0) {
                if (funds < 0.0) {
                    WARN("[Capital] backtest strategy '{}' available={} is negative "
                         "(over-committed); reporting as-is", _strategy, funds);
                }
                return funds;
            }
        }
        // fallback: 使用分配的资金
        return _capital;
    }

    // 日终/实盘模式：Broker 侧账本是唯一权威口径。
    // 历史口径：日终下 _capital 是策略配置初始值（flow._capital），永不被成交扣减，
    // PortfolioNode 因此按 ¥1,000,000 均分仓位，与 Broker 真实剩余（如 ¥337,637）脱钩。
    // ManualTiming 邮件已正确显示账本可用资金，此处对齐同一口径。
    //
    // 2026-10-22 事故：账本可用资金沉淀为 −318.84，被下面的 `> 0` 判据吞掉，
    // 继续回退到 _capital = 0，于是 generatePlan() 用 0 定量，3 笔买单全部落成 qty=0
    // 被 `quantity < 100` 静默丢弃，当日可卖的 ¥992,861 完全没参与买入预算。
    //
    // 修法：一旦账本里注册了这个策略，账本的返回值就是最终答案，不再看正负。
    // 负余额原样冒出来（负的可用资金 = 超额占用），兜底值不能来掩盖它。
    if (auto* broker = _server->GetBrokerSubSystem()) {
        if (auto* ledger = broker->GetLedger()) {
            if (ledger->HasStrategy(_strategy)) {
                double poolAvail = ledger->GetAvailable(_strategy);
                if (poolAvail < 0.0) {
                    WARN("[Capital] strategy '{}' available={} is negative (over-committed); "
                         "reporting as-is so callers see the shortfall instead of a fallback",
                         _strategy, poolAvail);
                }
                return poolAvail;
            }
        }
    }

    // 兜底：策略配置资金（日终模式 flow._capital 经 AgentSubSystem 写入 _capital）
    if (_capital > 0) return _capital;

    // 实盘兜底：活跃的股票交易 Exchange
    auto* exchange = exchangeMgr.GetActiveStockExchange();
    if (exchange) {
        double funds = exchange->GetAvailableFunds(0);
        if (funds > 0) return funds;
    }
    return 0;
}

void DataContext::SetQuote(symbol_t symbol, const QuoteInfo& quote) {
    _quotes[symbol] = quote;
}

const QuoteInfo* DataContext::GetQuote(symbol_t symbol) const {
    auto it = _quotes.find(symbol);
    if (it != _quotes.end()) {
        return &it->second;
    }
    return nullptr;
}

double DataContext::GetRawPrice(symbol_t symbol) const {
    const QuoteInfo* q = GetQuote(symbol);
    return q ? raw_price(*q) : 0.0;
}

double DataContext::GetAdjFactor(symbol_t symbol) const {
    const QuoteInfo* q = GetQuote(symbol);
    return q ? adj_factor(*q) : 1.0;
}

int DataContext::GetRiskCooldown(symbol_t symbol) const {
    auto itr = _riskCooldown.find(symbol);
    return (itr == _riskCooldown.end()) ? 0 : itr->second;
}

void DataContext::ConsumeRiskCooldown(symbol_t symbol) {
    auto itr = _riskCooldown.find(symbol);
    if (itr == _riskCooldown.end()) return;
    if (itr->second > 0) {
        --itr->second;
    }
}

void DataContext::setInitialCapital(double capital) {
    _initialCapital = capital;
}

double DataContext::getInitialCapital() const {
    return _initialCapital;
}

void DataContext::setCapital(double capital) {
    _capital = capital;
}

double DataContext::getCapital() const {
    return _capital;
}

void DataContext::updateCapital(double delta) {
    _capital += delta;
}

BacktestContext* DataContext::getBacktestContext() {
    if (_backtestRunId == 0) {
        return nullptr;
    }
    auto* exchange = _server->GetExchangeManager()->GetExchangeByType(ExchangeType::EX_STOCK_HIST_SIM);
    if (!exchange) {
        return nullptr;
    }
    // 转换为 StockHistorySimulation 类型以获取回测上下文
    auto* simExchange = dynamic_cast<HistorySimulationBase*>(exchange);
    if (!simExchange) {
        return nullptr;
    }
    return simExchange->getBacktestContext(_backtestRunId);
}

/**
 * @brief 获取 context_t 的实际类型名称
 * 
 * 使用 std::visit 访问 variant 的实际类型，返回对应的类型名称字符串。
 * 支持的类型：bool, String, uint64_t, double, Vector<float>, Vector<double>,
 *            Vector<uint64_t>, List<symbol_t>
 */
String get_context_type_name(const context_t& ctx) {
    return std::visit([](const auto& v) -> String {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, bool>) {
            return "bool";
        } else if constexpr (std::is_same_v<T, String>) {
            return "string";
        } else if constexpr (std::is_same_v<T, uint64_t>) {
            return "uint64";
        } else if constexpr (std::is_same_v<T, double>) {
            return "double";
        } else if constexpr (std::is_same_v<T, Vector<float>>) {
            return "vector<float>";
        } else if constexpr (std::is_same_v<T, Vector<double>>) {
            return "vector<double>";
        } else if constexpr (std::is_same_v<T, Vector<uint64_t>>) {
            return "vector<uint64>";
        } else if constexpr (std::is_same_v<T, List<symbol_t>>) {
            return "list<symbol_t>";
        } else {
            return "unknown";
        }
    }, ctx);
}

/**
 * @brief 格式化 context_t 的调试信息
 * 
 * 返回格式：
 * - 标量: "type: value" (如 "double: 123.45")
 * - 向量: "type[size]" (如 "vector<double>[100]")
 * - 字符串: "string: 'value'"
 * - 矩阵: "matrix[rows x cols]"
 */
String format_context_info(const context_t& ctx) {
    return std::visit([](const auto& v) -> String {
        using T = std::decay_t<decltype(v)>;
        
        if constexpr (std::is_same_v<T, bool>) {
            return fmt::format("bool: {}", v);
        } else if constexpr (std::is_same_v<T, String>) {
            return fmt::format("string: '{}'", v.length() > 50 ? v.substr(0, 50) + "..." : v);
        } else if constexpr (std::is_same_v<T, uint64_t>) {
            return fmt::format("uint64: {}", v);
        } else if constexpr (std::is_same_v<T, double>) {
            return fmt::format("double: {:.6f}", v);
        } else if constexpr (std::is_same_v<T, Vector<float>>) {
            return fmt::format("vector<float>[{}]", v.size());
        } else if constexpr (std::is_same_v<T, Vector<double>>) {
            return fmt::format("vector<double>[{}]", v.size());
        } else if constexpr (std::is_same_v<T, Vector<uint64_t>>) {
            return fmt::format("vector<uint64>[{}]", v.size());
        } else if constexpr (std::is_same_v<T, List<symbol_t>>) {
            return fmt::format("list<symbol_t>[{}]", v.size());
        } else {
            return "unknown";
        }
    }, ctx);
}
