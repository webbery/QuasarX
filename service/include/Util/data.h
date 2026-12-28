#pragma once
#include "std_header.h"
#include "KBarBuilder.h"

/// 缺失值填充策略
enum class FillMethod {
    None,           // 不对齐时直接跳过（截断到共同长度）
    ForwardFill,    // 前向填充：用上一个已知值填充
    BackwardFill,   // 后向填充：用下一个已知值填充
    Linear,         // 线性插值
    ZeroFill        // 零填充
};

/// 复权类型
enum class AdjType : int {
    HFQ = 0,   // 后复权（指标计算/分析用）
    None  = 1, // 不复权（原始价格/撮合用）
};

/// 解析填充策略字符串
FillMethod parseFillMethod(const String& str);

/// 字符串表示
String toString(FillMethod method);

/// 解析频率字符串到 BarFreq 枚举
BarFreq parseBarFreq(const String& str);

/// BarFreq 转字符串
String toString(BarFreq freq);

// === 宏观序列目录 ===

/// 宏观序列标识（一个指标可能含多条序列，如 treasury_yield 含 4 条 FRED 曲线）
enum class MacroSeriesId {
    None = 0,        // 单序列指标（如 china/m2）
    SOFR,
    DGS2, DGS5, DGS10, DGS30,
    T10Y2Y, T10Y3M,
    DEXCHUS, DEXUSEU, DEXJPUS, DEXHKUS, DEXUSUK, DEXUSAL, DEXUSCA,
};

/// 宏观数据源
enum class MacroSource {
    None = 0,
    FRED,       // FRED API（美国）
    Akshare,    // akshare（中美）
};

/// 宏观数值单位（粗分类）
enum class MacroUnit {
    None = 0,
    Percent,    // 百分比
    Currency,   // 汇率
    Amount,     // 金额 / 数量类
    Index,      // 指数
    Ratio,      // 比值
};

/// 单条宏观序列的静态口径定义（目录条目）
///
/// 落库文本（series_id / 名称 / 单位 / 来源 / 频率）全部来自这份目录。
/// 发布滞后（_pubLagMonths）也只在这里维护 —— 表里不存滞后列，
/// 入库时按「统计日所在月的 1 号 + 滞后月数」算出可得日落库。
struct MacroSeriesDef {
    MacroSeriesId _id;        // 枚举标识
    const char* _country;     // 落库文本
    const char* _indicator;   // 落库文本
    const char* _seriesId;    // 落库文本；空 = 单序列指标
    const char* _name;        // 落库文本
    MacroSource _source;      // 枚举
    MacroUnit _unit;          // 枚举
    BarFreq _freq;            // 枚举（复用 Quote 的频率）
    int _pubLagMonths;        // 发布滞后（月数）
};

/// 宏观序列目录（频率 / 单位 / 来源 / 发布滞后的唯一事实来源）
const Vector<MacroSeriesDef>& macroSeriesCatalog();

/// 查目录条目：country + indicator + series_id。
/// series_id 为空时按「单序列指标」匹配；该指标在目录里只有一条记录时
/// 也返回它（源数据没带 series_id 的场景，如 usa/sofr → SOFR）。
const MacroSeriesDef* findMacroSeriesDef(const String& country,
                                         const String& indicator,
                                         const String& series_id = "");

/// series_key 规则：有 series_id → "{country}/{indicator}/{series_id}"；
/// 单序列指标 → "{country}/{indicator}"
String macroSeriesKey(const String& country,
                      const String& indicator,
                      const String& series_id = "");

/// 落库文本（与枚举一一对应）
const char* macroSourceText(MacroSource source);
const char* macroUnitText(MacroUnit unit);

/// 可得日：日频 = 统计日；月频 = 统计日所在月的 1 号 + 滞后月数
/// （月末 2026-08-31 + 2 个月 → 2026-10-01）
String macroAvailableDate(const String& stat_date, BarFreq freq, int pub_lag_months);

/// 解析出的序列口径
struct MacroSeriesInfo {
    String _seriesKey;
    String _country;
    String _indicator;
    String _seriesId;
    String _name;
    MacroSource _source = MacroSource::None;
    MacroUnit _unit = MacroUnit::None;
    BarFreq _freq = BarFreq::Day;
    int _pubLagMonths = 0;
};

/// 按目录口径解析序列：series_id 为空且指标只有一条目录记录时，
/// 采用该记录的 series_id（如 usa/sofr → SOFR）。
bool resolveMacroSeries(const String& country,
                        const String& indicator,
                        const String& series_id,
                        MacroSeriesInfo& out);

/// 一条待写入的宏观观测值
struct MacroObservation {
    String _seriesKey;
    String _statDate;       // 统计日 YYYY-MM-DD
    String _availableDate;  // 可得日 YYYY-MM-DD
    double _value = 0.0;
};

/// 宏观序列观测点（按可得日对齐用）
struct MacroPoint {
    String _avail;      // 可得日 YYYY-MM-DD
    double _value = 0.0;
};

/// 从宏观 CSV 加载一条序列，按可得日升序返回；series_id 非空时按行过滤
bool LoadMacroSeries(const String& db_path,
                     const String& country,
                     const String& indicator,
                     const String& series_id,
                     Vector<MacroPoint>& out,
                     String* err = nullptr);

/// 加载 M2 月度序列并计算同比（日历月位移 12 个月），按可得日升序返回
bool LoadM2Yoy(const String& db_path,
               Vector<MacroPoint>& out,
               String* err = nullptr);

/// 从 CSV 数据文件加载多列时间序列数据（无频率自适应）
Map<String, Vector<double>> LoadHistoryData(
    const String& symbol,
    const Vector<String>& fields,
    const String& start_date = "",
    const String& end_date = "",
    Vector<String>* out_dates = nullptr,
    FillMethod fill = FillMethod::None);

/// 从 CSV 数据文件加载多列时间序列数据（带频率自适应）
/// 优先加载 target_freq 对应的 CSV，若不存在则查找可用频率并聚合
/// @param symbol     标的代码 (symbol_t 类型)
/// @param fields     字段名列表 (close/open/high/low/volume/amount/turnover_rate)
/// @param start_date 起始日期 "YYYY-MM-DD"，空字符串表示从最早开始
/// @param end_date   结束日期 "YYYY-MM-DD"，空字符串表示到最新
/// @param target_freq 目标频率（如 Day 表示日线），BarFreq::Min1 表示不限制频率
/// @param adj        复权类型，默认 HFQ（后复权）
/// @param out_dates  输出日期序列（可选）
/// @param fill       填充策略，默认 None（截断到共同长度）
/// @return           map: field → 数据序列（已按 fill 策略对齐，必要时聚合）
Map<String, Vector<double>> LoadHistoryDataWithFreq(
    const symbol_t& symbol,
    const Vector<String>& fields,
    const String& start_date,
    const String& end_date,
    BarFreq target_freq,
    AdjType adj = AdjType::HFQ,
    Vector<String>* out_dates = nullptr,
    FillMethod fill = FillMethod::None);

/// 将低频率数据聚合到高频率（如 5m → 1d）
struct ResampledData {
    Map<String, Vector<double>> data;
    Vector<String> dates;
};
ResampledData ResampleToFrequency(
    const Map<String, Vector<double>>& source_data,
    const Vector<String>& source_dates,
    BarFreq source_freq,
    BarFreq target_freq,
    const Vector<String>& fields);

/// === 宏观经济数据获取 ===

bool FetchMacroData(
    const String& symbol,
    const String& db_path,
    Vector<String>& out_dates,
    Vector<double>& out_prices);

/// === DuckDB 数据管理共享工具 ===

namespace DataUtil {

/// 将 CSV 行写入临时文件，返回文件路径
/// 目录: {temp}/quasarx_test/{name}.csv
String WriteTempCsv(const std::vector<String>& csv_lines,
                         const String& name);

/// 删除临时 CSV 文件
void CleanupTempFile(const String& path);

/// 通用清理模式：按 table/symbol 粒度删除
/// delete_symbol_fn: (table, symbol) -> bool
/// drop_table_fn:    (table) -> bool
/// list_tables_fn:   () -> vector<string>
struct DBCleanupOps {
    std::function<bool(const String& table, const String& symbol)> delete_symbol;
    std::function<bool(const String& table)> drop_table;
    std::function<std::vector<String>()> list_tables;
};

/// 执行清理，返回 {success, message}
std::pair<bool, String> CleanupDBData(
    const String& table,
    const String& symbol,
    const DBCleanupOps& ops);

} // namespace DataUtil

/// === 标的 → QuoteDB 查询工具 ===

/// 根据标的代码 + 交易所，解析 QuoteDB 内部 symbol 和所在表名
struct UnderlyingQuoteInfo {
    String symbol;       ///< QuoteDB 内部格式 (如 "sh.510050")
    String table;        ///< QuoteDB 表名 (如 "etf_1d" / "stock_1d")
    double latest_close; ///< 最新收盘价 (QuoteDB 未初始化或无数据时为 0)
};

/// 从期权 underlying 代码 + exchange 解析 QuoteDB 查询信息
///
/// 自动判断 asset_type: is_etf(to_symbol(sym)) → etf_1d, 否则 → stock_1d
/// 同时从 QuoteDB 取最新收盘价 (getLatestClose)
///
/// underlying 可能是产品名 (如 "50ETF") 而非实际代码 ("510050")，
/// 传入 product 可启用 product→code 映射 (SSE: 50ETF→510050 等)
///
/// @param underlying  标的代码或产品名 (如 "510050" / "50ETF" / "000300")
/// @param exchange    交易所 ("SSE" / "SZSE" / "CFFEX")
/// @param product     期权品种名 (如 "50ETF"/"IO"), 用于 underlying 是产品名时反查代码
UnderlyingQuoteInfo ResolveUnderlying(const String& underlying, const String& exchange,
                                      const String& product = "");

/// === stock_1d 近端 bar 的口径基准 ===

/// 复权因子与成交量口径的基准：都从库里现存的序列取
struct RecentBars {
    String _lastDate;
    double _lastOpen = 0;
    double _lastClose = 0;
    double _lastAdjOpen = 0;
    double _lastAdjClose = 0;
    double _prevClose = 0;
    double _factorLast = 0;    ///< 最新一根有效 bar 的 adj_close/close
    double _factorMedian = 0;  ///< 近端有效 bar 的中位数
    double _turnRatio = 0;     ///< 近端 turnover/(volume*close) 中位数
    int _samples = 0;
};

/// 读某标的 stock_1d 最近若干根 bar（库里没有可用数据时返回 false）
bool LoadRecentBars(const symbol_t& sym, RecentBars& out);
