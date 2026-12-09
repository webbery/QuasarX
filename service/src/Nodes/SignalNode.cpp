#include "Nodes/SignalNode.h"
#include "DataContext.h"
#include "ExchangeManager.h"
#include "Interprecter/Stmt.h"
#include "Util/log.h"
#include "Util/system.h"
#include "Util/FinanceDB.h"
#include "server.h"
#include "BrokerSubSystem.h"
#include "Bridge/SIM/StockHistorySimulation.h"
#include "Bridge/SIM/HistorySimulationBase.h"
#include "Nodes/QuoteNode.h"
#include <utility>
#include "boost/algorithm/string.hpp"

SignalNode::SignalNode(Server* server):SignalNodeBase(server), _buyParser(nullptr), _sellParser(nullptr) {
}

bool SignalNode::Init(const nlohmann::json& config) {
    auto& buySignal = config["params"]["buy"]["value"];
    auto& sellSignal = config["params"]["sell"]["value"];

    // 保存原始表达式（用于日志）
    _buyExpression = (String)buySignal;
    _sellExpression = (String)sellSignal;

    // 收集可用变量列表及其类型（从输入节点）
    Map<String, ArgType> availableVars;
    for (auto& item: _ins) {
        auto names = item.second->out_elements();
        for (auto& info: names) {
            // info.first 是完整 key 如 "bj.920108.ma_short"
            // info.second 是 ArgType
            availableVars[info.first] = info.second;
        }
    }

    // 基类初始化：allowShort + 上游标的池（提前到 validate() 之前，
    // 这样 validate() 才能按 short-name ("close") 正确解析 availableVars，
    // 不再因为 key 名不匹配而把类型校验静默放行）+ 可做空名单
    if (!SignalNodeBase::Init(config)) {
        return false;
    }

    // 解析/验证阶段打点：validate() 成功时是静默的，Init 中途抛异常时
    // 只剩一句 e.what()（如 "map::at"），无法判断断在哪个阶段。
    DEBUG_INFO("[SignalNode:{}] stage: parse buy", _id);

    // 解析并验证买入公式
    if (!_buyParser) {
        _buyParser = new FormulaParser(_server);
    }
    if (!_buyParser->parse(buySignal, TradeAction::BUY)) {
        WARN("parse buy express fail.");
        delete _buyParser;
        _buyParser = nullptr;
        throw std::runtime_error("Failed to parse buy signal expression");
    }
    DEBUG_INFO("[SignalNode:{}] stage: validate buy", _id);
    // 新增：类型验证 (带 symbols 以便 short-name 正确解析)
    if (!_buyParser->validate(availableVars, _pools)) {
        std::string error = "Buy signal expression type validation failed: " +
                           _buyParser->getValidationError();
        FATAL("{}", error);
        // 同步推给前端：策略初始化发生在回测请求里，只回 HTTP 500 的话前端只能
        // 看到一句泛化的 "Failed to initialize strategy"，定位不到具体是哪个变量。
        strategy_error("", error);
        delete _buyParser;
        _buyParser = nullptr;
        throw std::runtime_error(error);
    }

    DEBUG_INFO("[SignalNode:{}] stage: parse sell", _id);

    // 解析并验证卖出公式
    if (!_sellParser) {
        _sellParser = new FormulaParser(_server);
    }
    if (!_sellParser->parse(sellSignal, TradeAction::SELL)) {
        WARN("parse sell express fail.");
        delete _sellParser;
        _sellParser = nullptr;
        throw std::runtime_error("Failed to parse sell signal expression");
    }
    DEBUG_INFO("[SignalNode:{}] stage: validate sell", _id);
    // 新增：类型验证 (带 symbols 以便 short-name 正确解析)
    if (!_sellParser->validate(availableVars, _pools)) {
        std::string error = "Sell signal expression type validation failed: " +
                           _sellParser->getValidationError();
        FATAL("{}", error);
        strategy_error("", error);
        delete _sellParser;
        _sellParser = nullptr;
        throw std::runtime_error(error);
    }

    // 表达式里是否引用了 held()
    _needPositions = _buyParser->getIdentifiers().count("held") > 0 ||
                     _sellParser->getIdentifiers().count("held") > 0;

    return true;
}

NodeProcessResult SignalNode::Process(const String& strategy, DataContext& context)
{
    // INFO("[SignalNode:{}] Process ENTER, pools={}, buy='{}', sell='{}'",
    //      _id, _pools.size(), _buyExpression, _sellExpression);

    Set<String> args;
    for (auto& item: _ins) {
        auto names = item.second->out_elements();
        for (auto& info: names) {
            args.insert(info.first);
        }
    }

    // INFO("[SignalNode:{}] input args ({}): {}",
    //      _id, args.size(), boost::algorithm::join(args, ", "));

    // held() 的持仓快照：每根 bar 取一次，按标的点查
    if (_needPositions) {
        const auto held = loadPositions(strategy);
        auto provider = [held](const symbol_t& sym) -> int64_t {
            auto it = held.find(sym);
            return it == held.end() ? 0 : it->second;
        };
        _buyParser->setPositionProvider(provider);
        _sellParser->setPositionProvider(provider);
    }

    auto buys = _buyParser->envoke(_pools, args, context);
    auto sells = _sellParser->envoke(_pools, args, context);

    // 诊断日志：记录 raw_strength 值（每 100 个 epoch 记录一次，避免日志过多）
    // static int epoch_counter = 0;
    // if (++epoch_counter % 100 == 0) {
    //     for (const auto& symbol : _pools) {
    //         String key = get_symbol(symbol) + ".raw_strength";
    //         if (context.exist(key)) {
    //             auto s_var = context.get<Vector<double>>(key);
    //             if (!s_var.empty()) {
    //                 double strength = s_var.back();
    //                 DEBUG_INFO("[SignalNode:{}] epoch={} {} raw_strength={:.6f}", 
    //                      _id, epoch_counter, get_symbol(symbol), strength);
    //             }
    //         }
    //     }
    // }

    // 目标方向：做多命中 +1，做空命中 -1，两者都命中按空仓处理
    Set<symbol_t> buyHits, sellHits;
    for (auto& item : buys) {
        if (item.second == TradeAction::BUY) {
            buyHits.insert(item.first);
        }
    }
    for (auto& item : sells) {
        if (item.second == TradeAction::SELL) {
            sellHits.insert(item.first);
        }
    }

    Map<symbol_t, int> targets;
    for (auto& symbol : _pools) {
        bool buyHit = buyHits.count(symbol) > 0;
        bool sellHit = sellHits.count(symbol) > 0;

        if (buyHit && sellHit) {
            if (_server->GetRunningMode() != RuningType::Backtest) {
                STRATEGY_IMPORTANT(strategy, "[SignalNode] {} 做多/做空条件同时命中，目标按空仓处理",
                                   get_symbol(symbol));
            } else {
                IMPORTANT("[SignalNode] {} 做多/做空条件同时命中，目标按空仓处理", get_symbol(symbol));
            }
            targets[symbol] = 0;
            continue;
        }

        int targetDir = buyHit ? 1 : (sellHit ? -1 : 0);
        // 目标持空需要允许做空且标的在可做空名单内
        if (targetDir < 0 && !canOpenShort(symbol)) {
            targetDir = 0;
        }
        targets[symbol] = targetDir;
    }

    writeSignals(context, targets);

    return NodeProcessResult::Success;
}

Set<String> SignalNode::getRequiredFeatures() {
    Set<String> features;

    // 从 buy/sell 表达式的 AST 中提取所有 Identifier
    if (_buyParser) {
        auto buyIds = _buyParser->getIdentifiers();
        features.insert(buyIds.begin(), buyIds.end());
    }
    if (_sellParser) {
        auto sellIds = _sellParser->getIdentifiers();
        features.insert(sellIds.begin(), sellIds.end());
    }

    return features;
}

bool SignalNode::ParseBuyExpression(const String& expression) {
    if (!_buyParser) {
        _buyParser = new FormulaParser(_server);
    }
    return _buyParser->parse(expression, TradeAction::BUY);
}

bool SignalNode::ParseSellExpression(const String& expression) {
    if (!_sellParser) {
        _sellParser = new FormulaParser(_server);
    }
    return _sellParser->parse(expression, TradeAction::SELL);
}

SignalNode::~SignalNode() {
    if (_buyParser) {
        delete _buyParser;
    }
    if (_sellParser) {
        delete _sellParser;
    }
}

const nlohmann::json SignalNode::getParams() {
    return {"buy", "sell", "allowShort"};
}