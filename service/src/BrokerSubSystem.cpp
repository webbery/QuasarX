#include "BrokerSubSystem.h"
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <fstream>
#include <mutex>
#include <random>
#include <shared_mutex>
#include <string>
#include <utility>
#include <yas/serialize.hpp>
#include "Bridge/SIM/BacktestContext.h"
#include "Bridge/exchange.h"
#include "ExchangeManager.h"
#include "Util/lmdb.h"
#include "Util/string_algorithm.h"
#include "Util/DecisionDB.h"
#include "Util/datetime.h"
#include "json.hpp"
#include "Util/system.h"
#include "server.h"
#include <boost/math/distributions/normal.hpp>
#include "Strategy.h"
#include "Metric/Sharp.h"
#include "Bridge/SIM/StockHistorySimulation.h"
#include "Bridge/SIM/HistorySimulationBase.h"

#define ER(expr) {int rc = 0; CHECK((rc = (expr)) == MDB_SUCCESS, #expr);  }
#define CHECK(test, msg) ((test) ? (void)0 : ((void)fprintf(stderr, \
	"%s:%d: [%d] %s: %s\n", __FILE__, __LINE__, rc, msg, mdb_strerror(rc)), abort()))

// 1G for disk
#define DEFAULT_DISK_CACHE_SIZE 1073741824
#define DEFAULT_MAX_SYMBOLS     16

#define DB_PREDICTION   "predict"
#define DB_TRADE_NAME   "trade"
#define DB_ORDER_NAME   "O"
#define DB_TRANSACTION_NAME "T"
#define DB_QUANTITY_NAME "q"
#define DB_TIME_NAME "t"
#define DB_PRICE_NAME "p"


namespace {
    Transaction Order2Transaction(const OrderContext& context) {
        Transaction act;
        act._order = context._order;
        act._deal = context._trades;
        act._meta = context.GetMeta();  // 复制元数据
        return act;
    }
}

Map<ExchangeType, ExchangeInterface*> BrokerSubSystem::_exchanges;
StockCommission::StockCommission() {

}

double StockCommission::GetCommission(symbol_t symbol, int64_t size) {
  if (!is_stock(symbol)) {
    WARN("{} is not a stock.", get_symbol(symbol));
    return -1;
  }

  if (size > 0) {
    return std::max(_min, size * _fee);
  }
  else if (size < 0) {
    return std::max(_min, size * _fee);
  }
  return -1;
}

BrokerSubSystem::BrokerSubSystem(Server* server, bool is_simulation)
    :_thread(nullptr), _exit(false), _order_queue(256), _simulation(is_simulation), _server(server){
}

bool BrokerSubSystem::Init(const nlohmann::json& config, const Map<ExchangeType, ExchangeInterface*>& brokers) {
  _dbpath = (String)config["db"];
  if (_simulation) {
    _modename = (String)config["name"];
  }
  if (config["type"] == "stock") {
    // 费率在策略中配置，不需要在此初始化
  } else {
    WARN("unknown type: {}", String(config["type"]));
    return false;
  }

  if (_exchanges.empty()) {
    _exchanges = brokers;
  }

  _thread = new std::thread(&BrokerSubSystem::run, this);
  return true;
}

void BrokerSubSystem::initLedger(double initialCapital, const String& ledgerPath) {
    _ledger.SetInitialCapital(initialCapital);

    // 账本文件存在时直接加载；不存在时用成交流水与旧资金池文件重建一次。
    if (_ledger.Load(ledgerPath)) {
        INFO("[BrokerSubSystem] Ledger loaded from {}", ledgerPath);
    } else {
        INFO("[BrokerSubSystem] Ledger file not found, rebuilding from order log");
        _rebuildLedgerFromOrderLog(ledgerPath);
    }

    // 播种决策 id 计数器：decisions.id 是 PRIMARY KEY 且 insertDecision 用 INSERT OR REPLACE，
    // 若进程重启后从 1 重新编号，会与历史 id 撞号并整行覆盖已成交记录，导致持仓无法恢复。
    auto& decisionDB = DecisionDB::instance();
    if (decisionDB.isInitialized()) {
        int64_t seeded = decisionDB.maxDecisionId();
        _decisionIdCounter = static_cast<int>(seeded);
        INFO("[BrokerSubSystem] Decision id counter seeded from DB: {}", seeded);
    } else {
        WARN("[BrokerSubSystem] DecisionDB unavailable — decision ids restart from 0 and may "
             "overwrite historical fills. Check decisions.db before trading.");
    }
}

// 账本文件缺失时重建一次：用 DecisionDB 的成交流水还原持仓，用旧资金池文件还原现金。
void BrokerSubSystem::_rebuildLedgerFromOrderLog(const String& ledgerPath) {
    auto& decisionDB = DecisionDB::instance();
    if (decisionDB.isInitialized()) {
        for (const auto& strategy : decisionDB.queryFilledStrategies()) {
            auto fills = decisionDB.queryExecutedFills(strategy);
            if (fills.empty()) continue;

            List<LedgerStore::RestoreFill> restoreFills;
            for (const auto& info : fills) {
                for (const auto& report : info._reports) {
                    LedgerStore::RestoreFill rf;
                    rf._symbol = info._symbol;
                    rf._quantity = report._quantity;
                    rf._price = report._price;
                    rf._isOpen = (report._flag == 0);
                    rf._time = report._time;
                    restoreFills.push_back(rf);
                }
            }
            const int positions = _ledger.RestoreFromFills(strategy, restoreFills);
            INFO("[BrokerSubSystem] Ledger rebuilt for '{}': {} fill(s), {} position(s)",
                 strategy, restoreFills.size(), positions);
        }
    }

    // 旧资金池文件提供现金与分配额度。其信用敞口不再迁移：旧口径把每笔多头开仓
    // 都记成融资买入，负债并非真实借入。
    const String legacyPath = _dbpath + "/capital_pool.json";
    nlohmann::json legacy;
    if (!legacyPath.empty() && std::filesystem::exists(legacyPath)) {
        try {
            std::ifstream ifs(legacyPath);
            ifs >> legacy;
            if (legacy.contains("strategies")) {
                for (const auto& [name, item] : legacy["strategies"].items()) {
                    // Allocate 设置额度并重置现金，随后用旧文件里的真实余额覆盖
                    _ledger.Allocate(name, item.value("allocated", 0.0));
                    _ledger.SetAvailable(name, item.value("available", 0.0));
                }
            }
            INFO("[BrokerSubSystem] Legacy capital pool migrated from {}", legacyPath);
        } catch (const std::exception& e) {
            WARN("[BrokerSubSystem] Legacy capital pool migration failed: {}", e.what());
        }
    }

    PersistLedger();
}

StrategyCapital* BrokerSubSystem::GetStrategyCapital(const String& strategy) {
    std::lock_guard<std::mutex> lock(_capitalMutex);
    auto it = _strategyCapitals.find(strategy);
    if (it != _strategyCapitals.end()) {
        return it->second.get();
    }
    return nullptr;
}

const StrategyCapital* BrokerSubSystem::GetStrategyCapital(const String& strategy) const {
    std::lock_guard<std::mutex> lock(_capitalMutex);
    auto it = _strategyCapitals.find(strategy);
    if (it != _strategyCapitals.end()) {
        return it->second.get();
    }
    return nullptr;
}

AccountPosition BrokerSubSystem::GetAllStrategyPositions() const {
    std::lock_guard<std::mutex> lock(_capitalMutex);
    AccountPosition result;
    for (const auto& [strategy, capital] : _strategyCapitals) {
        for (const auto& [symbol, pos] : capital->getPositions().getAll()) {
            if (pos._quantity != 0) {
                result._positions.push_back(pos);
            }
        }
    }
    return result;
}

StrategyCapital* BrokerSubSystem::CreateStrategyCapital(const String& strategy, double allocated,
                                                        const MarginConfig& marginConfig) {
    std::lock_guard<std::mutex> lock(_capitalMutex);

    // 如果已存在，直接返回
    auto it = _strategyCapitals.find(strategy);
    if (it != _strategyCapitals.end()) {
        return it->second.get();
    }

    // 账本是资金与持仓的唯一来源：这里只建一个只读投影
    auto capital = std::make_unique<StrategyCapitalImpl>(&_ledger, strategy, allocated, marginConfig);

    StrategyCapital* ptr = capital.get();
    _strategyCapitals[strategy] = std::move(capital);

    INFO("[BrokerSubSystem] Created StrategyCapital for '{}': allocated={:.2f}, available={:.2f}, "
         "initialMarginRatio={:.2f}",
         strategy, allocated, _ledger.GetAvailable(strategy), marginConfig._initialMarginRatio);

    // 启动自检：账本是唯一权威，这里把实际状态打一遍，便于重启后核对
    // "持仓数 / 现金" 是否与账本文件一致。
    // 2026-11-02 事故：投影缓存失明（版本号协议存在漏写路径），重启后的第一份
    // 日终决策把已持仓标的又买了一遍，且预算按全量权益算 → 账户被买到现金为负。
    {
        const Map<symbol_t, Position> positions = _ledger.GetPositions(strategy);
        int held = 0;
        String holdings;
        for (const auto& [sym, pos] : positions) {
            if (pos._quantity == 0) continue;
            held++;
            if (!holdings.empty()) holdings += ",";
            holdings += get_symbol(sym);
            holdings += "=";
            holdings += std::to_string(pos._quantity);
        }
        INFO("[BrokerSubSystem] Ledger check: strategy='{}' held={}/{} cash={:.2f} equity={:.2f} holdings=[{}]",
             strategy, held, positions.size(), _ledger.GetAvailable(strategy),
             _ledger.GetEquity(strategy), holdings);
        if (_ledger.GetAvailable(strategy) < 0.0) {
            WARN("[BrokerSubSystem] Ledger check: strategy='{}' is over-committed (cash={:.2f}); "
                 "今日买入前请先核对卖出回款", strategy, _ledger.GetAvailable(strategy));
        }
    }

    // 券商账本校验：只在首次创建时做一次
    _syncBrokerLedger(strategy);

    return ptr;
}

// 拉取券商账本与本地账本比对，不一致时告警
void BrokerSubSystem::_syncBrokerLedger(const String& strategy) {
    if (!_brokerLedger || !_brokerLedger->IsConnected()) return;

    BrokerAccount account;
    if (!_brokerLedger->QueryAccount(account)) {
        WARN("[BrokerSubSystem] Broker ledger query failed for '{}', using local ledger", strategy);
        return;
    }

    _ledger.SyncBrokerMirror(strategy, _brokerLedger->Name(), account._cash,
                             account._borrowedCash, account._borrowedShares, account._positions);

    const BrokerMirror* mirror = _ledger.GetBrokerMirror(strategy);
    if (mirror && !mirror->_matched) {
        WARN("[BrokerSubSystem] Ledger mismatch vs broker '{}' for strategy '{}': "
             "cash_diff={:.2f}, positions=[{}]",
             _brokerLedger->Name(), strategy, mirror->_cashDiff,
             [&]() {
                 String s;
                 for (const auto& d : mirror->_positionDiff) {
                     if (!s.empty()) s += ", ";
                     s += d;
                 }
                 return s;
             }());
    }
}

void BrokerSubSystem::PersistLedger() {
    if (_dbpath.empty()) {
        WARN("[BrokerSubSystem] PersistLedger: _dbpath not initialized, skip");
        return;
    }
    _ledger.Save(_dbpath + "/" + LEDGER_FILE_NAME);
}

bool BrokerSubSystem::ReloadLedger() {
    if (_dbpath.empty()) {
        WARN("[BrokerSubSystem] ReloadLedger: _dbpath not initialized, skip");
        return false;
    }
    // 注意：这里绝不能先 PersistLedger()——那是把当前内存写回磁盘再读回来，
    // 等于自我覆盖、重载没有意义。正确顺序是"读磁盘 → 整体替换内存"。
    const String path = _dbpath + "/" + LEDGER_FILE_NAME;
    if (!_ledger.Load(path)) {
        // Load 失败（文件缺失/JSON 非法）时保持现有内存账本不变
        WARN("[BrokerSubSystem] ReloadLedger failed: {}", path);
        return false;
    }
    INFO("[BrokerSubSystem] Ledger reloaded from {}: accounts={}", path, _ledger.GetAccounts().size());
    return true;
}

void BrokerSubSystem::Release() {
  if (!_thread)
    return;

  _exit = true;
  // 唤醒等待中的 broker 线程：否则它要在 CV 上等到 5 秒超时才看到 _exit，
  // join 跟着白等 5 秒（systemctl stop 的停机时间）。
  _cv.notify_all();
  _thread->join();
  delete _thread;
  _thread = nullptr;

  PersistLedger();

  _order_queue.consume_all([](OrderContext* ctx) {
    delete ctx;
  });
  for (auto& item: _exchanges) {
    if (item.second)
      item.second->Release();

    delete item.second;
  }
}

MDB_dbi BrokerSubSystem::GetDBI(int portfolid_id, MDB_txn* txn) {
  MDB_dbi dbi = -1;
  auto itr = _dbis.find(portfolid_id);
  if (itr != _dbis.end()) {
    dbi = _dbis[portfolid_id];
  } else {
      if (portfolid_id) {
          char str_id[2] = { 0 };
          str_id[0] = portfolid_id;
          ER(mdb_dbi_open(txn, str_id, MDB_CREATE, &dbi));
      }
      else {
          ER(mdb_dbi_open(txn, nullptr, MDB_CREATE, &dbi));
      }
      _dbis[portfolid_id] = dbi;
  }
  return dbi;
}

order_id BrokerSubSystem::Buy(const String& strategy, symbol_t symbol, const Order& order, TradeInfo& detail) {
    // 检查本金
     return AddOrderBySide(0, strategy, symbol, order, detail, 0);
}

order_id BrokerSubSystem::Sell(const String& strategy, symbol_t symbol, const Order& order, TradeInfo& detail) {
    // 检查持仓
     return AddOrderBySide(0, strategy, symbol, order, detail, 1);
}

order_id BrokerSubSystem::Buy(run_id_t run_id, const String& strategy, symbol_t symbol, const Order& order, std::function<void (const TradeReport&)> cb) {
    auto id = AddOrderBySide(run_id, strategy, symbol, order, 0, cb);

    return id;
}

order_id BrokerSubSystem::Sell(run_id_t run_id, const String& strategy, symbol_t symbol, const Order& order, std::function<void (const TradeReport&)> cb) {
    auto id = AddOrderBySide(run_id, strategy, symbol, order, 1, cb);
    return id;
}

order_id BrokerSubSystem::Exercise(run_id_t run_id, const String& strategy, symbol_t symbol, const Order& order, std::function<void (const TradeReport&)> cb) {
    auto id = AddOrderBySide(run_id, strategy, symbol, order, 1, cb);
    return id;
}

double BrokerSubSystem::GetProfitLoss() {
  return 0;
}

bool BrokerSubSystem::QueryOrders(SecurityType type, OrderList& ol)
{
    auto exchange = _server->GetExchangeManager()->GetExchangeByType(ExchangeType::EX_HX);
    if (!exchange->GetOrders(type, ol)) {
        WARN("query orders fail");
        return false;
    }
    return true;
}

int BrokerSubSystem::QueryOrder(const String& sysID, Order& order)
{
    auto exchange = _server->GetExchangeManager()->GetExchangeByType(ExchangeType::EX_HX);
    if (!exchange->GetOrder(sysID, order)) {
      return 0;
    }
    return 1;
}

void BrokerSubSystem::CancelOrder(order_id& id, symbol_t symbol, std::function<void (const TradeReport&)> cb) {
    auto exchange = _server->GetExchangeManager()->GetExchangeByType(ExchangeType::EX_HX);
    OrderContext* ctx = new OrderContext;
    ctx->_flag = false;
    ctx->_callback = cb;
    ctx->_order._symbol = symbol;
    auto ret = exchange->CancelOrder(id, ctx);
    if (!ret.has_value()) {
        if (ret.error() == ERROR_CANCEL_LIMIT) {
            id._error = ERROR_CANCEL_LIMIT;
            delete ctx;
            return;
        }
    }
    _order_queue.push(ctx);
}

StringView BrokerSubSystem::GetIndicatorName(StatisticIndicator indicator) {
  switch (indicator) {
  case StatisticIndicator::Sharp:
    return "sharp";
  case StatisticIndicator::VaR:
    return "VAR";
  case StatisticIndicator::ES:
    return "ES";
  case StatisticIndicator::MaxDrawDown:
    return "max_drawdown";
  case StatisticIndicator::AnualReturn:
    return "annual_return";
  case StatisticIndicator::TotalReturn:
    return "total_return";
  case StatisticIndicator::AnnualVol:
    return "annual_volatility";
  case StatisticIndicator::WinRate:
    return "win_rate";
  case StatisticIndicator::Calmar:
    return "calmar_ratio";

  // Bootstrap 蒙特卡洛风险分析指标
  case StatisticIndicator::BootRuinProb50:
    return "boot_ruin_prob_50";
  case StatisticIndicator::BootRuinProb30:
    return "boot_ruin_prob_30";
  case StatisticIndicator::BootReturnP5:
    return "boot_return_p5";
  case StatisticIndicator::BootReturnP50:
    return "boot_return_p50";
  case StatisticIndicator::BootReturnP95:
    return "boot_return_p95";
  case StatisticIndicator::BootMaxDDP50:
    return "boot_max_dd_p50";
  case StatisticIndicator::BootMaxDDP95:
    return "boot_max_dd_p95";
  case StatisticIndicator::BootMedianAnnualRet:
    return "boot_median_annual_ret";
  case StatisticIndicator::BootTail1PctAvgDD:
    return "boot_tail_1pct_avg_dd";
  case StatisticIndicator::BootMethod:
    return "boot_method";
  case StatisticIndicator::BootBlockSize:
    return "boot_block_size";
  case StatisticIndicator::BootAutocorrelation:
    return "boot_autocorrelation";
  case StatisticIndicator::BootNSimulations:
    return "boot_n_simulations";
  case StatisticIndicator::BootStressRuinProb50:
    return "boot_stress_ruin_prob_50";
  case StatisticIndicator::BootStressRuinProb30:
    return "boot_stress_ruin_prob_30";
  case StatisticIndicator::BootStressReturnP5:
    return "boot_stress_return_p5";
  case StatisticIndicator::BootStressReturnP50:
    return "boot_stress_return_p50";
  case StatisticIndicator::BootStressMaxDDP50:
    return "boot_stress_max_dd_p50";
  case StatisticIndicator::BootLiqStressRuinProb50:
    return "boot_liq_stress_ruin_prob_50";
  case StatisticIndicator::BootLiqStressReturnP5:
    return "boot_liq_stress_return_p5";
  case StatisticIndicator::BootLiqStressMaxDDP50:
    return "boot_liq_stress_max_dd_p50";
  case StatisticIndicator::BootVolClusterStressRuinProb50:
    return "boot_vol_cluster_stress_ruin_prob_50";
  case StatisticIndicator::BootVolClusterStressReturnP5:
    return "boot_vol_cluster_stress_return_p5";
  case StatisticIndicator::BootVolClusterStressMaxDDP50:
    return "boot_vol_cluster_stress_max_dd_p50";

  case StatisticIndicator::R2:
    return "r_squared";

  // 协方差诊断
  case StatisticIndicator::CovConditionNumber:
    return "cov_condition_number";
  case StatisticIndicator::CovMinCorr:
    return "cov_min_correlation";
  case StatisticIndicator::CovMaxCorr:
    return "cov_max_correlation";
  case StatisticIndicator::CovPositiveDefinite:
    return "cov_positive_definite";
  case StatisticIndicator::CovObservations:
    return "cov_observations";
  case StatisticIndicator::CovNAzets:
    return "cov_n_assets";
  case StatisticIndicator::CovNearCollinear:
    return "cov_near_collinear_pairs";

  case StatisticIndicator::DragCostToReturn:
    return "drag_cost_to_return";
  case StatisticIndicator::HoldingCostToReturn:
    return "holding_cost_to_return";

  // 摩擦成本
  case StatisticIndicator::FrictionTotal:
    return "friction_total";
  case StatisticIndicator::FrictionCommission:
    return "friction_commission";
  case StatisticIndicator::FrictionStampDuty:
    return "friction_stamp_duty";
  case StatisticIndicator::FrictionSlippage:
    return "friction_slippage";
  case StatisticIndicator::FrictionRatio:
    return "friction_ratio";
  case StatisticIndicator::FrictionPerTrade:
    return "friction_per_trade";
  case StatisticIndicator::HoldingCostTotal:
    return "holding_cost_total";
  case StatisticIndicator::HoldingCostRatio:
    return "holding_cost_ratio";

  // CUSUM 变点检测指标
  case StatisticIndicator::CUSUMChangePoints:
    return "cusum_change_points";
  case StatisticIndicator::CUSUMMaxDrift:
    return "cusum_max_drift";
  case StatisticIndicator::CUSUMLastChangeIndex:
    return "cusum_last_change_index";
  case StatisticIndicator::AdaptiveVaR:
    return "adaptive_var";
  case StatisticIndicator::EWMA_VaR:
    return "ewma_var";

  // 凸性 VaR 附加（组合口径 / 资产口径分开）
  case StatisticIndicator::VaRConvexityPortfolio:
    return "var_convexity_portfolio";
  case StatisticIndicator::VaRConvexityAsset:
    return "var_convexity_asset";
  case StatisticIndicator::CUSUMDriftRatio:
    return "cusum_drift_ratio";
  case StatisticIndicator::ExcessKurtosis:
    return "excess_kurtosis";
  case StatisticIndicator::AvgWinLossRatio:
    return "avg_win_loss_ratio";

  // 回测有效性自检
  case StatisticIndicator::TradeCount:
    return "trade_count";
  case StatisticIndicator::ZeroTrade:
    return "zero_trade";

  default:
    return "unknown";
  }
}

void BrokerSubSystem::InitHistory(MDB_txn* txn, MDB_dbi dbi) {
  String brokerName("history");
  auto jsn = LoadJson(brokerName, txn, dbi);
  if (jsn.empty())
    return;

  // 支持新旧两种格式
  // 旧格式：[{symbol, transactions: [...]}, ...]
  // 新格式：[{run_id, symbol, transactions: [...]}, ...]
  for (auto& item : jsn) {
      run_id_t run_id = item.value("run_id", 0);  // 新格式有 run_id
      if (run_id == 0) {
          // 旧格式没有 run_id，使用索引作为区分
          run_id = static_cast<run_id_t>(&item - &jsn[0] + 1);
      }

      // 获取或创建 RunIdData
      auto data = std::make_shared<RunIdData>();
      _historyTrades.emplace(run_id, data);

      std::lock_guard<std::mutex> lock(data->mtx);

      // 新格式：有 run_id 字段
      String symbol = item.value("symbol", "");
      if (item.contains("transactions")) {
          for (auto& action : item["transactions"]) {
              Transaction tran;
              tran._order._volume = action[DB_ORDER_NAME][DB_QUANTITY_NAME];
              tran._order._time = action[DB_ORDER_NAME][DB_TIME_NAME];
              for (double price : action[DB_ORDER_NAME][DB_PRICE_NAME]) {
                  tran._order._price = price;
              }
              List<TradeReport> reports;
              for (auto& trade : action[DB_TRADE_NAME]) {
                  TradeReport report;
                  report._time = trade[DB_TIME_NAME];
                  report._price = trade[DB_PRICE_NAME];
                  report._quantity = trade[DB_QUANTITY_NAME];
                  reports.emplace_back(std::move(report));
              }
              tran._deal._reports = std::move(reports);
              // 反序列化元数据（兼容旧数据）
              if (action.contains("meta")) {
                  auto& meta = action["meta"];
                  tran._meta.strategy_hash = meta.value("strategy_hash", 0);
                  tran._meta.backtest_run_id = meta.value("backtest_run_id", 0);
                  tran._meta.running_type = meta.value("running_type", 0);
              }
              data->trades[to_symbol(symbol)].emplace_back(std::move(tran));
          }
      }
      // 旧格式：[{symbol, transactions: [...]}, ...]
      else if (item.contains(DB_TRANSACTION_NAME)) {
          for (auto& action : item[DB_TRANSACTION_NAME]) {
              Transaction tran;
              tran._order._volume = action[DB_ORDER_NAME][DB_QUANTITY_NAME];
              tran._order._time = action[DB_ORDER_NAME][DB_TIME_NAME];
              for (double price : action[DB_ORDER_NAME][DB_PRICE_NAME]) {
                  tran._order._price = price;
              }
              List<TradeReport> reports;
              for (auto& trade : action[DB_TRADE_NAME]) {
                  TradeReport report;
                  report._time = trade[DB_TIME_NAME];
                  report._price = trade[DB_PRICE_NAME];
                  report._quantity = trade[DB_QUANTITY_NAME];
                  reports.emplace_back(std::move(report));
              }
              tran._deal._reports = std::move(reports);
              // 反序列化元数据（兼容旧数据）
              if (action.contains("meta")) {
                  auto& meta = action["meta"];
                  tran._meta.strategy_hash = meta.value("strategy_hash", 0);
                  tran._meta.backtest_run_id = meta.value("backtest_run_id", 0);
                  tran._meta.running_type = meta.value("running_type", 0);
              }
              data->trades[to_symbol(symbol)].emplace_back(std::move(tran));
          }
      }
  }
}

nlohmann::json BrokerSubSystem::GetHistoryJson() {
  nlohmann::json jsn;
  // 遍历所有 run_id
  _historyTrades.visit_all([&jsn](const auto& entry) {
      run_id_t run_id = entry.first;
      const auto& data = entry.second;

      std::lock_guard<std::mutex> lock(data->mtx);
      for (const auto& [symbol, trades] : data->trades) {
          nlohmann::json temp;
          temp["run_id"] = run_id;
          temp["symbol"] = get_symbol(symbol);
          for (const auto& trans : trades) {
              nlohmann::json action;
              action[DB_ORDER_NAME][DB_QUANTITY_NAME] = trans._order._volume;
              action[DB_ORDER_NAME][DB_TIME_NAME] = trans._order._time;
              for (int i = 0; i < MAX_ORDER_SIZE; ++i) {
                  action[DB_ORDER_NAME][DB_PRICE_NAME].push_back(trans._order._price);
              }
              // 序列化元数据
              nlohmann::json meta;
              meta["strategy_hash"] = trans._meta.strategy_hash;
              meta["backtest_run_id"] = trans._meta.backtest_run_id;
              meta["running_type"] = (int)trans._meta.running_type;
              action["meta"] = std::move(meta);

              for (const auto& deal : trans._deal._reports) {
                  nlohmann::json report;
                  report[DB_TIME_NAME] = deal._time;
                  report[DB_PRICE_NAME] = deal._price;
                  report[DB_QUANTITY_NAME] = deal._quantity;
                  action[DB_TRADE_NAME].emplace_back(std::move(report));
              }
              temp[DB_TRANSACTION_NAME].emplace_back(std::move(action));
          }
          jsn.emplace_back(std::move(temp));
      }
  });
  return jsn;
}

nlohmann::json BrokerSubSystem::LoadJson(const String& name, MDB_txn* txn, MDB_dbi dbi) {
    MDB_val key;
    key.mv_data = (void*)name.data();
    key.mv_size = name.size();
    MDB_val data;
    int rc = mdb_get(txn, dbi, &key, &data);
    if (rc != 0)
        return nullptr;
    String cbor((char*)data.mv_data, data.mv_size);
    return nlohmann::json::from_cbor(cbor);
}

void BrokerSubSystem::SaveJson(const String& name, MDB_txn* txn, MDB_dbi dbi, const nlohmann::json& jsn) {
    MDB_val key, data;
    key.mv_data = (void*)name.data();
    key.mv_size = name.size();

    auto cbor = nlohmann::json::to_cbor(jsn);
    data.mv_data = cbor.data();
    data.mv_size = cbor.size();
    mdb_put(txn, dbi, &key, &data, 0);
}

void BrokerSubSystem::run() {
    MDB_env* _env;
    MDB_txn* _txn;

    String dbpath;
    if (_simulation) {
      dbpath = _dbpath + "/" + _modename + ".db";
    } else {
      dbpath = _dbpath + "/virtual.db";
    }
    ER(mdb_env_create(&_env));
    ER(mdb_env_set_maxreaders(_env, 1));
    ER(mdb_env_set_mapsize(_env, DEFAULT_DISK_CACHE_SIZE));
    ER(mdb_env_set_maxdbs(_env, DEFAULT_MAX_SYMBOLS));
    ER(mdb_env_open(_env, dbpath.c_str(), MDB_CREATE | MDB_NOTLS | MDB_NORDAHEAD | MDB_NOSUBDIR | MDB_NOLOCK | MDB_WRITEMAP, 0664));
    ER(mdb_txn_begin(_env, NULL, MDB_WRITEMAP, &_txn));

    // 不同模式使用不同的数据库
    int db_id = 1;
    auto dbi = GetDBI(db_id, _txn);
    InitHistory(_txn, dbi);
    InitPrediction(_txn, dbi);

    SetCurrentThreadName("Broker");
    List<OrderContext*> contexts;
    while (!_exit) {
        auto future = std::chrono::system_clock::now() + std::chrono::seconds(5);
        {
            std::unique_lock<std::mutex> lck(_mutex);
            if (_cv.wait_until(lck, future) == std::cv_status::timeout) {
                flush(_txn, dbi);
                // 超时后不能直接 continue：成交回执不通知 CV（见 NotifyOrderUpdate），
                // 直接跳过下面的处理分支的话，安静市里已成交的订单会一直躺在
                // contexts 里不被记账——账本迟迟不知道持仓，重启后策略以为没仓
                // 就会重复买入。超时也要继续往下走，把已完成的订单补记进账本。
            }
        }


        if (_order_queue.empty() && contexts.empty()) {
            continue;
        }

        while (!_order_queue.empty()) {
            OrderContext* ctx = nullptr;
            if (_order_queue.pop(ctx)) {
                // 防御：回测模式 OrderContext 由 BacktestContext 持有，不应由 Broker 工作线程处理
                if (ctx->_running_type == static_cast<uint8_t>(RuningType::Backtest)) {
                    continue;
                }
                contexts.push_back(ctx);
            }
        }
        for (auto itr = contexts.begin(); itr != contexts.end();) {
            auto ctx = *itr;
            if (ctx->_flag) {
                // 日志记录
                // 回测订单已在 HistorySimulationBase::OrderReport 中同步记录，跳过避免重复
                if (ctx->_success && ctx->_running_type != static_cast<uint8_t>(RuningType::Backtest)) {
                    RecordTrade(*ctx);
                    LOG("Order Success:{}", ctx->_order);
                }
                LOG("Delete Order {}", ctx->_order._id);
                delete ctx;
                itr = contexts.erase(itr);
            }
            else {
                ++itr;
            }
        }
    }
    // flush
    flush(_txn, dbi);

    for (auto& item : _dbis) {
        mdb_dbi_close(_env, item.second);
    }
    mdb_txn_commit(_txn);
    mdb_env_sync(_env, 1);
}

void BrokerSubSystem::RecordTrade(const OrderContext& ctx) {
    run_id_t runId = ctx._backtest_run_id;

    // 非回测模式，使用 strategy_hash 作为 key
    if (runId == 0) {
        runId = static_cast<run_id_t>(ctx._strategy_hash);
    }

    // 成交写入账本（回测的现金由 BacktestContext 管理，不写这里）
    if (ctx._running_type != static_cast<uint8_t>(RuningType::Backtest) &&
        !ctx._strategy_name.empty()) {
        for (const auto& report : ctx._trades._reports) {
            if (report._status != OrderStatus::OrderSuccess) continue;
            LedgerFill fill = _makeLedgerFill(ctx._strategy_name, ctx._order._symbol,
                                              report._quantity, report._price, report._time,
                                              ctx._order._creditType);
            _ledger.ApplyFill(ctx._strategy_name, fill);
        }
        PersistLedger();
    }

    // 获取或创建 RunIdData
    auto data = std::make_shared<RunIdData>();
    _historyTrades.try_emplace(runId, data);

    // 加锁并添加交易记录
    _historyTrades.visit(runId, [&ctx](auto& entry) {
        auto& ptr = entry.second;
        std::lock_guard<std::mutex> lock(ptr->mtx);
        auto act = Order2Transaction(ctx);
        ptr->trades[ctx._order._symbol].emplace_back(std::move(act));
    });
}

void BrokerSubSystem::PersistTrades(run_id_t run_id) {
    // 持久化到 LMDB 数据库（在 flush 中统一处理）
    // 这里只负责确保数据一致性
    _historyTrades.visit(run_id, [this, run_id](auto& entry) {
        LOG("Persist trades for run_id: {}", run_id);
        // 触发数据库刷新
        _update = true;
    });
}

void BrokerSubSystem::ClearHistoryTrades(run_id_t run_id) {
    _historyTrades.erase(run_id);
}

void BrokerSubSystem::CleanStrategyRecord() {

}

order_id BrokerSubSystem::AddOrderAsync(run_id_t run_id, OrderContext* order) {
    // 邮件通知
    if (!_simulation) {
      String content;
        if (order->_order._side == 0) {
            content = std::format("Buy {} {}", get_symbol(GET_SYMBOL(order)), order->_order._price);
        }
        else if (order->_order._side == 1) {
            content = std::format("Sell {} {}", get_symbol(GET_SYMBOL(order)), order->_order._price);
        }
        if (!content.empty()) {
            _server->SendEmail(content);
        }
    }
    
    auto exchangeManager = _server->GetExchangeManager();
    return exchangeManager->AddOrder(run_id, GET_SYMBOL(order), order);
    
}

int64_t BrokerSubSystem::AddOrder(run_id_t run_id, symbol_t symbol, const Order& order, std::function<void(const TradeReport&)> cb)
{
    auto ctx = new OrderContext;
    ctx->_order = order;
    GET_SYMBOL(ctx) = symbol;
    ctx->_callback = cb;
    auto id = AddOrderAsync(run_id, ctx);
    _order_queue.push(ctx);
    _cv.notify_all();

    // 等待返回
    // auto fut = ctx->_promise.get_future();
    // if (fut.get() == true && cb) {
    //     cb(ctx->_trades);
    // }
    // delete ctx;
    return id._id;
}

void BrokerSubSystem::flush(MDB_txn* txn, MDB_dbi dbi) {
  auto history = GetHistoryJson();
  if (!history.empty()) {
    SaveJson("history", txn, dbi, history);
  }
  auto prediction = GetPrediction();
  if (!prediction.empty()) {
    SaveJson(DB_PREDICTION, txn, dbi, prediction);
  }
}

ICommission* BrokerSubSystem::GetCommision(symbol_t symbol) {
  auto itr = _commissions.find(symbol);
  if (itr == _commissions.end()) {
    // 费率在策略中配置，不再使用默认佣金
    WARN("commission not found for {}, please configure in strategy", get_symbol(symbol));
    return nullptr;
  }
  return itr->second;
}

order_id BrokerSubSystem::AddOrderBySide(run_id_t run_id, const String& strategy, symbol_t symbol, const Order& order, TradeInfo& detail, int side)
{
    auto ctx = new OrderContext;
    ctx->_order = order;
    ctx->_order._side = side;
    GET_SYMBOL(ctx) = symbol;
    // 设置策略和运行信息
    ctx->SetStrategyInfo(strategy,
                         run_id,
                         _server->GetRunningMode());
    AddOrderAsync(run_id, ctx);
    _order_queue.push(ctx);
    _cv.notify_all();

    // 等待返回
    auto fut = ctx->_promise.get_future();
    // 获取下一次收盘时间
    auto wait_time = 2;
    if (!_simulation) {
      auto exchange = _server->GetExchange(get_symbol(symbol));
      time_t close_t = _server->GetCloseTime(exchange);
      wait_time = Now() - close_t;
    }
    auto future = std::chrono::system_clock::now() + std::chrono::seconds(wait_time);
    
    OrderStatus ret = OrderStatus::OrderUnknow;
    while (std::chrono::system_clock::now() < future) {
      if (fut.wait_for(std::chrono::seconds(1)) == std::future_status::ready) {
        detail = ctx->_trades;
        ret = OrderStatus::OrderSuccess;
        break;
      }
      if (_server->IsExit()) {
        break;
      }
    }
    // 记录成交到账本
    for (auto& info: detail._reports) {
        LedgerFill fill = _makeLedgerFill(strategy, symbol, info._quantity, info._price,
                                          info._time, order._creditType);
        _ledger.ApplyFill(strategy, fill);
    }
    // 设置结束标志
    ctx->_flag.store(true);
    return order_id();
}

// 按订单的信用类型构造账本成交记录
LedgerFill BrokerSubSystem::_makeLedgerFill(const String& strategy, symbol_t symbol,
                                            int64_t quantity, double price, time_t when,
                                            CreditOrderType creditType) {
    LedgerFill fill;
    fill._symbol = symbol;
    fill._quantity = quantity;
    fill._price = price;
    fill._time = when;

    const auto* capital = GetStrategyCapital(strategy);
    const double marginRatio = capital ? capital->getMarginConfig()._initialMarginRatio : 1.0;

    switch (creditType) {
        case CreditOrderType::MarginBuy:
            fill._isMargin = true;
            fill._marginRatio = marginRatio;
            break;
        case CreditOrderType::ShortSell:
            fill._isShortSell = true;
            fill._marginRatio = marginRatio;
            break;
        case CreditOrderType::CoverShort:
            fill._isShortCover = true;
            break;
        default:
            fill._marginRatio = 1.0;
            break;
    }
    return fill;
}

void BrokerSubSystem::ProcessOrderSuccess(const String& strategy, symbol_t symbol, const TradeReport& report) {
}

order_id BrokerSubSystem::AddOrderBySide(run_id_t run_id, const String& strategy, symbol_t symbol, const Order& order, int side, std::function<void (const TradeReport&)> cb) {
    auto ctx = new OrderContext;
    ctx->_order = order;
    ctx->_order._side = side;
    GET_SYMBOL(ctx) = symbol;
    // 设置策略和运行信息
    ctx->SetStrategyInfo(strategy,
                         run_id,
                         _server->GetRunningMode());
    ctx->_callback = cb;
    auto id = AddOrderAsync(run_id, ctx);
    
    // 回测模式：OrderContext 由 BacktestContext 通过 _orderReports 持有并释放
    // 不入 _order_queue，避免 Broker 工作线程与 matchOrders 竞态 (use-after-free)
    if (_server->GetRunningMode() != RuningType::Backtest) {
        _order_queue.push(ctx);
        _cv.notify_all();
    }
    return id;
}


void BrokerSubSystem::PredictWithDays(symbol_t symb, int N, int op) {
  auto current = Now();
  auto next_date = ToString(current, "%Y-%m-%d");
  auto pred = std::make_pair(next_date, op);
  DEBUG_INFO("PredictWithDays {} {}", next_date, (ContractOperator)op);
  std::unique_lock<std::shared_mutex> lck(_predMtx);
  _symbolOperation[symb] = pred;
  _predictions[symb].push_back(pred);
}

bool BrokerSubSystem::GetNextPrediction(symbol_t symb, fixed_time_range& tr, int& op) {
  auto cur = Now();
  {
    std::shared_lock<std::shared_mutex> lck(_predMtx);
    auto itr = _symbolOperation.find(symb);
    if (itr == _symbolOperation.end())
      return false;

    if (itr->second.first == cur && (itr->second.second & (int)ContractOperator::Done) == 0) {
      tr = itr->second.first;
      op = itr->second.second;
      DEBUG_INFO("GetNextPrediction {}", (ContractOperator)op);
      return true;
    }
  }
  return false;
}

void BrokerSubSystem::DoneForecast(symbol_t symb, int operation) {
  List<Pair<fixed_time_range, int>>* history = nullptr;
  {
    std::shared_lock<std::shared_mutex> lck(_predMtx);
    history = &_predictions[symb];
    _symbolOperation[symb].second |= (int)ContractOperator::Done;
  }
  auto cur = Now();
  std::shared_lock<std::shared_mutex> lck(_predMtx);
  for (auto ritr = history->rbegin(); ritr != history->rend(); ++ritr) {
    if (ritr->first < cur)
      break;
    if (ritr->first == cur) {
      ritr->second |= (int)ContractOperator::Done;
      break;
    }
  }
}

const BrokerSubSystem::predictions_t& BrokerSubSystem::QueryPredictionOfHistory(symbol_t symb) {
  return _predictions[symb];
}

void BrokerSubSystem::DeletePrediction(symbol_t symbol, int index) {
    std::unique_lock<std::shared_mutex> lck(_predMtx);
    auto& preds = _predictions[symbol];
    if (index + 1 == preds.size()) {
      _symbolOperation.erase(symbol);
    }
    int i = 0;
    for (auto itr = preds.begin(); itr != preds.end(); ++itr, ++i) {
      if (i == index) {
        preds.erase(itr);
        break;
      }
    }
}

void BrokerSubSystem::InitPrediction(MDB_txn* txn, MDB_dbi dbi) {
  String predictName(DB_PREDICTION);
  auto jsn = LoadJson(predictName, txn, dbi);
  if (jsn.empty())
    return;

  if (jsn.count(DB_PREDICTION)) {
    /*
     * [
     *  {"000001": [["2025-5-24", 1], ...
     *    ]
     *  }
     * ]
     */
    for (auto& item: jsn[DB_PREDICTION].items()) {
      auto strSymbol = item.key();
      auto symbol = to_symbol(strSymbol);
      for (auto& prediction: item.value()) {
        String pred = prediction[0];
        int operation = prediction[1];
        fixed_time_range tr(pred);
        auto pr = std::make_pair(std::move(tr), operation);
        _predictions[symbol].push_back(std::move(pr));
      }
    }
  }
}

nlohmann::json BrokerSubSystem::GetPrediction() {
  nlohmann::json prediction;
  std::shared_lock<std::shared_mutex> lck(_predMtx);
  for (auto& pred: _predictions) {
    auto strSymbol = get_symbol(pred.first);
    for (auto& item: pred.second) {
      auto pr = std::make_pair(to_string(item.first) , item.second);
      prediction.emplace_back(std::move(pr));
    }
  }
  return prediction;
}

void BrokerSubSystem::RegistIndicator(const String& strategy, StatisticIndicator indicator) {
  std::unique_lock<std::mutex> lck(_indMtx);
  _indicators[strategy].insert(indicator);
}

void BrokerSubSystem::UnRegistIndicator(const String& strategy, StatisticIndicator indicator) {
  std::unique_lock<std::mutex> lck(_indMtx);
  _indicators[strategy].erase(indicator);
}

void BrokerSubSystem::CleanAllIndicators(const String& strategy) {
  std::unique_lock<std::mutex> lck(_indMtx);
  _indicators.clear();
}

List<Transaction> BrokerSubSystem::GetHistoryTrades(run_id_t run_id, symbol_t symbol) {
    List<Transaction> history;

    _historyTrades.visit(run_id, [&history, symbol](auto& entry) {
        auto& data = entry.second;
        std::lock_guard<std::mutex> lock(data->mtx);
        auto it = data->trades.find(symbol);
        if (it != data->trades.end()) {
            history = it->second;
        }
    });

    return history;
}

std::shared_ptr<RunIdData> BrokerSubSystem::GetAllHistoryTrades(run_id_t run_id) {
    std::shared_ptr<RunIdData> result = nullptr;
    _historyTrades.visit(run_id, [&result](auto& entry) {
        result = entry.second;
    });
    return result;
}

BrokerSubSystem::TradeQueryResult BrokerSubSystem::QueryTrades(symbol_t symbol,
                                                              const String& strategy,
                                                              time_t start,
                                                              time_t end,
                                                              size_t offset,
                                                              size_t limit) {
    TradeQueryResult result;

    auto process_trades = [&](const List<Transaction>& trades) {
        for (const auto& trade : trades) {
            // 时间过滤
            if (start > 0 && trade._order._time < start) continue;
            if (end > 0 && trade._order._time > end) continue;

            // 策略过滤
            if (!strategy.empty()) {
                uint32_t strategy_hash = std::hash<String>{}(strategy);
                if (trade._meta.strategy_hash != strategy_hash) {
                    continue;
                }
            }

            result.totalCount++;

            // 分页
            if (offset > 0 && result.totalCount <= offset) continue;
            if (limit > 0 && result.trades.size() >= limit) continue;

            result.trades.push_back(trade);
        }
    };

    // 遍历所有 run_id
    _historyTrades.visit_all([&](const auto& entry) {
        const auto& data = entry.second;
        std::lock_guard<std::mutex> lock(data->mtx);

        if (!is_null(symbol)) {
            auto it = data->trades.find(symbol);
            if (it != data->trades.end()) {
                process_trades(it->second);
            }
        } else {
            // 查询所有标的
            for (const auto& [sym, trades] : data->trades) {
                process_trades(trades);
            }
        }
    });

    return result;
}

// ============== 净值动态计算 ==============

BrokerSubSystem::NavResult BrokerSubSystem::QueryNav(run_id_t runId, time_t start, time_t end) {
    NavResult result;

    // 获取交易记录
    auto data = GetAllHistoryTrades(runId);
    if (!data || data->trades.empty()) {
        return result;
    }

    // 收集所有交易，按时间排序
    struct TradeEntry {
        time_t time;
        symbol_t symbol;
        int side;
        double price;
        int64_t qty;
    };
    Vector<TradeEntry> allTrades;

    std::lock_guard<std::mutex> lock(data->mtx);
    for (const auto& [sym, trades] : data->trades) {
        for (const auto& trans : trades) {
            for (const auto& report : trans._deal._reports) {
                allTrades.push_back({
                    report._time,
                    trans._order._symbol,
                    trans._order._side,
                    report._price,
                    report._quantity
                });
            }
        }
    }

    std::sort(allTrades.begin(), allTrades.end(), [](const TradeEntry& a, const TradeEntry& b) {
        return a.time < b.time;
    });

    // 计算初始资金
    double cash = 100000.0;

    // 按日聚合
    Map<time_t, double> dailyNav;
    Map<symbol_t, int64_t> positions;

    for (const auto& trade : allTrades) {
        if (trade.side == 0) {
            cash -= trade.price * trade.qty;
            positions[trade.symbol] += trade.qty;
        } else {
            cash += trade.price * trade.qty;
            positions[trade.symbol] -= trade.qty;
        }

        // 按日期聚合
        std::tm* tm = localtime(&trade.time);
        tm->tm_hour = 0;
        tm->tm_min = 0;
        tm->tm_sec = 0;
        time_t date = mktime(tm);

        // 计算当日净值
        double nav = cash;
        for (const auto& [sym, qty] : positions) {
            if (qty > 0) {
                nav += qty * trade.price;
            }
        }
        dailyNav[date] = nav;
    }

    // 过滤时间范围
    for (const auto& [date, nav] : dailyNav) {
        if (date >= start && date <= end) {
            result.dates.push_back(date);
            result.values.push_back(nav);
        }
    }

    return result;
}

// ═══════════════════════════════════════════════════════════
//  决策管理
// ═══════════════════════════════════════════════════════════

int BrokerSubSystem::AddDecision(const String& strategy, symbol_t symbol, DecisionAction action,
                                 int64_t quantity, double price, int epoch,
                                 const String& asOf) {
    std::lock_guard<std::mutex> lock(_decisionMtx);

    DecisionRecord rec{};
    rec._id = ++_decisionIdCounter;
    rec._symbol = symbol;
    rec._action = action;
    rec._is_open = (decision_to_flag(action) == 0);
    rec._quantity = quantity;
    rec._price = price;
    rec._epoch = epoch;
    // 归属日优先：日终回放的 as-of 是模拟交易日（如 "2025-01-15"），空则退回墙钟。
    // FromStr 解析失败返回 -1，同样退回墙钟。
    // decisions 表按 timestamp 的日期过滤，必须与 DecisionSet._asOf 对齐，
    // 否则报表/接口按归属日查不到这条决策。
    time_t asOfTs = asOf.empty() ? -1 : FromStr(asOf, "%Y-%m-%d");
    rec._timestamp = (asOfTs > 0) ? asOfTs : time(nullptr);
    rec._executed = false;
    rec._executed_quantity = 0;
    rec._executed_price = 0;
    rec._closed = false;
    rec._reserved = 0;
    rec._strategy = strategy;

    _todayDecisions.push_back(rec);

    // 持久化到 DuckDB
    DecisionDB::instance().insertDecision(rec);

    INFO("[Broker] Decision added: id={} {} {} {} qty={} price={:.2f}",
         rec._id, strategy, decision_action_label(action),
         get_symbol(symbol), quantity, price);

    return rec._id;
}

// 把进程内已执行/已确认的状态合并进 DuckDB 查询结果
Vector<DecisionRecord> BrokerSubSystem::MergeDecisionState(Vector<DecisionRecord> records) {
    if (records.empty()) return records;

    std::lock_guard<std::mutex> lock(_decisionMtx);
    for (auto& dbRec : records) {
        for (const auto& memRec : _todayDecisions) {
            if (memRec._id == dbRec._id) {
                if (memRec._executed) {
                    dbRec._executed = true;
                    dbRec._executed_quantity = memRec._executed_quantity;
                    dbRec._executed_price = memRec._executed_price;
                }
                if (memRec._closed) {
                    dbRec._closed = true;
                }
                break;
            }
        }
    }
    return records;
}

Vector<DecisionRecord> BrokerSubSystem::GetDecisions(const String& date) {
    // 优先从 DuckDB 查询（支持历史日期）
    auto records = DecisionDB::instance().queryByDate(date);

    // 仅当查询当日且 DuckDB 无数据时，才 fallback 到内存
    if (records.empty()) {
        if (date == ToString(Now(), "%Y-%m-%d")) {
            std::lock_guard<std::mutex> lock(_decisionMtx);
            return _todayDecisions;
        }
        return {};
    }

    // 合并：内存中已执行/已确认的决策更新 DuckDB 结果
    return MergeDecisionState(std::move(records));
}

// 最新归属日的一批决策（GET /trade/decisions 不带日期时走这里）
Vector<DecisionRecord> BrokerSubSystem::GetLatestDecisions(String* outDate) {
    String latest = DecisionDB::instance().queryLatestDate();
    if (!latest.empty()) {
        auto records = DecisionDB::instance().queryByDate(latest);
        if (!records.empty()) {
            if (outDate) *outDate = latest;
            return MergeDecisionState(std::move(records));
        }
    }

    // 库里没有（刚启动、落库失败等）→ 退回进程内缓存
    std::lock_guard<std::mutex> lock(_decisionMtx);
    if (outDate && !_todayDecisions.empty()) {
        *outDate = ToString(_todayDecisions.back()._timestamp, "%Y-%m-%d");
    }
    return _todayDecisions;
}

bool BrokerSubSystem::MarkDecisionExecuted(int id, int64_t exec_qty, double exec_price) {
    {
        std::lock_guard<std::mutex> lock(_decisionMtx);
        for (auto& rec : _todayDecisions) {
            if (rec._id == id) {
                rec._executed = true;
                rec._executed_quantity = exec_qty;
                rec._executed_price = exec_price;
                return DecisionDB::instance().markExecuted(id, exec_qty, exec_price);
            }
        }
    }
    // 不在内存中（服务重启后残留决策），直接更新 DuckDB
    return DecisionDB::instance().markExecuted(id, exec_qty, exec_price);
}

bool BrokerSubSystem::MarkDecisionClosed(int id) {
    // 先确认决策在 DuckDB 中真实存在。内存 _todayDecisions 可能是
    // 已删除策略的残留（deleteByStrategy 只删库），不能作为存在性依据。
    std::string strategy;
    symbol_t symbol;
    time_t timestamp;
    bool hasInfo = DecisionDB::instance().queryDecisionInfo(id, strategy, symbol, timestamp);

    if (!hasInfo) {
        // 库里没有：顺手剔除内存残留，避免它继续被 GetDecisions 的兜底返回
        {
            std::lock_guard<std::mutex> lock(_decisionMtx);
            std::erase_if(_todayDecisions,
                          [id](const DecisionRecord& r) { return r._id == id; });
        }
        return false;
    }

    if (!DecisionDB::instance().markClosed(id)) {
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(_decisionMtx);
        for (auto& rec : _todayDecisions) {
            if (rec._id == id) {
                rec._closed = true;
                break;
            }
        }
    }

    // 同步删除对应的 daily_position 记录。
    // 用决策自身的日期而不是 Now()：跨日关闭历史决策时才能删对行。
    time_t date = DateOnly(timestamp);
    DecisionDB::instance().deleteDailyPosition(strategy, symbol, date);
    INFO("[Broker] MarkDecisionClosed: deleted daily_position for {} {} on {}",
         strategy, get_symbol(symbol), ToString(date, "%Y-%m-%d"));
    return true;
}

int BrokerSubSystem::ClearDecisions(const String& date) {
    {
        std::lock_guard<std::mutex> lock(_decisionMtx);
        _todayDecisions.clear();
    }
    return DecisionDB::instance().clearByDate(date);
}

int BrokerSubSystem::PurgeStrategyDecisions(const String& strategy) {
    std::lock_guard<std::mutex> lock(_decisionMtx);
    size_t before = _todayDecisions.size();
    std::erase_if(_todayDecisions,
                  [&strategy](const DecisionRecord& r) { return strategy == r._strategy; });
    int removed = static_cast<int>(_todayDecisions.size() - before);
    if (removed > 0) {
        INFO("[Broker] Purged {} in-memory decision(s) for deleted strategy '{}'",
             removed, strategy);
    }
    return removed;
}

TradeReport BrokerSubSystem::SimulateFill(symbol_t symbol, int64_t quantity, double price, TradeAction side) {
    TradeReport report{};
    report._status = OrderStatus::OrderSuccess;
    report._side = (side == TradeAction::BUY) ? 0 : 1;
    report._flag = 0;
    report._quantity = static_cast<int>(quantity);
    report._price = price;
    report._trade_amount = quantity * price;
    report._time = time(nullptr);

    // 构造 OrderContext 写入 _historyTrades（与策略成交同路径）
    OrderContext ctx{};
    ctx._order._symbol = symbol;
    ctx._order._volume = static_cast<uint32_t>(quantity);
    ctx._order._price = price;
    ctx._order._side = report._side;
    ctx._order._flag = 0;
    ctx._order._time = report._time;
    ctx._trades._symbol = symbol;
    ctx._trades._reports.push_back(report);
    ctx._strategy_hash = std::hash<String>{}("_custom_");
    ctx._backtest_run_id = 0;
    ctx._running_type = static_cast<uint8_t>(_server->GetRunningMode());

    RecordTrade(ctx);

    INFO("[Broker] SimulateFill: {} {} qty={} price={:.2f}",
         (side == TradeAction::BUY) ? "BUY" : "SELL",
         get_symbol(symbol), quantity, price);

    return report;
}

// ═══════════════════════════════════════════════════════════
//  手动成交回报（OrderDesk 回写路径）
// ═══════════════════════════════════════════════════════════

namespace {
// 计算当日零点 Unix 时间戳（本地时区）
time_t TodayMidnight() {
    time_t now = time(nullptr);
    struct tm tm_val;
#ifdef _WIN32
    localtime_s(&tm_val, &now);
#else
    localtime_r(&now, &tm_val);
#endif
    tm_val.tm_hour = 0;
    tm_val.tm_min = 0;
    tm_val.tm_sec = 0;
    return mktime(&tm_val);
}
} // anonymous namespace

bool BrokerSubSystem::RecordManualFill(const String& strategy,
                                       symbol_t symbol,
                                       DecisionAction action,
                                       int64_t quantity,
                                       double price,
                                       int decisionId,
                                       double commissionRate,
                                       double slippageRate) {
    if (quantity <= 0 || price <= 0) {
        WARN("[Broker] RecordManualFill: invalid qty={} price={}", quantity, price);
        return false;
    }

    // 1) 构造账本成交记录
    const bool isBuy = (action == DecisionAction::OpenLong || action == DecisionAction::CloseShort);
    double marginRatio = 1.0;
    if (auto* capital = GetStrategyCapital(strategy)) {
        marginRatio = capital->getMarginConfig()._initialMarginRatio;
    }

    LedgerFill fill;
    fill._symbol = symbol;
    fill._quantity = isBuy ? quantity : -quantity;
    fill._price = price;
    fill._commissionRate = commissionRate;
    fill._slippageRate = slippageRate;
    fill._marginRatio = marginRatio;
    fill._time = time(nullptr);
    switch (action) {
        case DecisionAction::OpenLong:
            fill._isMargin = marginRatio < 1.0;
            fill._marginRatio = fill._isMargin ? marginRatio : 1.0;
            break;
        case DecisionAction::OpenShort:
            fill._isShortSell = true;
            fill._marginRatio = marginRatio;
            break;
        case DecisionAction::CloseShort:
            fill._isShortCover = true;
            break;
        case DecisionAction::CloseLong:
            break;
    }

    // 2) 写入账本：现金、持仓、两融敞口
    const double cashDelta = _ledger.ApplyFill(strategy, fill);

    // 3) DecisionDB 关联已执行
    if (decisionId > 0) {
        MarkDecisionExecuted(decisionId, quantity, price);
    }

    // 4) DailyPosition UPSERT（当日持仓快照）
    DailyPositionRecord dp{};
    dp.strategy = strategy;
    dp.symbol = symbol;
    dp.date = TodayMidnight();
    dp.position = _ledger.GetQuantity(strategy, symbol);
    dp.close_price = price;
    DecisionDB::instance().insertDailyPosition(dp);

    // 5) 持久化账本
    PersistLedger();

    INFO("[Broker] RecordManualFill: {} {} {} qty={} price={:.2f} netDelta={:.0f} decisionId={}",
         strategy, isBuy ? "BUY" : "SELL", get_symbol(symbol),
         quantity, price, cashDelta, decisionId);

    return true;
}

int64_t BrokerSubSystem::GetHoldingQuantity(const String& strategy, symbol_t symbol) {
    return _ledger.GetQuantity(strategy, symbol);
}
