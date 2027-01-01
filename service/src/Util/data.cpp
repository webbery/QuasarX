#include "Util/data.h"
#include "Util/QuoteDB.h"
#include "Util/FinanceDB.h"
#include "Util/PythonRunner.h"
#include "Util/datetime.h"
#include "Util/log.h"
#include "Util/string_algorithm.h"
#include "Util/system.h"
#include "Data/DownloadBase.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <spdlog/spdlog.h>

// === FillMethod 解析 ===
FillMethod parseFillMethod(const String& str) {
    if (str == "forward" || str == "ffill") return FillMethod::ForwardFill;
    if (str == "backward" || str == "bfill") return FillMethod::BackwardFill;
    if (str == "linear" || str == "interp") return FillMethod::Linear;
    if (str == "zero" || str == "zero_fill") return FillMethod::ZeroFill;
    return FillMethod::None;
}

String toString(FillMethod method) {
    switch (method) {
        case FillMethod::None:         return "none";
        case FillMethod::ForwardFill:  return "forward";
        case FillMethod::BackwardFill: return "backward";
        case FillMethod::Linear:       return "linear";
        case FillMethod::ZeroFill:     return "zero";
    }
    return "unknown";
}

// === BarFreq 解析 ===

BarFreq parseBarFreq(const String& str) {
    String lower = str;
    std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
    if (lower == "1m" || lower == "min1") return BarFreq::Min1;
    if (lower == "5m" || lower == "min5") return BarFreq::Min5;
    if (lower == "15m" || lower == "min15") return BarFreq::Min15;
    if (lower == "30m" || lower == "min30") return BarFreq::Min30;
    if (lower == "1h" || lower == "hour1") return BarFreq::Hour1;
    if (lower == "2h" || lower == "hour2") return BarFreq::Hour2;
    if (lower == "4h" || lower == "hour4") return BarFreq::Hour4;
    if (lower == "1d" || lower == "day" || lower == "daily") return BarFreq::Day;
    if (lower == "1w" || lower == "week" || lower == "weekly") return BarFreq::Week;
    if (lower == "1M" || lower == "month" || lower == "monthly") return BarFreq::Month;
    return BarFreq::Day;  // 默认日线
}

String toString(BarFreq freq) {
    switch (freq) {
        case BarFreq::Min1:  return "1m";
        case BarFreq::Min5:  return "5m";
        case BarFreq::Min15: return "15m";
        case BarFreq::Min30: return "30m";
        case BarFreq::Hour1: return "1h";
        case BarFreq::Hour2: return "2h";
        case BarFreq::Hour4: return "4h";
        case BarFreq::Day:   return "1d";
        case BarFreq::Week:  return "1w";
        case BarFreq::Month: return "1M";
    }
    return "unknown";
}

// === 宏观序列目录 ===

// 落库文本（与枚举一一对应）
static const char* const MACRO_SOURCE_TEXT[] = {"", "FRED", "Akshare"};
static const char* const MACRO_UNIT_TEXT[] = {"", "Percent", "Currency", "Amount", "Index", "Ratio"};

const char* macroSourceText(MacroSource source) {
    auto idx = static_cast<size_t>(source);
    return idx < sizeof(MACRO_SOURCE_TEXT) / sizeof(MACRO_SOURCE_TEXT[0])
               ? MACRO_SOURCE_TEXT[idx] : "";
}

const char* macroUnitText(MacroUnit unit) {
    auto idx = static_cast<size_t>(unit);
    return idx < sizeof(MACRO_UNIT_TEXT) / sizeof(MACRO_UNIT_TEXT[0])
               ? MACRO_UNIT_TEXT[idx] : "";
}

// 序列目录：频率 / 单位 / 来源 / 发布滞后的唯一事实来源
//
// 滞后的口径依据：
//   M2      月末余额，10 月中旬才公布 8 月数 → 2 个月
//   月度指标 次月中旬公布上月数 → 1 个月
//   日频指标 当日可得 → 0
//   LPR     每月 20 日公布当月利率（按日定价）→ 日频、0
static const Vector<MacroSeriesDef> MACRO_SERIES_CATALOG = {
    // === 美国 · FRED（日频）===
    {MacroSeriesId::SOFR,     "usa", "sofr",           "SOFR",     "SOFR 担保隔夜融资利率",      MacroSource::FRED, MacroUnit::Percent,  BarFreq::Day,   0},
    {MacroSeriesId::DGS2,     "usa", "treasury_yield", "DGS2",     "2年期美国国债收益率",        MacroSource::FRED, MacroUnit::Percent,  BarFreq::Day,   0},
    {MacroSeriesId::DGS5,     "usa", "treasury_yield", "DGS5",     "5年期美国国债收益率",        MacroSource::FRED, MacroUnit::Percent,  BarFreq::Day,   0},
    {MacroSeriesId::DGS10,    "usa", "treasury_yield", "DGS10",    "10年期美国国债收益率",       MacroSource::FRED, MacroUnit::Percent,  BarFreq::Day,   0},
    {MacroSeriesId::DGS30,    "usa", "treasury_yield", "DGS30",    "30年期美国国债收益率",       MacroSource::FRED, MacroUnit::Percent,  BarFreq::Day,   0},
    {MacroSeriesId::T10Y2Y,   "usa", "treasury_spread", "T10Y2Y",  "10年期-2年期国债利差",       MacroSource::FRED, MacroUnit::Percent,  BarFreq::Day,   0},
    {MacroSeriesId::T10Y3M,   "usa", "treasury_spread", "T10Y3M",  "10年期-3个月国债利差",       MacroSource::FRED, MacroUnit::Percent,  BarFreq::Day,   0},
    {MacroSeriesId::DEXCHUS,  "usa", "fx_rate",        "DEXCHUS",  "美元兑人民币",               MacroSource::FRED, MacroUnit::Currency, BarFreq::Day,   0},
    {MacroSeriesId::DEXUSEU,  "usa", "fx_rate",        "DEXUSEU",  "美元兑欧元",                 MacroSource::FRED, MacroUnit::Currency, BarFreq::Day,   0},
    {MacroSeriesId::DEXJPUS,  "usa", "fx_rate",        "DEXJPUS",  "美元兑日元",                 MacroSource::FRED, MacroUnit::Currency, BarFreq::Day,   0},
    {MacroSeriesId::DEXHKUS,  "usa", "fx_rate",        "DEXHKUS",  "美元兑港元",                 MacroSource::FRED, MacroUnit::Currency, BarFreq::Day,   0},
    {MacroSeriesId::DEXUSUK,  "usa", "fx_rate",        "DEXUSUK",  "美元兑英镑",                 MacroSource::FRED, MacroUnit::Currency, BarFreq::Day,   0},
    {MacroSeriesId::DEXUSAL,  "usa", "fx_rate",        "DEXUSAL",  "美元兑澳元",                 MacroSource::FRED, MacroUnit::Currency, BarFreq::Day,   0},
    {MacroSeriesId::DEXUSCA,  "usa", "fx_rate",        "DEXUSCA",  "美元兑加元",                 MacroSource::FRED, MacroUnit::Currency, BarFreq::Day,   0},
    // === 美国 · akshare（月度）===
    {MacroSeriesId::None, "usa", "cpi",               "", "美国消费者物价指数(CPI)",   MacroSource::Akshare, MacroUnit::Index,    BarFreq::Month, 1},
    {MacroSeriesId::None, "usa", "unemployment",      "", "美国失业率",                MacroSource::Akshare, MacroUnit::Percent,  BarFreq::Month, 1},
    {MacroSeriesId::None, "usa", "nonfarm",           "", "美国非农就业人数",          MacroSource::Akshare, MacroUnit::Amount,   BarFreq::Month, 1},
    {MacroSeriesId::None, "usa", "gdp",               "", "美国国内生产总值(GDP)",      MacroSource::Akshare, MacroUnit::Amount,   BarFreq::Month, 1},
    {MacroSeriesId::None, "usa", "interest_rate",     "", "美国联邦基金利率",          MacroSource::Akshare, MacroUnit::Percent,  BarFreq::Month, 1},
    {MacroSeriesId::None, "usa", "consumer_confidence","", "美国消费者信心指数",        MacroSource::Akshare, MacroUnit::Index,    BarFreq::Month, 1},
    {MacroSeriesId::None, "usa", "housing_starts",    "", "美国新屋开工总数",          MacroSource::Akshare, MacroUnit::Amount,   BarFreq::Month, 1},
    // === 中国 · akshare ===
    // M2 月末余额，10 月中旬才公布 8 月数 → 滞后 2 个月
    {MacroSeriesId::None, "china", "m2",                    "", "中国广义货币供应(M2)",        MacroSource::Akshare, MacroUnit::Amount,   BarFreq::Month, 2},
    {MacroSeriesId::None, "china", "cpi",                   "", "中国居民消费价格指数(CPI)",  MacroSource::Akshare, MacroUnit::Index,    BarFreq::Month, 1},
    {MacroSeriesId::None, "china", "ppi",                   "", "中国工业生产者出厂价格指数(PPI)", MacroSource::Akshare, MacroUnit::Index,  BarFreq::Month, 1},
    {MacroSeriesId::None, "china", "gdp",                   "", "中国国内生产总值(GDP)",       MacroSource::Akshare, MacroUnit::Amount,   BarFreq::Month, 2},
    {MacroSeriesId::None, "china", "pmi",                   "", "中国采购经理人指数(PMI)",     MacroSource::Akshare, MacroUnit::Index,    BarFreq::Month, 1},
    {MacroSeriesId::None, "china", "social_financing",      "", "中国社会融资规模",           MacroSource::Akshare, MacroUnit::Amount,   BarFreq::Month, 1},
    {MacroSeriesId::None, "china", "unemployment",          "", "中国城镇调查失业率",         MacroSource::Akshare, MacroUnit::Percent,  BarFreq::Month, 1},
    {MacroSeriesId::None, "china", "trade",                 "", "中国进出口贸易差额",         MacroSource::Akshare, MacroUnit::Amount,   BarFreq::Month, 1},
    {MacroSeriesId::None, "china", "retail_sales",          "", "中国社会消费品零售总额",     MacroSource::Akshare, MacroUnit::Percent,  BarFreq::Month, 1},
    {MacroSeriesId::None, "china", "industrial_production", "", "中国工业增加值同比",         MacroSource::Akshare, MacroUnit::Percent,  BarFreq::Month, 1},
    {MacroSeriesId::None, "china", "fixed_asset_investment","", "中国固定资产投资",           MacroSource::Akshare, MacroUnit::Percent,  BarFreq::Month, 1},
    // LPR 每月 20 日公布当月利率，按日定价 → 日频、无滞后
    {MacroSeriesId::None, "china", "interest_rate",        "", "中国贷款市场报价利率(LPR)",   MacroSource::Akshare, MacroUnit::Percent,  BarFreq::Day,   0},
};

const Vector<MacroSeriesDef>& macroSeriesCatalog() {
    return MACRO_SERIES_CATALOG;
}

const MacroSeriesDef* findMacroSeriesDef(const String& country,
                                         const String& indicator,
                                         const String& series_id) {
    const MacroSeriesDef* sole = nullptr;
    int sole_count = 0;
    for (const auto& def : MACRO_SERIES_CATALOG) {
        if (country != def._country || indicator != def._indicator) continue;
        if (!series_id.empty()) {
            if (series_id == def._seriesId) return &def;
            continue;
        }
        // series_id 为空：优先匹配目录里 series_id 也为空的那条（单序列指标）
        if (def._seriesId[0] == '\0') return &def;
        sole = &def;
        sole_count++;
    }
    // 源数据没带 series_id，且该指标在目录里只有一条 → 用它（如 usa/sofr → SOFR）
    if (series_id.empty() && sole_count == 1) return sole;
    return nullptr;
}

String macroSeriesKey(const String& country,
                      const String& indicator,
                      const String& series_id) {
    if (!series_id.empty()) {
        return fmt::format("{}/{}/{}", country, indicator, series_id);
    }
    return fmt::format("{}/{}", country, indicator);
}

String macroAvailableDate(const String& stat_date, BarFreq freq, int pub_lag_months) {
    if (freq != BarFreq::Month) {
        return stat_date;   // 日频：当日可得
    }
    int year = 0, month = 0, day = 0;
    if (sscanf(stat_date.c_str(), "%d-%d-%d", &year, &month, &day) != 3) {
        return stat_date;
    }
    // 月频：统计日所在月的 1 号 + 滞后月数（2026-08-31 + 2 个月 → 2026-10-01）
    int total = year * 12 + (month - 1) + pub_lag_months;
    int ny = total / 12;
    int nm = total % 12 + 1;
    if (nm <= 0) { nm += 12; ny -= 1; }
    return fmt::format("{:04d}-{:02d}-01", ny, nm);
}

bool resolveMacroSeries(const String& country,
                        const String& indicator,
                        const String& series_id,
                        MacroSeriesInfo& out) {
    const MacroSeriesDef* def = findMacroSeriesDef(country, indicator, series_id);
    if (!def) {
        // 目录里没有该指标：按「单序列 + 日频 + 无滞后」兜底
        out = MacroSeriesInfo();
        out._country = country;
        out._indicator = indicator;
        out._seriesKey = macroSeriesKey(country, indicator, series_id);
        out._seriesId = series_id;
        out._name = indicator;
        out._source = MacroSource::None;
        out._unit = MacroUnit::None;
        out._freq = BarFreq::Day;
        out._pubLagMonths = 0;
        return false;
    }
    out._country = country;
    out._indicator = indicator;
    out._seriesKey = macroSeriesKey(country, indicator, def->_seriesId);
    out._seriesId = def->_seriesId;
    out._name = def->_name;
    out._source = def->_source;
    out._unit = def->_unit;
    out._freq = def->_freq;
    out._pubLagMonths = def->_pubLagMonths;
    return true;
}

// === ETF 代码判断 ===

/// 根据股票代码字符串判断是否为场内ETF
/// 上交所ETF: 51xxxx, 58xxxx; 深交所ETF: 15xxxx
static bool is_etf_symbol(const String& symbol_normalized) {
    // 尝试从完整 symbol 中提取纯数字代码
    String code = symbol_normalized;
    auto dot_pos = code.find('.');
    if (dot_pos != String::npos) {
        code = code.substr(0, dot_pos);
    }
    if (code.size() < 6) return false;

    int prefix = 0;
    try {
        prefix = std::stoi(code.substr(0, 3));
    } catch (...) {
        return false;
    }

    // 上交所ETF: 510xxx~519xxx, 588xxx
    // 深交所ETF: 159xxx
    return (prefix >= 510 && prefix <= 519) || (prefix == 588) || (prefix == 159);
}

// === 静态路径表（方案 C）===

// 编译期常量，避免运行时分支
// [资产类型][复权类型] → 子目录名
// 资产类型：0=股票, 1=ETF
static constexpr const char* kSubdirTable[2][2] = {
    {"A_hfq",  "Astock"},   // 股票: [HFQ, None]
    {"etf_hfq", "etf_org"}, // ETF:  [HFQ, None]
};

// 内联函数：解析子目录（零开销，编译期可计算）
inline String resolveSubdir(bool is_etf, AdjType adj) {
    return kSubdirTable[is_etf ? 1 : 0][static_cast<int>(adj)];
}

// === 核心 CSV 数据加载 ===

/// 实际 CSV 解析函数（从已打开的文件中读取）
static Map<String, Vector<double>> parseCsvFile(
    std::ifstream& file,
    const Vector<String>& fields,
    const String& start_date,
    const String& end_date,
    Vector<String>* out_dates)
{
    // CSV 列顺序: datetime,open,close,high,low,volume,amount,turnover_rate
    Map<String, int> field_col_map;
    field_col_map["open"] = 1;
    field_col_map["close"] = 2;
    field_col_map["high"] = 3;
    field_col_map["low"] = 4;
    field_col_map["volume"] = 5;
    field_col_map["amount"] = 6;
    field_col_map["turnover_rate"] = 7;

    // 初始化结果 map
    Map<String, Vector<double>> result;
    for (const auto& f : fields) {
        String lower_f = f;
        std::transform(lower_f.begin(), lower_f.end(), lower_f.begin(), ::tolower);
        if (field_col_map.count(lower_f)) {
            result[lower_f] = Vector<double>{};
        }
    }

    time_t start_t = start_date.empty() ? 0 : FromStr(start_date, "%Y-%m-%d");
    time_t end_t = end_date.empty() ? 0 : FromStr(end_date, "%Y-%m-%d");

    Vector<String> dates;
    String line;
    std::getline(file, line); // skip header

    while (std::getline(file, line)) {
        std::istringstream iss(line);
        String tokens[8];
        int col = 0;
        while (col < 8 && std::getline(iss, tokens[col], ',')) ++col;
        if (col < 6) continue;

        time_t t = FromStr(tokens[0], "%Y-%m-%d");
        // 也支持带时间的格式 "YYYY-MM-DD HH:MM:SS"
        if (t < 0) t = FromStr(tokens[0], "%Y-%m-%d %H:%M:%S");
        if (t < 0) continue;

        if (start_t > 0 && t < start_t) continue;
        if (end_t > 0 && t > end_t) continue;

        dates.push_back(tokens[0]);

        for (const auto& [f, ci] : field_col_map) {
            auto it = result.find(f);
            if (it != result.end()) {
                if (ci >= col) {
                    it->second.push_back(0.0);
                    continue;
                }
                try {
                    it->second.push_back(std::stod(tokens[ci]));
                } catch (...) {
                    it->second.push_back(0.0);
                }
            }
        }
    }

    if (out_dates) {
        *out_dates = std::move(dates);
    }

    return result;
}

/// 从指定路径加载数据
static Map<String, Vector<double>> loadCsvDataFromPath(
    const String& data_path,
    const Vector<String>& fields,
    const String& start_date,
    const String& end_date,
    Vector<String>* out_dates)
{
    if (data_path.empty() || !std::filesystem::exists(data_path)) {
        return {};
    }

    std::ifstream file(data_path);
    if (!file.is_open()) {
        WARN("[loadCsvDataFromPath] Cannot open: {}", data_path);
        return {};
    }

    return parseCsvFile(file, fields, start_date, end_date, out_dates);
}

/// 根据 symbol 搜索并加载数据（无频率限制）
static Map<String, Vector<double>> loadCsvData(
    const String& symbol,
    const Vector<String>& fields,
    const String& start_date,
    const String& end_date,
    Vector<String>* out_dates)
{
    String base_dir = "./data";

    // 规范化 symbol（统一小写）
    String normalized = symbol;
    std::transform(normalized.begin(), normalized.end(),
                   normalized.begin(), ::tolower);

    // 尝试多个可能的路径
    Vector<String> search_paths;
    if (symbol.find('.') == String::npos) {
        // 无后缀：尝试 sz/sh 前缀
        search_paths.push_back(base_dir + "/A_hfq/sz." + symbol + ".csv");
        search_paths.push_back(base_dir + "/A_hfq/sh." + symbol + ".csv");
        search_paths.push_back(base_dir + "/Astock/sz." + symbol + ".csv");
        search_paths.push_back(base_dir + "/Astock/sh." + symbol + ".csv");
    } else {
        // 有后缀：将 CODE.EXCHANGE 转换为 exchange.code 格式
        // 例如: 000001.SZ → sz.000001, 600000.SH → sh.600000
        auto dot_pos = normalized.find('.');
        String code = normalized.substr(0, dot_pos);
        String exchange = normalized.substr(dot_pos + 1);

        search_paths.push_back(base_dir + "/A_hfq/" + exchange + "." + code + ".csv");
        search_paths.push_back(base_dir + "/Astock/" + exchange + "." + code + ".csv");
        // 也尝试原始格式（兼容已有文件）
        search_paths.push_back(base_dir + "/A_hfq/" + normalized + ".csv");
        search_paths.push_back(base_dir + "/Astock/" + normalized + ".csv");
    }

    // 新增：ETF 数据路径（后复权优先，用于指标计算）
    if (is_etf_symbol(normalized)) {
        // ETF 数据按频率子目录存储，默认使用 5m 日线级数据
        String etf_code = normalized;
        auto dot_pos = etf_code.find('.');
        if (dot_pos != String::npos) {
            String code = etf_code.substr(0, dot_pos);
            String exchange = etf_code.substr(dot_pos + 1);
            String etf_formatted = code + "." + exchange;  // CODE.EXCHANGE 格式 (如 510300.SH)

            // 后复权数据（指标计算用，与回测一致）
            search_paths.push_back(base_dir + "/etf_hfq/5m/" + etf_formatted + ".csv");
            search_paths.push_back(base_dir + "/etf_hfq/1m/" + etf_formatted + ".csv");
            // 原始数据（价格撮合用）
            search_paths.push_back(base_dir + "/etf_org/5m/" + etf_formatted + ".csv");
            search_paths.push_back(base_dir + "/etf_org/1m/" + etf_formatted + ".csv");
        }
    }

    String data_path;
    for (const auto& path : search_paths) {
        if (std::filesystem::exists(path)) {
            data_path = path;
            break;
        }
    }

    if (data_path.empty()) {
        WARN("[LoadHistoryData] Data file not found for symbol: {}", symbol);
        return {};
    }

    std::ifstream file(data_path);
    if (!file.is_open()) {
        WARN("[LoadHistoryData] Cannot open: {}", data_path);
        return {};
    }

    // CSV 列顺序: datetime,open,close,high,low,volume,amount,turnover_rate
    Map<String, int> field_col_map;
    field_col_map["open"] = 1;
    field_col_map["close"] = 2;
    field_col_map["high"] = 3;
    field_col_map["low"] = 4;
    field_col_map["volume"] = 5;
    field_col_map["amount"] = 6;
    field_col_map["turnover_rate"] = 7;

    // 初始化结果 map
    Map<String, Vector<double>> result;
    for (const auto& f : fields) {
        String lower_f = f;
        std::transform(lower_f.begin(), lower_f.end(), lower_f.begin(), ::tolower);
        if (field_col_map.count(lower_f)) {
            result[lower_f] = Vector<double>{};
        }
    }

    time_t start_t = start_date.empty() ? 0 : FromStr(start_date, "%Y-%m-%d");
    time_t end_t = end_date.empty() ? 0 : FromStr(end_date, "%Y-%m-%d");

    Vector<String> dates;
    String line;
    std::getline(file, line); // skip header

    while (std::getline(file, line)) {
        std::istringstream iss(line);
        String tokens[8];
        int col = 0;
        while (col < 8 && std::getline(iss, tokens[col], ',')) ++col;
        if (col < 6) continue;

        time_t t = FromStr(tokens[0], "%Y-%m-%d");
        if (t < 0) continue;

        if (start_t > 0 && t < start_t) continue;
        if (end_t > 0 && t > end_t) continue;

        dates.push_back(tokens[0]);

        for (const auto& [f, ci] : field_col_map) {
            auto it = result.find(f);
            if (it != result.end()) {
                if (ci >= col) {
                    it->second.push_back(0.0);
                    continue;
                }
                try {
                    it->second.push_back(std::stod(tokens[ci]));
                } catch (...) {
                    it->second.push_back(0.0);
                }
            }
        }
    }

    if (out_dates) {
        *out_dates = std::move(dates);
    }

    return result;
}

// === 填充实现 ===

static void applyForwardFill(Map<String, Vector<double>>& data, size_t target_len) {
    for (auto& [field, values] : data) {
        if (values.size() >= target_len) continue;
        size_t orig_len = values.size();
        values.resize(target_len);
        double last_val = (orig_len > 0) ? values[orig_len - 1] : 0.0;
        for (size_t i = orig_len; i < target_len; ++i) {
            values[i] = last_val;
        }
    }
}

static void applyBackwardFill(Map<String, Vector<double>>& data, size_t target_len) {
    for (auto& [field, values] : data) {
        if (values.size() >= target_len) continue;
        size_t orig_len = values.size();
        // 在前面填充，用第一个已知值
        double first_val = (orig_len > 0) ? values[0] : 0.0;
        values.insert(values.begin(), target_len - orig_len, first_val);
    }
}

static void applyZeroFill(Map<String, Vector<double>>& data, size_t target_len) {
    for (auto& [field, values] : data) {
        if (values.size() >= target_len) continue;
        size_t orig_len = values.size();
        values.insert(values.begin(), target_len - orig_len, 0.0);
    }
}

static void applyLinearFill(Map<String, Vector<double>>& data, size_t target_len) {
    for (auto& [field, values] : data) {
        if (values.size() >= target_len) continue;
        size_t orig_len = values.size();
        if (orig_len == 0) {
            values.assign(target_len, 0.0);
            continue;
        }
        if (orig_len == 1) {
            values.assign(target_len, values[0]);
            continue;
        }

        double first = values[0];
        double last = values[orig_len - 1];
        size_t pad_before = (target_len - orig_len + 1) / 2;
        size_t pad_after = target_len - orig_len - pad_before;

        // 前面：用 first 和 last 之间的线性外推（简化为常量 first）
        Vector<double> filled;
        for (size_t i = 0; i < pad_before; ++i) {
            filled.push_back(first);
        }
        // 原始数据
        for (size_t i = 0; i < orig_len; ++i) {
            filled.push_back(values[i]);
        }
        // 后面：用 last 值（线性简化）
        for (size_t i = 0; i < pad_after; ++i) {
            double t = (double)(i + 1) / (pad_after + 1);
            filled.push_back(last + t * (last - values[orig_len - 2]));
        }

        values = std::move(filled);
    }
}

// === 主接口 ===

Map<String, Vector<double>> LoadHistoryData(
    const String& symbol,
    const Vector<String>& fields,
    const String& start_date,
    const String& end_date,
    Vector<String>* out_dates,
    FillMethod fill)
{
    // 第一步：加载原始数据
    auto data = loadCsvData(symbol, fields, start_date, end_date, out_dates);
    if (data.empty()) return {};

    // 第二步：计算最大长度
    size_t max_len = 0;
    for (const auto& [f, values] : data) {
        if (values.size() > max_len) max_len = values.size();
    }

    // 如果所有列长度一致且不需要填充，直接返回
    bool all_aligned = true;
    for (const auto& [f, values] : data) {
        if (values.size() != max_len) {
            all_aligned = false;
            break;
        }
    }
    if (all_aligned) return data;

    // 第三步：按策略填充较短的列
    switch (fill) {
        case FillMethod::None: {
            // 截断到最短长度
            size_t min_len = max_len;
            for (const auto& [f, values] : data) {
                if (values.size() < min_len) min_len = values.size();
            }
            for (auto& [f, values] : data) {
                if (values.size() > min_len) {
                    values.resize(min_len);
                }
            }
            break;
        }
        case FillMethod::ForwardFill:
            applyForwardFill(data, max_len);
            break;
        case FillMethod::BackwardFill:
            applyBackwardFill(data, max_len);
            break;
        case FillMethod::Linear:
            applyLinearFill(data, max_len);
            break;
        case FillMethod::ZeroFill:
            applyZeroFill(data, max_len);
            break;
    }

    return data;
}

// === 宏观经济数据获取 ===

namespace {
namespace fs = std::filesystem;

String GetMacroCachePath(const String& db_path, const String& country, const String& indicator) {
    return db_path + "/macro/" + country + "/" + indicator + ".json";
}

bool ReadMacroCache(const String& db_path, const String& country, const String& indicator, nlohmann::json& out) {
    String path = GetMacroCachePath(db_path, country, indicator);
    if (!fs::exists(path)) return false;
    try {
        std::ifstream ifs(path);
        if (!ifs.is_open()) return false;
        ifs >> out;
        return out.contains("data") && out["data"].is_array();
    }
    catch (...) { return false; }
}

bool IsMacroCacheExpired(const nlohmann::json& cached, bool is_fred) {
    if (!cached.contains("updated_at")) return true;
    String updated_at = cached["updated_at"];
    struct tm tm_val = {};
    if (sscanf(updated_at.c_str(), "%d-%d-%dT%d:%d:%d",
               &tm_val.tm_year, &tm_val.tm_mon, &tm_val.tm_mday,
               &tm_val.tm_hour, &tm_val.tm_min, &tm_val.tm_sec) != 6) return true;
    tm_val.tm_year -= 1900;
    tm_val.tm_mon -= 1;
    time_t cache_time = mktime(&tm_val);
    auto now = std::chrono::system_clock::now();
    time_t now_t = std::chrono::system_clock::to_time_t(now);
    // FRED 数据使用更短的缓存时间 (1天 vs 7天)
    int ttl = is_fred ? (24 * 3600) : (7 * 24 * 3600);
    return (now_t - cache_time) > ttl;
}

/** 判断指标是否为 FRED 指标 */
bool IsFredIndicator(const String& indicator) {
    static const std::set<String> fred_indicators = {
        "sofr", "treasury_yield", "treasury_spread", "fx_rate"
    };
    return fred_indicators.count(indicator) > 0;
}

bool FetchMacroFromPython(const String& country, const String& indicator, nlohmann::json& out) {
    String cmd;

    if (IsFredIndicator(indicator)) {
        // FRED 指标: 调用 fetch_fred_data.py
        String api_key = "";  // 从 config 获取需要 server 实例，这里通过环境变量传递
        const char* env_key = std::getenv("FRED_API_KEY");
        if (env_key) api_key = env_key;

        if (api_key.empty()) {
            WARN("[MacroData] FRED API Key 未配置 (环境变量 FRED_API_KEY)");
            return false;
        }

        // 映射 indicator -> series IDs
        std::map<String, std::vector<String>> fred_map = {
            {"sofr",            {"SOFR"}},
            {"treasury_yield",  {"DGS2", "DGS5", "DGS10", "DGS30"}},
            {"treasury_spread", {"T10Y2Y", "T10Y3M"}},
            {"fx_rate",         {"DEXCHUS", "DEXUSEU", "DEXJPUS", "DEXHKUS", "DEXUSUK", "DEXUSAL", "DEXUSCA"}},
        };

        auto it = fred_map.find(indicator);
        if (it == fred_map.end()) {
            WARN("[MacroData] 未知的 FRED 指标: {}", indicator);
            return false;
        }

        cmd = fmt::format("python3 tools/fetch_fred_data.py --api-key {} --series", api_key);
        for (const auto& sid : it->second) {
            cmd += fmt::format(" {}", sid);
        }
        cmd += " --json";
    } else {
        // akshare 指标: 调用 fetch_macro_data.py
        cmd = fmt::format("python3 tools/fetch_macro_data.py --indicator {} --country {} --json", indicator, country);
    }

    String output;
    bool success = RunCommand(cmd, output);
    if (!success || output.empty()) {
        WARN("[MacroData] Python脚本执行失败: {}", cmd);
        return false;
    }
    try {
        auto parsed = nlohmann::json::parse(output);

        if (IsFredIndicator(indicator)) {
            // FRED 输出格式: {"updated_at": "...", "series": [{"series_id": "...", "data": [...]}]}
            // 转换为标准格式: {"data": [{"date": "...", "value": ...}], ...}
            if (!parsed.contains("series") || !parsed["series"].is_array()) {
                WARN("[MacroData] FRED 输出格式错误");
                return false;
            }

            nlohmann::json data_array = nlohmann::json::array();
            const auto& series_arr = parsed["series"];
            bool multi = (series_arr.size() > 1);

            for (const auto& s : series_arr) {
                if (!s.contains("data")) continue;
                String sid = s.value("series_id", "");
                for (const auto& item : s["data"]) {
                    nlohmann::json entry;
                    entry["date"] = item.value("date", "");
                    entry["value"] = item.value("value", 0.0);
                    if (multi) entry["series_id"] = sid;
                    data_array.push_back(entry);
                }
            }

            out["data"] = data_array;
            out["updated_at"] = parsed.value("updated_at", "");
            return true;
        }

        // akshare 格式: {"data": [...], "name": "...", ...}
        out = parsed;
        return out.contains("data") && out["data"].is_array();
    }
    catch (const std::exception& e) {
        WARN("[MacroData] 解析Python输出失败: {}", e.what());
        return false;
    }
}

bool SaveMacroCache(const String& db_path, const String& country, const String& indicator, const nlohmann::json& data) {
    String path = GetMacroCachePath(db_path, country, indicator);
    String dir = fs::path(path).parent_path().string();
    try {
        fs::create_directories(dir);
        std::ofstream ofs(path);
        if (!ofs.is_open()) return false;
        ofs << data.dump(2);
        return true;
    }
    catch (...) { return false; }
}
} // anonymous namespace

bool FetchMacroData(
    const String& symbol,
    const String& db_path,
    Vector<String>& out_dates,
    Vector<double>& out_prices)
{
    auto slash = symbol.find('/');
    if (slash == String::npos) return false;
    String country = symbol.substr(0, slash);
    String indicator = symbol.substr(slash + 1);

    nlohmann::json cached_data;
    bool cache_ok = ReadMacroCache(db_path, country, indicator, cached_data);
    bool is_fred = IsFredIndicator(indicator);
    bool cache_expired = !cache_ok || IsMacroCacheExpired(cached_data, is_fred);

    nlohmann::json data;
    bool fetch_ok = false;
    if (cache_ok && !cache_expired) {
        data = cached_data;
        fetch_ok = true;
    } else {
        fetch_ok = FetchMacroFromPython(country, indicator, data);
        if (fetch_ok) SaveMacroCache(db_path, country, indicator, data);
        else if (cache_ok) data = cached_data;
        else return false;
    }

    out_dates.clear();
    out_prices.clear();
    for (const auto& item : data["data"]) {
        if (item.contains("date") && item.contains("value")) {
            String d = item["date"].get<String>();
            // 跳过非标准日期（如"美国CPI月率报告"）
            if (d.size() < 10 || d[4] != '-') continue;
            auto v = item["value"];
            if (v.is_number()) {
                out_dates.push_back(d);
                out_prices.push_back(v.get<double>());
            }
        }
    }
    return !out_prices.empty();
}

// === 频率解析与聚合 ===

/// 解析 datetime 字符串为 time_t
static time_t parseDatetime(const String& dt) {
    // 支持 "YYYY-MM-DD" 和 "YYYY-MM-DD HH:MM:SS"
    if (dt.size() >= 19 && dt[10] == ' ') {
        return FromStr(dt, "%Y-%m-%d %H:%M:%S");
    }
    return FromStr(dt, "%Y-%m-%d");
}

/// 获取目标频率的目录名
static String getFreqDir(BarFreq freq) {
    switch (freq) {
        case BarFreq::Min1:  return "1m";
        case BarFreq::Min5:  return "5m";
        case BarFreq::Min15: return "15m";
        case BarFreq::Min30: return "30m";
        case BarFreq::Hour1: return "1h";
        case BarFreq::Hour2: return "2h";
        case BarFreq::Hour4: return "4h";
        case BarFreq::Day:   return "1d";
        case BarFreq::Week:  return "1w";
        case BarFreq::Month: return "1M";
    }
    return "1d";
}

/// 检查指定频率的数据是否存在
static bool checkFreqExists(const String& base_dir, const String& rel_path, BarFreq freq) {
    String freq_dir = getFreqDir(freq);
    String path = base_dir + "/" + freq_dir + "/" + rel_path;
    return std::filesystem::exists(path);
}

ResampledData ResampleToFrequency(
    const Map<String, Vector<double>>& source_data,
    const Vector<String>& source_dates,
    BarFreq source_freq,
    BarFreq target_freq,
    const Vector<String>& fields)
{
    ResampledData result;

    if (source_freq == target_freq || source_dates.empty()) {
        result.data = source_data;
        result.dates = source_dates;
        return result;
    }

    // 仅支持分钟 → 日线的聚合
    if (target_freq != BarFreq::Day) {
        WARN("[ResampleToFrequency] Unsupported target frequency: {}", toString(target_freq));
        result.data = source_data;
        result.dates = source_dates;
        return result;
    }

    // 按日期分组聚合
    std::map<String, std::vector<size_t>> date_groups;  // "YYYY-MM-DD" → indices
    for (size_t i = 0; i < source_dates.size(); ++i) {
        String dt = source_dates[i];
        // 提取日期部分（前 10 字符）
        String date_key = dt.size() >= 10 ? dt.substr(0, 10) : dt;
        date_groups[date_key].push_back(i);
    }

    // 字段聚合规则
    // open: 第一条, high: max, low: min, close: 最后一条, volume/amount: sum
    for (const auto& [date_key, indices] : date_groups) {
        result.dates.push_back(date_key);

        for (const auto& field : fields) {
            auto it = source_data.find(field);
            if (it == source_data.end()) continue;

            const auto& values = it->second;
            double val = 0.0;

            if (field == "open") {
                val = values[indices.front()];
            } else if (field == "high") {
                val = -1e308;
                for (size_t idx : indices) val = std::max(val, values[idx]);
            } else if (field == "low") {
                val = 1e308;
                for (size_t idx : indices) val = std::min(val, values[idx]);
            } else if (field == "close") {
                val = values[indices.back()];
            } else if (field == "volume" || field == "amount") {
                val = 0.0;
                for (size_t idx : indices) val += values[idx];
            } else {
                val = values[indices.back()];  // 默认取最后一条
            }

            result.data[field].push_back(val);
        }
    }

    return result;
}

Map<String, Vector<double>> LoadHistoryDataWithFreq(
    const symbol_t& symbol,
    const Vector<String>& fields,
    const String& start_date,
    const String& end_date,
    BarFreq target_freq,
    AdjType adj,
    Vector<String>* out_dates,
    FillMethod fill)
{
    // === 新方法：从 DuckDB 获取数据 ===
    try {
        // 初始化 QuoteDB（如果尚未初始化）
        // 注意：正常路径应由 Server::InitDefault() 在启动时初始化
        // 此处为回退逻辑，尝试使用 "./data/quote" 路径
        auto& quoteDB = QuoteDB::instance();
        if (!quoteDB.isInitialized()) {
            String db_dir = "./data/quote";
            if (!quoteDB.init(db_dir, "quote.db")) {
                WARN("[LoadHistoryDataWithFreq] Failed to initialize QuoteDB at {}", db_dir);
                // goto fallback_csv;
            }
        }

        // 从 symbol_t 获取标准格式的 symbol 字符串（用于查询和日志）
        String symbol_str = get_symbol(symbol);

        // 判断资产类型：使用 is_etf() 函数（内部基于代码前缀判断）
        bool is_etf_flag = is_etf(symbol);
        String asset_type = is_etf_flag ? "etf" : "stock";

        // 构建表名
        String freq_str = toString(target_freq);
        String table = QuoteDB::tableName(asset_type, freq_str);

        // 检查表是否存在
        auto tables = quoteDB.listTables();
        bool table_exists = false;
        for (const auto& t : tables) {
            if (t == table) {
                table_exists = true;
                break;
            }
        }
        
        if (!table_exists) {
            WARN("[LoadHistoryDataWithFreq] Table {} not found in DuckDB", table);
            // goto fallback_csv;
        }

        // 查询数据（使用 symbol_t 编码，内部会重新转换为字符串）
        String start_time = start_date.empty() ? "" : start_date + " 00:00:00";
        String end_time = end_date.empty() ? "" : end_date + " 23:59:59";
        auto bars = quoteDB.query(table, symbol_str, start_time, end_time, 100000);

        if (bars.empty()) {
            WARN("[LoadHistoryDataWithFreq] No data found for {} in {}", symbol_str, table);
            // goto fallback_csv;
        }

        // 构建返回结果
        Map<String, Vector<double>> result;
        Vector<String> dates;
        dates.reserve(bars.size());

        // 初始化结果字段
        for (const auto& f : fields) {
            String lower_f = f;
            std::transform(lower_f.begin(), lower_f.end(), lower_f.begin(), ::tolower);
            result[lower_f] = Vector<double>();
            result[lower_f].reserve(bars.size());
        }

        // 填充数据
        for (const auto& bar : bars) {
            dates.push_back(bar.datetime);

            for (const auto& f : fields) {
                String lower_f = f;
                std::transform(lower_f.begin(), lower_f.end(), lower_f.begin(), ::tolower);

                double val = 0.0;
                if (lower_f == "open") {
                    val = (adj == AdjType::HFQ && bar.adj_open > 0) ? bar.adj_open : bar.open;
                } else if (lower_f == "close") {
                    val = (adj == AdjType::HFQ && bar.adj_close > 0) ? bar.adj_close : bar.close;
                } else if (lower_f == "high") {
                    val = (adj == AdjType::HFQ && bar.adj_high > 0) ? bar.adj_high : bar.high;
                } else if (lower_f == "low") {
                    val = (adj == AdjType::HFQ && bar.adj_low > 0) ? bar.adj_low : bar.low;
                } else if (lower_f == "volume") {
                    val = static_cast<double>(bar.volume);
                } else if (lower_f == "amount") {
                    val = bar.amount;
                } else if (lower_f == "turnover_rate") {
                    val = bar.turnover_rate;
                }

                auto it = result.find(lower_f);
                if (it != result.end()) {
                    it->second.push_back(val);
                }
            }
        }

        if (out_dates) {
            *out_dates = std::move(dates);
        }

        return result;

    } catch (const std::exception& e) {
        WARN("[LoadHistoryDataWithFreq] DuckDB query failed: {}, falling back to CSV", e.what());
    }

    return {};
}

// ═══════════════════════════════════════════════════════════
//  DataUtil — DuckDB 数据管理共享工具
// ═══════════════════════════════════════════════════════════

namespace DataUtil {

String WriteTempCsv(const std::vector<String>& csv_lines,
                         const String& name) {
    auto tmp_dir = std::filesystem::temp_directory_path() / "quasarx_test";
    std::filesystem::create_directories(tmp_dir);
    auto tmp_path = tmp_dir / (name + ".csv");

    std::ofstream ofs(tmp_path.string());
    if (!ofs.is_open()) return "";

    for (const auto& line : csv_lines) {
        ofs << line << "\n";
    }
    ofs.close();
    return tmp_path.string();
}

void CleanupTempFile(const String& path) {
    if (!path.empty()) {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
}

std::pair<bool, String> CleanupDBData(
    const String& table,
    const String& symbol,
    const DBCleanupOps& ops) {

    if (!table.empty() && !symbol.empty()) {
        if (ops.delete_symbol(table, symbol)) {
            return {true, fmt::format("Deleted symbol {} from {}", symbol, table)};
        }
        return {false, fmt::format("Failed to delete symbol {} from {}", symbol, table)};
    }

    if (!table.empty()) {
        if (ops.drop_table(table)) {
            return {true, fmt::format("Table {} dropped", table)};
        }
        return {false, fmt::format("Failed to drop table {}", table)};
    }

    if (!symbol.empty()) {
        auto tables = ops.list_tables();
        int deleted = 0;
        for (const auto& t : tables) {
            if (ops.delete_symbol(t, symbol)) deleted++;
        }
        return {true, fmt::format("Deleted symbol {} from {} tables", symbol, deleted)};
    }

    return {false, "At least one param required: table or symbol"};
}

} // namespace DataUtil

// === ResolveUnderlying 实现 ===

namespace {

// 产品名 → 实际代码映射表
// SSE ETF 期权标的
const std::map<String, String>& sseProductToCode() {
    static const std::map<String, String> m = {
        {"50ETF", "510050"},
        {"300ETF", "510300"},
        {"500ETF", "510500"},
        {"创业板ETF", "159915"},
        {"科创50ETF", "588000"},
        {"中证1000ETF", "512100"},
    };
    return m;
}

// SZSE ETF 期权标的
const std::map<String, String>& szseProductToCode() {
    static const std::map<String, String> m = {
        {"300ETF", "159919"},
        {"500ETF", "159922"},
        {"创业板ETF", "159915"},
        {"深证100ETF", "159901"},
    };
    return m;
}

// 交易所前缀
String exchangePrefix(const String& exchange) {
    if (exchange == "SSE") return "sh";
    if (exchange == "SZSE") return "sz";
    if (exchange == "CFFEX") return "cffex";
    return "";
}

} // anonymous namespace

UnderlyingQuoteInfo ResolveUnderlying(const String& underlying, const String& exchange,
                                      const String& product) {
    UnderlyingQuoteInfo result;
    result.latest_close = 0.0;

    if (underlying.empty()) {
        WARN("[ResolveUnderlying] underlying is empty");
        return result;
    }

    // 1. 解析实际代码：如果 underlying 是产品名，先映射到代码
    String code = underlying;
    
    // 尝试从产品名映射表查找
    if (exchange == "SSE") {
        const auto& m = sseProductToCode();
        auto it = m.find(underlying);
        if (it != m.end()) {
            code = it->second;
        }
    } else if (exchange == "SZSE") {
        const auto& m = szseProductToCode();
        auto it = m.find(underlying);
        if (it != m.end()) {
            code = it->second;
        }
    }
    // CFFEX 股指期权：underlying 通常是指数代码如 "000300"，不需要映射

    // 2. 构造 QuoteDB 内部 symbol 格式: "sh.510050" / "sz.159919"
    String prefix = exchangePrefix(exchange);
    result.symbol = prefix + "." + code;

    // 3. 判断资产类型，确定表名
    // ETF: 51xxxx/58xxxx (SSE), 15xxxx/16xxxx (SZSE)
    bool is_etf = is_etf_symbol(code);
    result.table = is_etf ? "etf_1d" : "stock_1d";

    // 4. 从 QuoteDB 获取最新收盘价
    auto& quoteDb = QuoteDB::instance();
    if (quoteDb.isInitialized()) {
        result.latest_close = quoteDb.getLatestClose(result.table, result.symbol);
        if (result.latest_close == 0.0) {
            WARN("[ResolveUnderlying] getLatestClose returned 0 for {} in {}", 
                 result.symbol, result.table);
        }
    } else {
        WARN("[ResolveUnderlying] QuoteDB not initialized");
    }

    return result;
}

// === stock_1d 近端 bar 的口径基准 ===

namespace {
// 标定用的历史窗口：最近 120 个自然日（约 80 根日线）
constexpr int kRecentBarWindowDays = 120;
constexpr int kRecentBarLimit = 200;

// 取中位数（会打乱入参顺序）
double medianOf(Vector<double>& v) {
    if (v.empty()) return 0.0;
    const size_t mid = v.size() / 2;
    std::nth_element(v.begin(), v.begin() + mid, v.end());
    double m = v[mid];
    if (v.size() % 2 == 0) {
        const double lower = *std::max_element(v.begin(), v.begin() + mid);
        m = (lower + m) / 2.0;
    }
    return m;
}
}  // anonymous namespace

bool LoadRecentBars(const symbol_t& sym, RecentBars& out) {
    out = RecentBars{};
    auto& quoteDB = QuoteDB::instance();
    if (!quoteDB.isInitialized() || is_null(sym)) {
        return false;
    }

    const String from = ToString(ShiftDay(DateOnly(Now()), -kRecentBarWindowDays), "%Y-%m-%d");
    auto bars = quoteDB.query("stock_1d", get_symbol(sym), from, "", kRecentBarLimit);
    if (bars.empty()) {
        // 近端窗口没有数据（长期停牌/退市）：退回全量查询取末尾若干根
        auto all = quoteDB.query("stock_1d", get_symbol(sym), "", "", 5000);
        if (all.size() > static_cast<size_t>(kRecentBarLimit)) {
            all.erase(all.begin(), all.end() - kRecentBarLimit);
        }
        bars = std::move(all);
    }
    if (bars.empty()) {
        return false;
    }

    Vector<double> factors;
    Vector<double> amountRatios;
    for (const auto& b : bars) {
        if (b.close > 0 && b.adj_close > 0) {
            factors.push_back(b.adj_close / b.close);
        }
        // 成交量口径基准只取有成交的 bar（停牌 bar 的 volume/amount 都是 0）
        if (b.close > 0 && b.volume > 0 && b.amount > 0) {
            amountRatios.push_back(b.amount / (static_cast<double>(b.volume) * b.close));
        }
    }
    if (factors.empty()) {
        return false;
    }

    const auto& last = bars.back();
    out._lastDate = last.datetime;
    out._lastOpen = last.open;
    out._lastClose = last.close;
    out._lastAdjOpen = last.adj_open;
    out._lastAdjClose = last.adj_close;
    if (bars.size() >= 2) {
        out._prevClose = bars[bars.size() - 2].close;
    }
    out._samples = static_cast<int>(bars.size());
    out._factorLast = factors.back();
    out._factorMedian = medianOf(factors);
    out._amountRatio = amountRatios.empty() ? 0.0 : medianOf(amountRatios);
    return true;
}

// === 宏观序列加载 ===

bool LoadMacroSeries(const String& db_path, const String& country,
                     const String& indicator, const String& series_id,
                     Vector<MacroPoint>& out, String* err) {
    out.clear();
    const String key = macroSeriesKey(country, indicator, series_id);
    auto& financeDB = FinanceDB::instance();
    if (!financeDB.isInitialized() &&
        !financeDB.init(db_path + "/finance", "finance.db")) {
        if (err) *err = "cannot open finance.db";
        return false;
    }
    std::lock_guard<std::recursive_mutex> lock(financeDB.mtx());
    const String sql =
        "SELECT CAST(available_date AS VARCHAR), value FROM macro_data "
        "WHERE series_key = '" + escapeSqlLiteral(key) + "' ORDER BY available_date";
    duckdb_result res;
    if (duckdb_query(financeDB.conn(), sql.c_str(), &res) != DuckDBSuccess) {
        duckdb_destroy_result(&res);
        if (err) *err = "macro query failed: " + key;
        return false;
    }
    const idx_t rows = duckdb_row_count(&res);
    for (idx_t i = 0; i < rows; ++i) {
        char* av = duckdb_value_varchar(&res, 0, i);
        MacroPoint p;
        p._avail = av ? String(av, std::min<size_t>(std::strlen(av), 10)) : "";
        p._value = duckdb_value_double(&res, 1, i);
        if (av) duckdb_free(av);
        out.push_back(std::move(p));
    }
    duckdb_destroy_result(&res);
    return !out.empty();
}

bool LoadM2Yoy(const String& db_path, Vector<MacroPoint>& out, String* err) {
    out.clear();
    auto& financeDB = FinanceDB::instance();
    if (!financeDB.isInitialized() &&
        !financeDB.init(db_path + "/finance", "finance.db")) {
        if (err) *err = "cannot open finance.db";
        return false;
    }
    std::lock_guard<std::recursive_mutex> lock(financeDB.mtx());
    const String sql =
        "SELECT CAST(stat_date AS VARCHAR), CAST(available_date AS VARCHAR), value "
        "FROM macro_data WHERE series_key = 'china/m2' ORDER BY stat_date";
    duckdb_result res;
    if (duckdb_query(financeDB.conn(), sql.c_str(), &res) != DuckDBSuccess) {
        duckdb_destroy_result(&res);
        if (err) *err = "macro query failed: china/m2";
        return false;
    }
    const idx_t rows = duckdb_row_count(&res);
    struct Row {
        String _stat;
        String _avail;
        double _value = 0.0;
    };
    Vector<Row> buf;
    Map<String, double> byMonth;
    for (idx_t i = 0; i < rows; ++i) {
        char* st = duckdb_value_varchar(&res, 0, i);
        char* av = duckdb_value_varchar(&res, 1, i);
        Row r;
        r._stat = st ? String(st, std::min<size_t>(std::strlen(st), 10)) : "";
        r._avail = av ? String(av, std::min<size_t>(std::strlen(av), 10)) : "";
        r._value = duckdb_value_double(&res, 2, i);
        if (st) duckdb_free(st);
        if (av) duckdb_free(av);
        if (r._stat.size() >= 7) byMonth[r._stat.substr(0, 7)] = r._value;
        buf.push_back(std::move(r));
    }
    duckdb_destroy_result(&res);

    for (const Row& r : buf) {
        if (r._stat.size() < 7) continue;
        const int year = std::stoi(r._stat.substr(0, 4));
        const int month = std::stoi(r._stat.substr(5, 2));
        char key[16];
        std::snprintf(key, sizeof(key), "%04d-%02d", year - 1, month);
        auto it = byMonth.find(key);
        if (it == byMonth.end() || !(it->second > 0.0)) continue;
        MacroPoint p;
        p._avail = r._avail;
        p._value = r._value / it->second - 1.0;
        out.push_back(std::move(p));
    }
    std::sort(out.begin(), out.end(), [](const MacroPoint& a, const MacroPoint& b) {
        return a._avail < b._avail;
    });
    return !out.empty();
}
