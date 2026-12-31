#pragma once
#include "std_header.h"
#include "Util/system.h"
#include "Util/datetime.h"
#include <ctime>
#include <future>
#include <functional>
#include <yas/serialize.hpp>
#include <yas/std_types.hpp>
#include <yas/std_traits.hpp>
#include <boost/unordered/concurrent_flat_map.hpp>
#include "Util/HolidayCalendar.h"

#define XTP_API     "xtp"   //
#define CTP_API     "ctp"   //
#define HX_API      "hx"   //
#define STOCK_HISTORY_SIM   "stock_hist_sim"
#define STOCK_REAL_SIM      "stock_real_sim"
#define ETF_HISTORY_SIM     "etf_hist_sim"
#define OPTION_HISTORY_SIM  "option_hist_sim"
#define FEATURE_HISTORY_SIM "feature_hist_sim"
#define FEATURE_REAL_SIM    "feature_real_sim"
#define TICKFLOW_QUOTE_API  "tickflow"

template <typename K, typename V>
using ConcurrentMap = boost::concurrent_flat_map<K, V>;

// 每只合约每秒最大总订单数
#define MAX_ORDER_PER_SECOND    16

#define REQUEST_POSITION      1
#define REQUEST_ASSET         2
#define REQUEST_ORDERS        3
#define REQUEST_ORDER         4

#define MAX_ORDER_SIZE  5
// 2级行情
#define MAX_ORDER_SIZE_LVL2  10

// 用户权限
enum class UserPermission : short {
    None = 0,   // 行情,无交易权限
    MainStock = 1,  // 主板股票
    StockOption = 2,    // 股票期权
    StockShort = 4,     // 融资融券
    Future = 8,         // 期货
    FutureOption = 16,  // 期货期权
    SecondStock = 32,   // 创业板股票
    SciTechStock = 64,  // 科创板股票
};

// 交易模式（T+0 / T+1）
enum class TradingMode : uint8_t {
    T0 = 0,  // T+0：当天买入可当天卖出（期货、可转债、美股）
    T1 = 1,  // T+1：当天买入次日才能卖出（A股股票）
};

struct OrderDetail {
  double _price;
};

enum class OrderType: char {
    Market, // 市价单(股票/期权)
    Limit,  // 限价单(股票/期权)
    Condition, // 条件单
    Stop,   // 止损单
    // 冰山订单
    // 最优五档成交剩余转撤销
    // 最优五档成交剩余转限价
    // 本方最优
    // 跨日委托
    // 立即成交剩余撤销
    // 
};

// 信用交易（融资融券）委托类型
// 与 Order._side 正交：_side 只区分买/卖，_creditType 决定走现金账户还是信用账户。
// 不扩 _side 的位宽是因为它已在绩效与成本计算里被大量 ==0/==1 比较。
enum class CreditOrderType : char {
    None,        // 现金账户
    MarginBuy,   // 融资买入
    ShortSell,   // 融券卖出
    CoverShort,  // 买券还券（平空）
    RepayCash,   // 直接还款
    PayInterest, // 还息
};
// 订单状态
enum class OrderStatus : char {
    OrderUnknow,
    OrderAccept,        // 报单录入成功
    OrderReject,        // 报单录入失败
    OrderPartSuccess,   // 报单部分成交
    OrderSuccess,       // 报单成交
    OrderFail,          // 报单失败
    CancelPartSuccess,  // 撤单部分成功
    CancelSuccess,      // 撤单成功
    CancelFail,         // 撤单失败
    PartSuccessCancel,  // 报单部分成交部分撤单
    OrderCached,        // 预埋单
    PrivilegeReject,    // 无权限
    NetInterrupt,       // 网络中断
};

// 订单有效期
enum OrderTimeValid : char {
    Today,  // 当日有效
    Future, // 指定日期有效
};

// 期权套保类型
enum class OptionHedge : char {
    Speculation,        // 投机
    Arbitrage,          // 套利
    Hedge,              // 套保
    Covered
};

struct Order {
    uint64_t _id;
    symbol_t _symbol;
    uint32_t _volume; //
    OrderType _type;
    // 买卖方向: 0 买入, 1 卖出
    unsigned char _side: 1;
    // 开平仓
    unsigned char _flag: 1;
    // 是否行权单
    bool _exec: 1;
    // 信用委托类型，默认现金账户
    CreditOrderType _creditType = CreditOrderType::None;
    OrderTimeValid _validTime;
    OptionHedge _hedge;
    OrderStatus _status;
    // 订单发起时间
    time_t _time;
    double _price;
    String _sysID; // 其他SDK数据的交易ID
};

struct TradeReport {
    OrderStatus _status;
    // 成交类型  OrderType
    char _type;
    char _side;
    // 开平仓: 0=开仓, 1=平仓
    char _flag;
    // 交易员代码
    Array<char, 7> _trader_code;
    int _quantity;
    //成交编号 其他SDK数据的交易ID
    String _sysID;
    // 成交价格
    double _price;
    // 成交时间
    time_t _time;
    // 成交总额
    double _trade_amount;
    
    // YAS_DEFINE_STRUCT_SERIALIZE("DealDetail", _number, _status, _price, _time);
};

String to_sse_string(symbol_t symbol, const TradeReport&);

struct TradeInfo {
    symbol_t _symbol;
    List<TradeReport> _reports;
    // YAS_DEFINE_STRUCT_SERIALIZE("DealInfo", _deals);
};

// 运行类型
enum class RuningType {
    Backtest,     // 本地回测模式
    Simualtion,   // 券商模拟盘
    Real,         // 实盘
    Shadow,       // 影子模式（只记录日志不下单）
};

// 策略根级 trade_mode：区分信号成交方式
enum class TradeMode : char {
    Current = 0,    // 当前交易日收盘价成交（默认）
    NextTrade = 1,  // 延迟到下一交易日成交
};

inline const char* tradeModeName(TradeMode mode) {
    return mode == TradeMode::NextTrade ? "NextTrade" : "Current";
}

// 交易元数据 - 使用位域优化内存
struct alignas(8) TransactionMeta {
    uint32_t strategy_hash;    // 策略名称的std::hash值 (4字节)
    run_id_t backtest_run_id;  // 回测运行ID，0表示非回测 (4字节)
    uint8_t running_type : 2;  // RuningType枚举：0=Backtest,1=Simualtion,2=Real
    uint8_t reserved    : 6;   // 保留位，用于对齐

    TransactionMeta() : strategy_hash(0), backtest_run_id(0), running_type(0), reserved(0) {}

    // 便捷构造函数
    TransactionMeta(uint32_t hash, run_id_t run_id, RuningType type)
        : strategy_hash(hash), backtest_run_id(run_id), running_type(static_cast<uint8_t>(type)), reserved(0) {}
};

struct Transaction {
    Order _order;
    TradeInfo _deal;
    TransactionMeta _meta;  // 交易元数据：策略、运行模式、回测ID

    Transaction() : _meta() {}

    Transaction(const Order& order, const TradeInfo& deal, const TransactionMeta& meta = TransactionMeta())
        : _order(order), _deal(deal), _meta(meta) {}
};


struct OrderContext {
  Order _order;
  // 订单交易结果
  TradeInfo _trades;
  // 订单元数据
  uint32_t _strategy_hash = 0;      // 策略名称的哈希值
  String _strategy_name;            // 策略名称
  run_id_t _backtest_run_id = 0;    // 回测运行ID，0表示非回测
  uint8_t _running_type : 2;        // RuningType枚举：0=Backtest,1=Simualtion,2=Real
  uint8_t _reserved : 6;            // 保留位

  // 订单结束标志
  std::atomic_bool _flag = false;
  // 订单成功标志
  std::atomic_bool _success = false;

  std::promise<bool> _promise;
  std::function<void (const TradeReport&)> _callback;

  OrderContext() : _running_type(0), _reserved(0) {}

  void Update(const TradeReport& report) {
    if (_callback) {
      _callback(report);
    }
  }

  // 获取交易元数据
  TransactionMeta GetMeta() const {
    return TransactionMeta(_strategy_hash, _backtest_run_id, static_cast<RuningType>(_running_type));
  }

  // 设置策略信息
  void SetStrategyInfo(const String& strategy_name, run_id_t backtest_id, RuningType run_type) {
    _strategy_hash = std::hash<String>{}(strategy_name);
    _strategy_name = strategy_name;
    _backtest_run_id = backtest_id;
    _running_type = static_cast<uint8_t>(run_type);
  }
};

// 佣金相关信息
struct FeeInfo {

};

// 合约信息结构
struct SymbolInfo {
    String _code;           // 6 位代码
    String _name;           // 合约名称
    ExchangeName _exchange; // 交易所
    char _type;             // 合约类型 (AStock/ETF/Option 等)
    char _market;           // 市场板块 (主板/创业板/科创板等)
    String _expireDate;     // 到期日 (期权/期货)
    String _deliveryDate;   // 交割日 (期权)
    float _strike;          // 行权价 (期权)

    SymbolInfo() : _exchange(MT_Unknow), _type(0), _market(0), _strike(0.0f) {}
};

#define GET_SYMBOL(context) context->_order._symbol

template<>
class fmt::formatter<Order>
{
public:
    constexpr auto parse(auto & context) {
        return context.begin();
    }

    auto format(const Order& order, auto &context) const {
        String ot("Market");
        return fmt::format_to(context.out(), "Order[TYPE:{} NUMNER:{}]", ot, order._volume);
    }
};

template<>
class fmt::formatter<TradeReport>
{
public:
    constexpr auto parse(auto& context) {
        auto it = context.begin(), end = context.end();
        return it;
    }

    auto format(const TradeReport& deal, auto &context) const {
        return fmt::format_to(context.out(), "TradeReport[{} NUMBER:{} PRICE:{}]",
            ToString(deal._time), deal._quantity, deal._price);
    }
};

template<>
class fmt::formatter<TradeInfo>
{
public:
    constexpr auto parse(auto& context) {
        auto it = context.begin(), end = context.end();
        return it;
    }

    auto format(const TradeInfo& info, auto& context) const {
        return fmt::format_to(context.out(), "TradeInfo[{} :{}]",
            get_symbol(info._symbol), info._reports);
    }
};

using OrderList = List<Order>;

enum ExchangeType {
    EX_XTP,
    EX_CTP,
    EX_HX,
    EX_STOCK_HIST_SIM,
    EX_STOCK_REAL_SIM,
    EX_FUTURE_HIST_SIM,
    EX_FUTURE_REAL_SIM,
    EX_TICKFLOW_QUOTE,
    EX_ETF_HIST_SIM,
    EX_OPTION_HIST_SIM,
    EX_Unknow
};

enum class SecurityType: char {
    Stock,
    Option,
    Future,
    Count,
};


struct ExchangeInfo {
  char _productID[16];
  char _local_addr[16];
  char _quote_addr[16];   // 对于仿真环境,该参数为行情数据存储路径
  int _quote_port;        // 对于仿真环境,表示仿真类型:1 - A股，2 - 期货
  char _default_addr[16];
  int _stock_port;
  char _option_addr[16];
  int _option_port;
  char _username[32];
  char _passwd[32];

  char _account[32];    // 资金账号
  char _accpwd[32];     // 资金密码
  // 监管相关
  int _localPort;
};

// 交易手续费
struct alignas(8) Commission {
public:
    bool _valid: 1;   
    bool _status: 1; // 是否有效
    /// 买卖方向
    bool _direction: 1;
    // 费率类型: 0-按金额收取比例 1-按面值收取比例 2-按笔收取金额
    char _type: 5;
    float _stamp;
    float _min;
    double _max;
    double _ration;
};

struct alignas(4) order_id {
  uint32_t _id;
  char _sysID[26];
  char _error;
  char _type;   // 0-股票 1-期权 2-期货

  order_id():_id(0), _error(0), _type(0){memset(_sysID, 0, sizeof(_sysID));}
};

struct AccountAsset {
  double total_asset;
  ///可用资金
  double buying_power;
};

inline bool operator < (order_id left, order_id right) {
  return left._id < right._id;
}

struct QuoteInfo {
  symbol_t _symbol;
  time_t _time = 0;
  double _open;
  double _close;
  // 后复权价格（指标/XGBoost 默认用；回测从 _csvs HFQ 取，实盘/日终从复权因子换算）
  double _adj_open = 0.0;
  double _adj_close = 0.0;
  double _adj_high = 0.0;
  double _adj_low = 0.0;

  uint64_t _volume;
  double _value;
  uint64_t _amount;   // 成交额（元）

  double _high;
  double _low;

  double _upper;
  double _lower;

  std::array<double, MAX_ORDER_SIZE_LVL2> _bidPrice;
  std::array<uint64_t, MAX_ORDER_SIZE_LVL2> _bidVolume;

  std::array<double, MAX_ORDER_SIZE_LVL2> _askPrice;
  std::array<uint64_t, MAX_ORDER_SIZE_LVL2> _askVolume;

  char _source;   // 数据源
  char _confidence;// 置信度 0-100

  YAS_DEFINE_STRUCT_SERIALIZE("QuoteInfo", _symbol, _time, _open, _close,
    _adj_open, _adj_close, _adj_high, _adj_low, _volume, _value, _amount, _high, _low, _bidPrice, _bidVolume, _askPrice, _askVolume,
    _source, _confidence, _upper, _lower);
};

/// 原始价（不复权）：收盘价优先，其次开盘价；都不可用返回 0
///
/// 口径约定：context 里 "<sym>.close" 序列写的是复权价（QuoteNode 写 quote._adj_close），
/// 而持仓成本 pos._price / 撮合成交价是原始价。凡是要与持仓成本、成交价放在一起用的
/// 价格都必须走原始价口径，否则除权日附近会算错。
inline double raw_price(const QuoteInfo& q) {
  if (q._close > 0) return q._close;
  if (q._open > 0) return q._open;
  return 0.0;
}

/// 复权因子（复权价 / 原始价）：把原始价换算到复权口径；不可用返回 1.0（等价于不复权）
inline double adj_factor(const QuoteInfo& q) {
  if (q._close > 0 && q._adj_close > 0) return q._adj_close / q._close;
  return 1.0;
}

namespace fmt {
  template <>
  struct formatter<QuoteInfo> {
      constexpr auto parse(format_parse_context& ctx) {
          auto it = ctx.begin();
          return it; // 返回解析结束位置
      }

      //
      template <typename FormatContext>
      auto format(const QuoteInfo& quote, FormatContext& ctx) const {
          return format_to(ctx.out(), "Quote[symbol:{} open:{:.4f} close:{:.4f} high:{:.4f} low:{:.4f} volume:{}]",
            get_symbol(quote._symbol), quote._open, quote._close, quote._high, quote._low, quote._volume);
      }
  };
}


class Server;

struct QuoteFilter {
  Set<String> _symbols;
};

enum class AccountType {
  MAIN,       // 主帐号
  CANDIDATE,  // 备用帐号
  ACCOUNT_COUNT
};

class ExchangeInterface {
public:
  ExchangeInterface(Server* server):_server(server), _enableOrder(true) {}
  virtual ~ExchangeInterface() {}

  virtual const char* Name() = 0;

  virtual bool Init(const ExchangeInfo& handle) = 0;

  virtual void SetFilter(const QuoteFilter& filter) = 0;

  // 增量订阅管理（策略驱动，默认空实现）
  virtual void AddSymbols(const Set<String>& symbols) {}
  virtual void RemoveSymbols(const Set<String>& symbols) {}

  virtual bool Release() = 0;

  virtual bool Login(AccountType t = AccountType::MAIN) = 0;
  virtual bool IsLogin() = 0;

  virtual void Logout(AccountType t = AccountType::MAIN) = 0;

  virtual bool GetSymbolExchanges(List<Pair<String, ExchangeName>>& info) = 0;

  /**
   * @brief 获取指定策略的可用资金
   * @param run_id 策略运行 ID，用于区分不同的策略实例（回测/实盘）
   * @return 可用资金金额
   */
  virtual double GetAvailableFunds(run_id_t run_id) = 0;

  virtual bool GetPosition(AccountPosition&) = 0;

  virtual AccountAsset GetAsset() = 0;
  
  /**
   * @brief 提交订单
   * @param run_id 策略运行 ID，用于区分不同的策略实例（回测/实盘）
   * @param symbol 合约标的
   * @param order 订单上下文
   * @return 订单 ID，失败时返回错误码
   */
  virtual order_id AddOrder(run_id_t run_id, const symbol_t& symbol, OrderContext* order) = 0;

  virtual void OnOrderReport(order_id id, const TradeReport& report) = 0;

  virtual Boolean CancelOrder(order_id id, OrderContext* order) = 0;
  // 获取当前尚未完成的所有订单
  virtual bool GetOrders(SecurityType type, OrderList& ol) = 0;
  // 查询订单
  virtual bool GetOrder(const String& sysID, Order& ol) = 0;
  // 设置是否允许报单
  virtual void EnableInsertOrder(bool isEnable) {
      _enableOrder = isEnable;
  }
  virtual bool GetEnableOrderStatus() {
      return _enableOrder;
  }

  virtual void QueryQuotes() = 0;

  virtual void StopQuery() = 0;

  virtual QuoteInfo GetQuote(symbol_t symbol) = 0;

  virtual bool GetCommission(symbol_t symbol, List<Commission>& comms) = 0;
  // 权限查询
  virtual Boolean HasPermission(symbol_t symbol) = 0;
  // 换日时，重置各种限流参数等操作
  virtual void Reset() = 0;
  // type = 1-表示每日下单上限 2-表示每秒下单上限 3-表示每秒撤单上限
  virtual int GetStockLimitation(char type) = 0;
  // 设置订单上限，如果超过最大上限则返回失败，如果limitation设置为0则约定按最大值设置
  virtual bool SetStockLimitation(char type, int limitation) = 0;

  virtual void GetFee(FeeInfo& fee, symbol_t symbol={}) = 0;

  // 获取回测/执行进度 (0.0 - 1.0)
  virtual double Progress() { return 0.0; }

  // ============ 合约信息查询接口 ============

  // 获取所有股票符号列表
  virtual bool GetAllStockSymbols(List<SymbolInfo>& symbols) {
      return false;
  }

  // 获取所有基金符号列表
  virtual bool GetAllFundSymbols(List<SymbolInfo>& symbols) {
      return false;
  }

  // 获取所有期权符号列表
  virtual bool GetAllOptionSymbols(List<SymbolInfo>& symbols) {
      return false;
  }

  // 根据代码查询单个合约信息
  virtual SymbolInfo GetSymbolInfo(const String& code) {
      return SymbolInfo{};
  }

  // 刷新符号列表 (每日开盘前调用)
  virtual void RefreshSymbolList() {}

  Server* GetHandle() { return _server; }
  // 设置工作时间段
  void SetWorkingRange(char start_hour, char stop_hour, char start_minute, char stop_minute) {
    _range.emplace_back(WorkingRange{start_hour, start_minute, stop_hour, stop_minute});
  }

  bool IsWorking(time_t tick) {
    if (_range.empty())
      return true;
    for (auto& item: _range) {
      if (IsInTimeRange(tick, item._start_hour, item._stop_hour, item._start_minute, item._stop_minute))
        return true;
    }
    return false;;
  }

  // A 股法定节假日判断；日历未加载当前年份时 isHoliday 返回 false（视为非假日）
  bool IsHoliday(time_t tick) {
    struct tm tm_buf{};
#ifdef _WIN32
    localtime_s(&tm_buf, &tick);
#else
    localtime_r(&tick, &tm_buf);
#endif
    return HolidayCalendar::instance().isHoliday(1900 + tm_buf.tm_year, 1 + tm_buf.tm_mon, tm_buf.tm_mday);
  }
protected:
  Server* _server;

  struct WorkingRange {
    char _start_hour;
    char _start_minute;
    char _stop_hour;
    char _stop_minute;
  };
  Vector<WorkingRange> _range;

  QuoteFilter _filter;
  bool _enableOrder;    // 是否允许报单
};