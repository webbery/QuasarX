#pragma once
#include "std_header.h"
#include "Util/DuckDBBaseT.h"
#include "Util/data.h"
#include "Util/system.h"
#include "json.hpp"
#include <algorithm>
#include <mutex>
#include <thread>

struct FinanceRow {
    String symbol;
    String stat_date;
    String pub_date;
    Vector<std::pair<String, double>> fields;
};

class FinanceDB : public DuckDBBaseT<FinanceDB> {
public:
    static FinanceDB& instance();

    /// 打开 finance.db。
    ///
    /// 通用上限是 100MB（多个库叠加时防 OOM），但两融明细入库后 finance.db 会长到
    /// 几百 MB（逐标的 × 千日量级），100MB 下连一次全表扫描都会 "failed to pin
    /// block"。这里按机器内存动态给：总内存的 20%，夹在 [256MB, 4GB]；线程取
    /// 核数的一半，夹在 [1, 4] —— 远程机器 CPU/内存规格不同，不写死绝对值。
    bool init(const String& db_dir, const String& db_filename) {
        auto mem = getMemoryInfo();          // (已用 MB, 总量 MB)
        double total_mb = mem.second;
        int max_memory_mb = total_mb > 0 ? static_cast<int>(total_mb * 0.20) : 512;
        max_memory_mb = std::max(256, std::min(max_memory_mb, 4096));

        unsigned hw = std::thread::hardware_concurrency();
        if (hw == 0) hw = 2;
        int threads = static_cast<int>(std::max(1u, std::min(4u, hw / 2)));

        return DuckDBBaseT<FinanceDB>::init(db_dir, db_filename, max_memory_mb, threads);
    }

    int importCsv(const String& csv_path, const String& category);

    nlohmann::json query(const String& category,
                         const String& symbol = "",
                         const String& start_date = "",
                         const String& end_date = "",
                         int limit = 500);

    /// 两融明细行（原始）
    struct MarginDailyRow {
        String _statDate;
        symbol_t _symbol{};
        double _rzBalance = 0;
        double _rzBuy = 0;
        double _rzRepay = 0;
        double _rqBalance = 0;
        double _totalBalance = 0;
    };

    /// 按日期区间读取两融明细（原始行）
    bool queryMarginDailyRange(const String& start_date,
                               const String& end_date,
                               Vector<MarginDailyRow>& out);

    Vector<String> listTables();

    Vector<String> listSymbols(const String& table);

    /// 类目表里每个标的的起始日期、最新日期与行数。
    nlohmann::json queryCategorySymbolRanges(const String& table);

    bool dropTable(const String& table);

    bool deleteSymbol(const String& table, const String& symbol);

    /// 删除类目表里满足条件的行：symbol 为空表示不限标的，
    /// 日期范围留空表示不限日期（两者都空 = 清空全表，调用方应显式确认）。
    /// 表名必须是已注册的类目（白名单），日期必须是 YYYY-MM-DD。
    /// 返回删除行数；<0 表示参数非法或执行失败。
    int deleteRows(const String& table, const String& symbol,
                   const String& start_date, const String& end_date);

    /// 类目数据概览：总行数 / 标的数 / 日期范围 / 近 recent_days 个交易日每日行数。
    /// 用于前端首页展示（数据到哪天、每天多少行）。
    nlohmann::json queryCategoryOverview(const String& table, int recent_days = 30);

    /// 类目表的入库体检：行数 / 标的数 / 日期范围 / 每列 NULL 数 /
    /// pub_date 缺失或早于 stat_date 的行数 / stat_date 不在季末的行数。
    /// 表不存在时返回带 "error" 的对象（不抛异常）。
    nlohmann::json queryCategoryHealth(const String& table);

    /// 某个类目期望的 CSV 表头列名（按 CATEGORY_DEFS 的顺序）。
    /// 体检时用它比对下载到的 CSV —— 列名对不上就说明数据源改了格式。
    static Vector<String> categoryCsvColumns(const String& category);

    /// 统计类目表里满足条件的行数（入库体检用）。
    /// `where` 是 SQL WHERE 子句表达式，只由服务端代码拼出，不接受用户输入。
    /// 执行失败返回 -1。
    int64_t countWhere(const String& table, const String& where);

    /// 删除某次分红事件（按 symbol + ex_dividend_date 唯一定位）
    bool deleteDividendEvent(const String& symbol, const String& ex_date);

    int importDividendCsv(const String& csv_path);

    /// 批量导入分红目录下所有 CSV。
    /// symbols 非空时只导入名单内的标的（内部符号，如 "sh.600176"）。
    /// 目录里可能躺着历史上别的任务留下的 CSV；不设限就会把池外标的
    /// （如 sh.601398）的分红事件写进 dividend 表，并触发这些标的的
    /// 复权重算 —— 复权因子一旦算错，原始价就被放大，行情特征随之失真。
    ///
    /// 返回值是成功导入/更新的总行数（>= 0）；失败的文件数通过 failed_files 回传。
    /// 早期版本用负返回值表示"有文件失败"，但那样会把已成功导入的行数一并丢掉，
    /// 调用方无法区分"没有数据"（0）和"数据不完整"（部分成功）。
    int importAllDividends(const String& dividend_dir, const Set<String>& symbols = {},
                           int* failed_files = nullptr);

    nlohmann::json queryDividendByDate(const String& date);

    nlohmann::json queryDividendBySymbol(const String& symbol,
                                         const String& start_date = "",
                                         const String& end_date = "");

    nlohmann::json queryAllDividends(int limit, int offset);

    // === 宏观数据相关 ===
    //
    // 序列目录（MacroSeriesDef / MacroSeriesId / MacroSource / MacroUnit）
    // 与静态工具函数在 Util/data.h 里，发布滞后等口径只有那一处。

    /// 从 CSV 导入宏观数据（service 的标准入库路径）
    ///
    /// CSV 列：series_id,stat_date,value（首行表头）。
    /// series_id 为空的行按「单序列指标」处理；可得日由目录口径算出。
    /// 返回真正写入成功的行数；失败行剔除并记日志（不再静默吞错）。
    int importMacroCsv(const String& csv_path,
                       const String& country,
                       const String& indicator);

    /// 从 JSON 导入宏观数据（在线抓取路径）
    ///
    /// data 格式：{"data":[{"date":"2026-10-08","value":5.6,"series_id":"DGS10"}, ...]}
    /// 同一份 JSON 可以混多个 series_id，按行分流到各自的 series_key。
    /// 返回真正写入成功的行数。
    int importMacroJson(const String& country,
                        const String& indicator,
                        const nlohmann::json& data);

    /// 查询宏观数据（series_id 为空表示返回该 country+indicator 下所有序列）
    nlohmann::json queryMacro(const String& country,
                              const String& indicator,
                              const String& start_date = "",
                              const String& end_date = "",
                              int limit = 500,
                              const String& series_id = "");

    /// 按可得日做 asof backward 取一条（防前视的读取入口）
    /// series_key 形如 "usa/treasury_yield/DGS10"；返回 {"found":bool, ...}
    nlohmann::json queryMacroAsOf(const String& series_key, const String& datetime);

    /// 列出所有宏观数据（按 country + indicator + series 分组）
    nlohmann::json listMacroData();

    /// 删除宏观数据（country + indicator 下的全部序列）
    bool deleteMacroData(const String& country, const String& indicator);

    /// 获取宏观数据的最新更新时间
    nlohmann::json queryMacroMetadata(const String& country, const String& indicator);

    // === 可做空标的（融资融券标的）===

    /// 导入可做空标的列表
    /// data 格式: {"data": [{"code": "sh.600000", "exchange": "SSE"}, ...]}
    int importMarginStocks(const nlohmann::json& data);

    /// 查询所有可做空标的（可按 exchange 过滤）
    nlohmann::json queryMarginStocks(const String& exchange = "");

    /// 查询指定标的是否可做空
    bool isMarginStock(const String& symbol);

    struct DividendEvent {
        String symbol;
        time_t ex_dividend_date = 0;
        double cash_per_10 = 0;
        double bonus_per_10 = 0;
        double transfer_per_10 = 0;
        double allot_per_10 = 0;
        double allot_price = 0;
        double ex_div_price = 0;
        int action_type = 0;

        nlohmann::json toJson() const;
    };

    static double calcEventAdjFactor(double prev_close, const DividendEvent& event);

    Vector<DividendEvent> getDividendEvents(const String& symbol);

    /// 按分红事件重算 stock_1d 的 adj_*（后复权累乘因子）
    ///
    /// start_time / end_time 为空表示不限。给定时只读取并写回该区间内的 bar：
    /// 区间外的事件仍参与因子计算，其 prev_close 用 (symbol, datetime) 索引
    /// 单点取出 —— 增量复查尾部时没必要把整段历史读一遍、再逐行 UPDATE 一遍。
    int recalcSymbolAdjPrices(const String& symbol, const Vector<DividendEvent>& events,
                              const String& start_time = "", const String& end_time = "");

    nlohmann::json recalcAllAdjPrices();

    static int64_t encodeSymbol(const String& sym);
    static String decodeSymbol(int64_t encoded);

    static bool isValidCategory(const String& category);

    static const Vector<std::pair<String, String>>&
    categoryFields(const String& category);

    static String categoryName(const String& category);

private:
    friend class DuckDBBaseT<FinanceDB>;
    void ensureTables();

    void ensureTable(const String& category);
    void ensureDividendTable();
    void ensureMacroTable();
    void ensureMarginStockTable();

    /// 批量写入观测值（临时表 + 一次性 upsert）
    int writeMacroObservations(const Vector<MacroObservation>& observations,
                               const Vector<MacroSeriesInfo>& series_meta);

public:
    ~FinanceDB();
};
