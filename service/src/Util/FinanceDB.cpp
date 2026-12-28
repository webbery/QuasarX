#include "Util/FinanceDB.h"
#include <cmath>
#include "Util/QuoteDB.h"
#include "Util/system.h"
#include "Util/log.h"
#include "Util/datetime.h"
#include "Util/string_algorithm.h"
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <cstring>
#include <algorithm>

// ═══════════════════════════════════════════════════════════
//  类别定义
// ═══════════════════════════════════════════════════════════

struct CategoryDef {
    String name;  // 中文名
    // CSV 列名 -> DB 列名
    Vector<std::pair<String, String>> field_map;
};

// 类目字段表：CSV 列名 → DB 列名
//
// ★ CSV 列名必须与 baostock 实际返回的表头逐字一致 ★
// importCsv 是按列名精确匹配的，对不上就静默写 NULL —— 一张列全空的表
// 比导入失败更难发现。以前这里写成 ASTurnRatio / debtToAsset /
// netCashFlowAct 这些名字，而 baostock 实际给的是 AssetTurnRatio /
// liabilityToAsset / CFOToOR，于是 operation/balance/cashflow/dupont
// 四类共 12 个列永久为 NULL（cashflow 那 7 个列名 baostock 根本不存在）。
//
// DB 列名保持原有命名（脚本里写 "category.field" 引用的就是它），
// 只有 cashflow / dupont 改成 baostock 真实字段的对应名 —— 原来的
// net_cf_act / dupont_equity_multiplier 从来没被填上过值，也没有脚本引用。
static const std::map<String, CategoryDef> CATEGORY_DEFS = {
    {"profit", {
        "盈利能力",
        {
            {"roeAvg", "roe_avg"},
            {"npMargin", "np_margin"},
            {"gpMargin", "gp_margin"},
            {"netProfit", "net_profit"},
            {"epsTTM", "eps_ttm"},
            {"MBRevenue", "mb_revenue"},
            {"totalShare", "total_share"},
            {"liqaShare", "liqa_share"},
        },
    }},
    {"operation", {
        "营运能力",
        {
            {"NRTurnRatio", "nr_turn_ratio"},
            {"NRTurnDays", "nr_turn_days"},
            {"INVTurnRatio", "inv_turn_ratio"},
            {"INVTurnDays", "inv_turn_days"},
            {"CATurnRatio", "ca_turn_ratio"},
            {"AssetTurnRatio", "as_turn_ratio"},
        },
    }},
    {"growth", {
        "成长能力",
        {
            {"YOYEquity", "yoy_equity"},
            {"YOYAsset", "yoy_asset"},
            {"YOYNI", "yoy_ni"},
            {"YOYEPSBasic", "yoy_eps_basic"},
            {"YOYPNI", "yoy_pni"},
        },
    }},
    {"balance", {
        "偿债能力",
        {
            {"currentRatio", "current_ratio"},
            {"quickRatio", "quick_ratio"},
            {"cashRatio", "cash_ratio"},
            {"YOYLiability", "yoy_liability"},
            {"liabilityToAsset", "debt_to_asset"},
            {"assetToEquity", "asset_to_equity"},
        },
    }},
    // baostock 的现金流量接口只给比率，没有绝对金额
    // （没有经营活动现金流净额、没有营业收入、没有税金及附加）。
    {
        "cashflow",
        {
            "现金流量",
            {
                {"CAToAsset", "ca_to_asset"},
                {"NCAToAsset", "nca_to_asset"},
                {"tangibleAssetToAsset", "tangible_asset_to_asset"},
                {"ebitToInterest", "ebit_to_interest"},
                {"CFOToOR", "cfo_to_or"},
                {"CFOToNP", "cfo_to_np"},
                {"CFOToGr", "cfo_to_gr"},
            },
        },
    },
    {"dupont", {
        "杜邦分析",
        {
            {"dupontROE", "dupont_roe"},
            {"dupontAssetStoEquity", "dupont_asset_sto_equity"},
            {"dupontAssetTurn", "dupont_asset_turn"},
            {"dupontPnitoni", "dupont_pnitoni"},
            {"dupontNitogr", "dupont_nitogr"},
            {"dupontTaxBurden", "dupont_tax_burden"},
            {"dupontIntburden", "dupont_intburden"},
            {"dupontEbittogr", "dupont_ebittogr"},
        },
    }},
    // 融资融券明细（日频，交易日粒度）。数据由 tools/fetch_margin_data.py 产出，
    // CSV 列名与服务端类目字段映射一一对应，走通用 importCsv 通道入库。
    // statDate = 交易日；pubDate = 交易日 + 1 天（交易所盘后才公布，
    // 「次日可用」是为了避免当日决策用到当日两融数据造成回测前视）。
    {"margin_daily", {
        "融资融券",
        {
            {"rzBalance", "rz_balance"},
            {"rzBuy", "rz_buy"},
            {"rzRepay", "rz_repay"},
            {"rqVolume", "rq_volume"},
            {"rqSell", "rq_sell"},
            {"rqRepay", "rq_repay"},
            {"rqBalance", "rq_balance"},
            {"totalBalance", "total_balance"},
        },
    }},
};

// ═══════════════════════════════════════════════════════════
//  symbol 编解码（复用 QuoteDB 逻辑）
// ═══════════════════════════════════════════════════════════

int64_t FinanceDB::encodeSymbol(const String& sym) {
    return QuoteDB::encodeSymbol(sym);
}

String FinanceDB::decodeSymbol(int64_t encoded) {
    return QuoteDB::decodeSymbol(encoded);
}

// ═══════════════════════════════════════════════════════════
//  类别工具函数
// ═══════════════════════════════════════════════════════════

bool FinanceDB::isValidCategory(const String& category) {
    return CATEGORY_DEFS.count(category) > 0;
}

String FinanceDB::categoryName(const String& category) {
    auto it = CATEGORY_DEFS.find(category);
    return it != CATEGORY_DEFS.end() ? it->second.name : category;
}

const Vector<std::pair<String, String>>&
FinanceDB::categoryFields(const String& category) {
    static const Vector<std::pair<String, String>> empty;
    auto it = CATEGORY_DEFS.find(category);
    return it != CATEGORY_DEFS.end() ? it->second.field_map : empty;
}

Vector<String> FinanceDB::categoryCsvColumns(const String& category) {
    Vector<String> cols;
    for (const auto& [csv_col, db_col] : categoryFields(category)) {
        cols.push_back(csv_col);
    }
    return cols;
}

int64_t FinanceDB::countWhere(const String& table, const String& where) {
    if (!isInitialized() || !isValidCategory(table)) {
        return -1;
    }
    std::lock_guard<std::recursive_mutex> lock(mtx());

    String sql = fmt::format("SELECT COUNT(*) FROM {}{}{}",
                             table,
                             where.empty() ? "" : " WHERE ",
                             where);
    duckdb_result res;
    if (duckdb_query(conn(), sql.c_str(), &res) != DuckDBSuccess) {
        const char* err = duckdb_result_error(&res);
        SPDLOG_ERROR("[FinanceDB] countWhere failed ({}): {}", sql, err ? err : "unknown");
        duckdb_destroy_result(&res);
        return -1;
    }
    int64_t n = (duckdb_row_count(&res) > 0) ? duckdb_value_int64(&res, 0, 0) : -1;
    duckdb_destroy_result(&res);
    return n;
}

// ═══════════════════════════════════════════════════════════
//  初始化
// ═══════════════════════════════════════════════════════════

FinanceDB& FinanceDB::instance() {
    static FinanceDB inst;
    return inst;
}

FinanceDB::~FinanceDB() = default;

void FinanceDB::ensureTables() {
    ensureDividendTable();
    ensureMarginStockTable();
    // 类别表按需创建（importCsv 时调 ensureTable）
}

// ═══════════════════════════════════════════════════════════
//  动态建表
// ═══════════════════════════════════════════════════════════

void FinanceDB::ensureTable(const String& category) {
    auto it = CATEGORY_DEFS.find(category);
    if (it == CATEGORY_DEFS.end()) return;

    const auto& fields = it->second.field_map;

    String sql = fmt::format(
        "CREATE TABLE IF NOT EXISTS {} (\n"
        "    id          INTEGER,\n"
        "    symbol      BIGINT NOT NULL,\n"
        "    stat_date   TIMESTAMP NOT NULL,\n"
        "    pub_date    TIMESTAMP,\n",
        category);

    for (const auto& [csv_col, db_col] : fields) {
        sql += fmt::format("    {} DOUBLE,\n", db_col);
    }

    sql += "    UNIQUE(symbol, stat_date)\n)";
    exec_unsafe(sql);

    exec_unsafe(fmt::format(
        "CREATE INDEX IF NOT EXISTS idx_{}_sym_date ON {}(symbol, stat_date)",
        category, category));
}

// ═══════════════════════════════════════════════════════════
//  CSV 导入
// ═══════════════════════════════════════════════════════════

int FinanceDB::importCsv(const String& csv_path, const String& category) {
    auto cat_it = CATEGORY_DEFS.find(category);
    if (cat_it == CATEGORY_DEFS.end()) {
        SPDLOG_ERROR("[FinanceDB] Unknown category: {}", category);
        return -1;
    }

    std::lock_guard<std::recursive_mutex> lock(mtx());
    // 没初始化就没有连接，duckdb_query 会拿到空句柄。
    // 以前这条路径没做检查（调用方 RefreshFundamentalData 直接调 importCsv），
    // 结果基本面刷新静默全灭 —— 表没建、没数据，日志里也只有一行 WARN。
    if (!isInitialized()) {
        SPDLOG_ERROR("[FinanceDB] importCsv: FinanceDB not initialized, skip {}/{}",
                     category, csv_path);
        return -1;
    }
    ensureTable(category);

    std::ifstream ifs(csv_path);
    if (!ifs.is_open()) {
        SPDLOG_ERROR("[FinanceDB] Cannot open: {}", csv_path);
        return -1;
    }

    const auto& field_map = cat_it->second.field_map;

    // ── 阶段 1：读取 CSV header，建立列索引映射 ──
    String header_line;
    if (!std::getline(ifs, header_line)) {
        SPDLOG_WARN("[FinanceDB] Empty file: {}", csv_path);
        return 0;
    }
    // 去除 BOM
    if (header_line.size() >= 3 &&
        header_line[0] == '\xEF' && header_line[1] == '\xBB' && header_line[2] == '\xBF') {
        header_line = header_line.substr(3);
    }

    Vector<String> csv_headers;
    {
        std::istringstream ss(header_line);
        String tok;
        while (std::getline(ss, tok, ',')) {
            // 去除 \r
            if (!tok.empty() && tok.back() == '\r') tok.pop_back();
            csv_headers.push_back(tok);
        }
    }

    // 找到 code, pubDate, statDate 和各字段的列索引
    int col_code = -1, col_pub = -1, col_stat = -1;
    std::map<String, int> field_col_idx;  // db_col_name -> csv column index

    for (size_t i = 0; i < csv_headers.size(); i++) {
        const auto& h = csv_headers[i];
        if (h == "code") col_code = static_cast<int>(i);
        else if (h == "pubDate") col_pub = static_cast<int>(i);
        else if (h == "statDate") col_stat = static_cast<int>(i);
        else {
            for (const auto& [csv_col, db_col] : field_map) {
                if (h == csv_col) {
                    field_col_idx[db_col] = static_cast<int>(i);
                    break;
                }
            }
        }
    }

    if (col_stat < 0) {
        SPDLOG_ERROR("[FinanceDB] Missing statDate column in {}", csv_path);
        return -1;
    }

    // 表头里缺的期望列：整个列会全是 NULL。先说清楚，别让「列名写错」变成
    // 一张空列的表（以前 ASTurnRatio / debtToAsset / cashflow 那批列就是这么
    // 永久 NULL 掉的，没人发现）。
    if (!field_col_idx.empty()) {
        Vector<String> missing;
        for (const auto& [csv_col, db_col] : field_map) {
            if (field_col_idx.find(db_col) == field_col_idx.end()) {
                missing.push_back(csv_col);
            }
        }
        if (!missing.empty()) {
            String m;
            for (size_t i = 0; i < missing.size(); i++) {
                if (i > 0) m += ", ";
                m += missing[i];
            }
            SPDLOG_WARN("[FinanceDB] {} 的 CSV 缺少期望列 [{}]，这些列会全部为 NULL: {}",
                        category, m, csv_path);
        }
    }

    // ── 阶段 2：解析数据行 ──
    struct Row {
        int64_t symbol;
        String stat_date;
        String pub_date;
        Vector<double> values;  // 按 field_map 顺序，NaN 用 0 代替
        Vector<bool> valid;     // 标记每个值是否有效
    };
    Vector<Row> rows;
    rows.reserve(64);
    int skipped = 0;

    String line;
    while (std::getline(ifs, line)) {
        if (line.empty()) continue;
        if (!line.empty() && line.back() == '\r') line.pop_back();

        std::istringstream ss(line);
        String tok;
        Vector<String> cols;
        while (std::getline(ss, tok, ',')) cols.push_back(tok);

        Row r;
        // symbol
        if (col_code >= 0 && col_code < static_cast<int>(cols.size())) {
            r.symbol = encodeSymbol(toInternalSymbol(cols[col_code]));
        } else {
            skipped++;
            continue;
        }
        // stat_date
        if (col_stat < static_cast<int>(cols.size())) {
            r.stat_date = cols[col_stat];
        } else {
            skipped++;
            continue;
        }
        // 日期格式必须是 YYYY-MM-DD：格式不对的行直接跳过，不要让 DuckDB 的
        // 类型转换错误把整个文件打回（以前一行坏数据就废掉整批）。
        if (!IsYmdDate(r.stat_date)) {
            skipped++;
            continue;
        }
        // pub_date
        if (col_pub >= 0 && col_pub < static_cast<int>(cols.size())) {
            r.pub_date = cols[col_pub];
        }
        if (!r.pub_date.empty() && !IsYmdDate(r.pub_date)) {
            r.pub_date.clear();
        }

        // 各字段值
        r.values.resize(field_map.size(), 0.0);
        r.valid.resize(field_map.size(), false);
        for (size_t fi = 0; fi < field_map.size(); fi++) {
            const auto& [csv_col, db_col] = field_map[fi];
            auto idx_it = field_col_idx.find(db_col);
            if (idx_it != field_col_idx.end() &&
                idx_it->second < static_cast<int>(cols.size())) {
                const auto& val_str = cols[idx_it->second];
                if (!val_str.empty()) {
                    try {
                        double v = std::stod(val_str);
                        // nan / inf 拼进 SQL 会变成裸 token，语句直接解析失败
                        if (std::isfinite(v)) {
                            r.values[fi] = v;
                            r.valid[fi] = true;
                        }
                    } catch (...) {
                        // 空值或无效值，保持 0 + false
                    }
                }
            }
        }
        rows.push_back(std::move(r));
    }
    ifs.close();

    if (skipped > 0) {
        SPDLOG_WARN("[FinanceDB] {} 跳过 {} 行格式不合法的数据", csv_path, skipped);
    }
    if (rows.empty()) {
        SPDLOG_WARN("[FinanceDB] No valid rows in {}", csv_path);
        return 0;
    }

    // ── 阶段 3：分块构建批量 INSERT SQL ──
    //
    // 单条 INSERT 不能超过 ~500 行：超过之后 DuckDB 的 ART 索引在高频
    // ON CONFLICT upsert 下会损坏，而损坏是不可修复的（必须删库重建）。
    // 两融明细每天约 3750 行，正好踩在这条线上，所以这里必须分块。
    // 所有块在同一个事务里，失败一起回滚。
    const size_t CHUNK_SIZE = 500;

    String insert_head = fmt::format("INSERT INTO {} (symbol, stat_date, pub_date", category);
    for (const auto& [csv_col, db_col] : field_map) {
        insert_head += ", " + db_col;
    }
    insert_head += ") VALUES ";

    String upsert_tail = " ON CONFLICT(symbol, stat_date) DO UPDATE SET pub_date=excluded.pub_date";
    for (const auto& [csv_col, db_col] : field_map) {
        upsert_tail += fmt::format(",{}=excluded.{}", db_col, db_col);
    }

    // ── 阶段 4：执行 ──
    exec("BEGIN TRANSACTION");
    for (size_t start = 0; start < rows.size(); start += CHUNK_SIZE) {
        size_t end = std::min(start + CHUNK_SIZE, rows.size());

        String sql;
        sql.reserve((end - start) * 256 + 512);
        sql += insert_head;

        for (size_t i = start; i < end; i++) {
            const auto& r = rows[i];
            if (i > start) sql += ", ";

            sql += fmt::format("({},'{}','{}'", r.symbol, r.stat_date, r.pub_date);
            for (size_t fi = 0; fi < field_map.size(); fi++) {
                if (r.valid[fi]) {
                    sql += fmt::format(",{:.6f}", r.values[fi]);
                } else {
                    sql += ",NULL";
                }
            }
            sql += ")";
        }
        sql += upsert_tail;

        duckdb_result result;
        duckdb_state state = duckdb_query(conn(), sql.c_str(), &result);
        if (state != DuckDBSuccess) {
            const char* err = duckdb_result_error(&result);
            SPDLOG_ERROR("[FinanceDB] Batch insert failed for {} ({} rows {}~{}): {}",
                         category, csv_path, start, end, err ? err : "unknown");
            duckdb_destroy_result(&result);
            exec("ROLLBACK");
            return -1;
        }
        duckdb_destroy_result(&result);
    }
    exec("COMMIT");

    int count = static_cast<int>(rows.size());
    SPDLOG_INFO("[FinanceDB] Imported {} rows into {} from {}", count, category, csv_path);
    return count;
}

// ═══════════════════════════════════════════════════════════
//  查询
// ═══════════════════════════════════════════════════════════

nlohmann::json FinanceDB::query(const String& category,
                                const String& symbol,
                                const String& start_date,
                                const String& end_date,
                                int limit) {
    nlohmann::json result;

    if (!isInitialized()) {
        result["error"] = "FinanceDB not initialized";
        return result;
    }

    if (!isValidCategory(category)) {
        result["error"] = fmt::format("Unknown category: {}", category);
        return result;
    }

    auto cat_it = CATEGORY_DEFS.find(category);
    const auto& field_map = cat_it->second.field_map;

    // 构建 SELECT
    String sql = fmt::format(
        "SELECT symbol, CAST(stat_date AS VARCHAR), CAST(pub_date AS VARCHAR)");
    for (const auto& [csv_col, db_col] : field_map) {
        sql += ", " + db_col;
    }
    sql += fmt::format(" FROM {}", category);

    bool has_where = false;
    if (!symbol.empty()) {
        int64_t sym_encoded = encodeSymbol(symbol);
        sql += fmt::format(" WHERE symbol = {}", sym_encoded);
        has_where = true;
    }
    if (!start_date.empty()) {
        sql += fmt::format("{} stat_date >= '{}'", has_where ? " AND" : " WHERE", start_date);
        has_where = true;
    }
    if (!end_date.empty()) {
        sql += fmt::format("{} stat_date <= '{}'", has_where ? " AND" : " WHERE", end_date);
    }

    // 用 DESC + LIMIT 取最新的 N 条记录（修复：原来 ASC 会取最老的 N 条）
    // 但调用方（如 FundamentalNode）期望数据按时间顺序排列（旧→新），
    // 所以查询后需要反转结果
    sql += fmt::format(" ORDER BY stat_date DESC LIMIT {}", limit);

    std::lock_guard<std::recursive_mutex> lock(mtx());
    duckdb_result res;
    if (duckdb_query(conn(), sql.c_str(), &res) != DuckDBSuccess) {
        const char* err = duckdb_result_error(&res);
        result["error"] = fmt::format("Query failed: {}", err ? err : "unknown");
        duckdb_destroy_result(&res);
        return result;
    }

    idx_t row_count = duckdb_row_count(&res);

    result["code"] = symbol;
    result["category"] = category;
    result["count"] = static_cast<int>(row_count);

    nlohmann::json::array_t data;
    // 从后往前遍历，实现反转（DESC 查询结果 → ASC 返回给调用方）
    for (idx_t i = row_count; i > 0; i--) {
        nlohmann::json row;
        int64_t sym_encoded = duckdb_value_int64(&res, 0, i - 1);
        row["code"] = decodeSymbol(sym_encoded);
        row["stat_date"] = duckdb_value_varchar(&res, 1, i - 1);
        row["pub_date"] = duckdb_value_varchar(&res, 2, i - 1);

        for (size_t fi = 0; fi < field_map.size(); fi++) {
            const auto& [csv_col, db_col] = field_map[fi];
            if (duckdb_value_is_null(&res, static_cast<idx_t>(3 + fi), i - 1)) {
                row[db_col] = nullptr;
            } else {
                row[db_col] = duckdb_value_double(&res, static_cast<idx_t>(3 + fi), i - 1);
            }
        }
        data.push_back(std::move(row));
    }

    result["data"] = std::move(data);
    duckdb_destroy_result(&res);
    return result;
}

// ═══════════════════════════════════════════════════════════
//  列出表 / symbols
// ═══════════════════════════════════════════════════════════

Vector<String> FinanceDB::listTables() {
    Vector<String> tables;
    if (!isInitialized()) return tables;

    std::lock_guard<std::recursive_mutex> lock(mtx());
    duckdb_result res;
    if (duckdb_query(conn(),
            "SELECT table_name FROM information_schema.tables "
            "WHERE table_schema='main' ORDER BY table_name", &res) == DuckDBSuccess) {
        idx_t rows = duckdb_row_count(&res);
        for (idx_t i = 0; i < rows; i++) {
            tables.push_back(duckdb_value_varchar(&res, 0, i));
        }
    }
    duckdb_destroy_result(&res);
    return tables;
}

Vector<String> FinanceDB::listSymbols(const String& table) {
    Vector<String> symbols;
    if (!isInitialized()) return symbols;

    String sql = fmt::format("SELECT DISTINCT symbol FROM {}", table);
    duckdb_result res;
    std::lock_guard<std::recursive_mutex> lock(mtx());
    if (duckdb_query(conn(), sql.c_str(), &res) == DuckDBSuccess) {
        idx_t rows = duckdb_row_count(&res);
        for (idx_t i = 0; i < rows; i++) {
            int64_t encoded = duckdb_value_int64(&res, 0, i);
            symbols.push_back(decodeSymbol(encoded));
        }
    }
    duckdb_destroy_result(&res);
    return symbols;
}

// ═══════════════════════════════════════════════════════════
//  标级聚合：每个标的的起始日期 / 最新日期 / 行数
// ═══════════════════════════════════════════════════════════

nlohmann::json FinanceDB::queryCategorySymbolRanges(const String& table) {
    nlohmann::json result = nlohmann::json::array();
    if (!isInitialized()) return result;
    if (!isValidCategory(table)) return result;

    String sql = fmt::format(
        "SELECT symbol, strftime(MIN(stat_date), '%Y-%m-%d'), strftime(MAX(stat_date), '%Y-%m-%d'), "
        "COUNT(*) FROM {} GROUP BY symbol ORDER BY symbol",
        table);

    std::lock_guard<std::recursive_mutex> lock(mtx());
    duckdb_result res;
    if (duckdb_query(conn(), sql.c_str(), &res) != DuckDBSuccess) {
        const char* err = duckdb_result_error(&res);
        SPDLOG_ERROR("[FinanceDB] queryCategorySymbolRanges({}): {}", table, err ? err : "unknown");
        duckdb_destroy_result(&res);
        return result;
    }

    idx_t rows = duckdb_row_count(&res);
    for (idx_t i = 0; i < rows; i++) {
        nlohmann::json item;
        int64_t encoded = duckdb_value_int64(&res, 0, i);
        item["symbol"] = decodeSymbol(encoded);
        char* start = duckdb_value_varchar(&res, 1, i);
        char* end = duckdb_value_varchar(&res, 2, i);
        item["start_date"] = start ? start : "";
        item["end_date"] = end ? end : "";
        if (start) duckdb_free(start);
        if (end) duckdb_free(end);
        item["count"] = static_cast<int64_t>(duckdb_value_int64(&res, 3, i));
        result.push_back(std::move(item));
    }
    duckdb_destroy_result(&res);
    return result;
}

// ═══════════════════════════════════════════════════════════
//  删除
// ═══════════════════════════════════════════════════════════

bool FinanceDB::dropTable(const String& table) {
    std::lock_guard<std::recursive_mutex> lock(mtx());
    return exec(fmt::format("DROP TABLE IF EXISTS {}", table));
}

bool FinanceDB::deleteSymbol(const String& table, const String& symbol) {
    int64_t sym_encoded = encodeSymbol(symbol);
    String sql = fmt::format("DELETE FROM {} WHERE symbol = {}", table, sym_encoded);
    std::lock_guard<std::recursive_mutex> lock(mtx());
    bool ok = exec(sql);
    if (ok) {
        SPDLOG_INFO("[FinanceDB] Deleted symbol {} from {}", symbol, table);
    } else {
        SPDLOG_ERROR("[FinanceDB] Failed to delete symbol {} from {}", symbol, table);
    }
    return ok;
}

bool FinanceDB::deleteDividendEvent(const String& symbol, const String& ex_date) {
    int64_t sym_encoded = encodeSymbol(symbol);
    // ex_date 入参可能是 "YYYY-MM-DD" 或含时分秒；用 CAST + LIKE 前缀匹配
    String sql = fmt::format(
        "DELETE FROM dividend WHERE symbol = {} AND CAST(ex_dividend_date AS VARCHAR) LIKE '{}%'",
        sym_encoded, ex_date);
    std::lock_guard<std::recursive_mutex> lock(mtx());
    bool ok = exec(sql);
    if (ok) {
        SPDLOG_INFO("[FinanceDB] Deleted dividend event {} for {}", ex_date, symbol);
    } else {
        SPDLOG_ERROR("[FinanceDB] Failed to delete dividend event {} for {}", ex_date, symbol);
    }
    return ok;
}

int FinanceDB::deleteRows(const String& table, const String& symbol,
                          const String& start_date, const String& end_date) {
    if (!isInitialized()) return -1;

    // 表名走类目白名单：表名来自接口参数，不能直接拼进 SQL
    if (!isValidCategory(table)) {
        SPDLOG_ERROR("[FinanceDB] deleteRows: unknown table '{}'", table);
        return -1;
    }
    // 日期必须是 YYYY-MM-DD（同样是防注入 + 防手滑写错格式）
    if (!start_date.empty() && !IsYmdDate(start_date)) {
        SPDLOG_ERROR("[FinanceDB] deleteRows: bad start_date '{}'", start_date);
        return -1;
    }
    if (!end_date.empty() && !IsYmdDate(end_date)) {
        SPDLOG_ERROR("[FinanceDB] deleteRows: bad end_date '{}'", end_date);
        return -1;
    }

    String where;
    if (!symbol.empty()) {
        where = fmt::format(" WHERE symbol = {}", encodeSymbol(symbol));
    }
    if (!start_date.empty()) {
        where += fmt::format("{} stat_date >= '{}'", where.empty() ? " WHERE" : " AND", start_date);
    }
    if (!end_date.empty()) {
        where += fmt::format("{} stat_date <= '{}'", where.empty() ? " WHERE" : " AND", end_date);
    }

    std::lock_guard<std::recursive_mutex> lock(mtx());

    // DuckDB 的 DELETE 不返回行数，先 COUNT 再删
    int64_t rows = 0;
    {
        String count_sql = fmt::format("SELECT COUNT(*) FROM {}{}", table, where);
        duckdb_result res;
        if (duckdb_query(conn(), count_sql.c_str(), &res) == DuckDBSuccess &&
            duckdb_row_count(&res) > 0) {
            rows = duckdb_value_int64(&res, 0, 0);
        }
        duckdb_destroy_result(&res);
    }

    String del_sql = fmt::format("DELETE FROM {}{}", table, where);
    if (!exec(del_sql)) {
        SPDLOG_ERROR("[FinanceDB] deleteRows failed: {}", del_sql);
        return -1;
    }

    SPDLOG_INFO("[FinanceDB] deleteRows: {} rows removed from {} ({})", rows, table,
                where.empty() ? "no filter" : where);
    return static_cast<int>(rows);
}

nlohmann::json FinanceDB::queryCategoryOverview(const String& table, int recent_days) {
    nlohmann::json result;
    result["table"] = table;

    if (!isInitialized()) {
        result["error"] = "FinanceDB not initialized";
        return result;
    }
    if (!isValidCategory(table)) {
        result["error"] = fmt::format("Unknown table: {}", table);
        return result;
    }
    if (recent_days <= 0) recent_days = 30;

    std::lock_guard<std::recursive_mutex> lock(mtx());

    // ── 总量 / 日期范围 ──
    {
        String sql = fmt::format(
            "SELECT COUNT(*), COUNT(DISTINCT symbol), "
            "strftime(MIN(stat_date), '%Y-%m-%d'), strftime(MAX(stat_date), '%Y-%m-%d') "
            "FROM {}", table);
        duckdb_result res;
        if (duckdb_query(conn(), sql.c_str(), &res) != DuckDBSuccess) {
            const char* err = duckdb_result_error(&res);
            result["error"] = fmt::format("Query failed: {}", err ? err : "unknown");
            duckdb_destroy_result(&res);
            return result;
        }
        if (duckdb_row_count(&res) > 0) {
            result["rows"] = duckdb_value_int64(&res, 0, 0);
            result["symbols"] = duckdb_value_int64(&res, 1, 0);
            char* first = duckdb_value_varchar(&res, 2, 0);
            char* last = duckdb_value_varchar(&res, 3, 0);
            result["start_date"] = first ? first : "";
            result["latest_date"] = last ? last : "";
            if (first) duckdb_free(first);
            if (last) duckdb_free(last);
        }
        duckdb_destroy_result(&res);
    }

    // ── 近 N 个交易日每天的行数 ──
    result["recent"] = nlohmann::json::array();
    {
        String sql = fmt::format(
            "SELECT strftime(stat_date, '%Y-%m-%d') AS d, COUNT(*) AS c FROM {} "
            "GROUP BY d ORDER BY d DESC LIMIT {}", table, recent_days);
        duckdb_result res;
        if (duckdb_query(conn(), sql.c_str(), &res) == DuckDBSuccess) {
            idx_t n = duckdb_row_count(&res);
            for (idx_t i = 0; i < n; ++i) {
                char* d = duckdb_value_varchar(&res, 0, i);
                nlohmann::json item;
                item["date"] = d ? d : "";
                item["rows"] = duckdb_value_int64(&res, 1, i);
                if (d) duckdb_free(d);
                result["recent"].push_back(item);
            }
        }
        duckdb_destroy_result(&res);
    }

    return result;
}

// 类目表的入库体检
//
// 回答四个问题：
//   1. 这张表在不在、行数与标的数、最新报告期到哪天
//   2. 每列有多少 NULL（列名写错 → 整列 NULL，这里能直接看出来）
//   3. pub_date 有多少行缺失或早于 stat_date（公告日早于报告期 = 时间穿越）
//   4. stat_date 有多少行不是季末（不是季末说明抓错了报告期）
nlohmann::json FinanceDB::queryCategoryHealth(const String& table) {
    nlohmann::json result;
    result["table"] = table;

    if (!isInitialized()) {
        result["error"] = "FinanceDB not initialized";
        return result;
    }
    if (!isValidCategory(table)) {
        result["error"] = fmt::format("Unknown table: {}", table);
        return result;
    }

    const auto& fields = categoryFields(table);
    std::lock_guard<std::recursive_mutex> lock(mtx());

    // ── 总量 / 日期范围 / 日期合法性 ──
    String sql = fmt::format(
        "SELECT COUNT(*), COUNT(DISTINCT symbol), "
        "strftime(MIN(stat_date), '%Y-%m-%d'), strftime(MAX(stat_date), '%Y-%m-%d'), "
        "SUM(CASE WHEN pub_date IS NULL THEN 1 ELSE 0 END), "
        "SUM(CASE WHEN pub_date < stat_date THEN 1 ELSE 0 END), "
        // 注意用单个 %：fmt::format 只处理 {}，不会把 %% 还原成 %，
        // 写成 %%m 会让 DuckDB 的 strftime 输出字面量 %m 而不是月份。
        "SUM(CASE WHEN strftime('%m-%d', stat_date) NOT IN "
        "('03-31','06-30','09-30','12-31') THEN 1 ELSE 0 END) "
        "FROM {}", table);

    for (const auto& [csv_col, db_col] : fields) {
        sql += fmt::format(", SUM(CASE WHEN {} IS NULL THEN 1 ELSE 0 END)", db_col);
    }

    duckdb_result res;
    if (duckdb_query(conn(), sql.c_str(), &res) != DuckDBSuccess) {
        const char* err = duckdb_result_error(&res);
        result["error"] = fmt::format("Query failed: {}", err ? err : "unknown");
        duckdb_destroy_result(&res);
        return result;
    }
    if (duckdb_row_count(&res) > 0) {
        int64_t rows = duckdb_value_int64(&res, 0, 0);
        result["rows"] = rows;
        result["symbols"] = duckdb_value_int64(&res, 1, 0);
        char* first = duckdb_value_varchar(&res, 2, 0);
        char* last = duckdb_value_varchar(&res, 3, 0);
        result["start_date"] = first ? first : "";
        result["latest_date"] = last ? last : "";
        if (first) duckdb_free(first);
        if (last) duckdb_free(last);
        result["pub_date_missing"] = duckdb_value_int64(&res, 4, 0);
        result["pub_date_before_stat"] = duckdb_value_int64(&res, 5, 0);
        result["stat_date_not_quarter_end"] = duckdb_value_int64(&res, 6, 0);

        // 每列的 NULL 数
        result["null_counts"] = nlohmann::json::object();
        for (size_t i = 0; i < fields.size(); i++) {
            const auto& [csv_col, db_col] = fields[i];
            result["null_counts"][db_col] = duckdb_value_int64(&res, 7 + i, 0);
        }
    }
    duckdb_destroy_result(&res);

    return result;
}

// ═══════════════════════════════════════════════════════════
//  dividend 表 — 建表
// ═══════════════════════════════════════════════════════════

void FinanceDB::ensureDividendTable() {
    exec(
        "CREATE TABLE IF NOT EXISTS dividend ("
        "  id               INTEGER,"
        "  symbol           BIGINT NOT NULL,"
        "  announce_date    TIMESTAMP,"
        "  report_year      VARCHAR,"
        "  ex_dividend_date TIMESTAMP NOT NULL,"
        "  record_date      TIMESTAMP,"
        "  implement_date   TIMESTAMP,"
        "  bonus_per_10     DOUBLE DEFAULT 0,"
        "  transfer_per_10  DOUBLE DEFAULT 0,"
        "  cash_per_10      DOUBLE DEFAULT 0,"
        "  allot_per_10     DOUBLE DEFAULT 0,"
        "  allot_price      DOUBLE DEFAULT 0,"
        "  ex_div_price     DOUBLE,"
        "  action_type      TINYINT DEFAULT 0,"
        "  UNIQUE(symbol, ex_dividend_date)"
        ")"
    );
    exec("CREATE INDEX IF NOT EXISTS idx_dividend_ex_date "
         "ON dividend(ex_dividend_date DESC)");
    exec("CREATE INDEX IF NOT EXISTS idx_dividend_symbol "
         "ON dividend(symbol, ex_dividend_date)");
}

// ═══════════════════════════════════════════════════════════
//  dividend 表 — CSV 导入
// ═══════════════════════════════════════════════════════════

int FinanceDB::importDividendCsv(const String& csv_path) {
    std::lock_guard<std::recursive_mutex> lock(mtx());
    ensureDividendTable();

    std::ifstream ifs(csv_path);
    if (!ifs.is_open()) {
        SPDLOG_ERROR("[FinanceDB] Cannot open: {}", csv_path);
        return -1;
    }

    // ── 解析 header，建立列索引 ──
    String header_line;
    if (!std::getline(ifs, header_line)) {
        SPDLOG_WARN("[FinanceDB] Empty file: {}", csv_path);
        return 0;
    }
    // 去 BOM
    if (header_line.size() >= 3 &&
        header_line[0] == '\xEF' && header_line[1] == '\xBB' && header_line[2] == '\xBF') {
        header_line = header_line.substr(3);
    }

    Vector<String> csv_headers;
    {
        std::istringstream ss(header_line);
        String tok;
        while (std::getline(ss, tok, ',')) {
            if (!tok.empty() && tok.back() == '\r') tok.pop_back();
            csv_headers.push_back(tok);
        }
    }

    // 列名 → 索引映射
    auto colIdx = [&](const String& name) -> int {
        for (size_t i = 0; i < csv_headers.size(); i++) {
            if (csv_headers[i] == name) return static_cast<int>(i);
        }
        return -1;
    };

    int c_symbol   = colIdx("symbol");
    int c_announce = colIdx("announce_date");
    int c_year     = colIdx("report_year");
    int c_ex_div   = colIdx("ex_dividend_date");
    int c_record   = colIdx("record_date");
    int c_impl     = colIdx("implement_date");
    int c_bonus    = colIdx("bonus_per_10");
    int c_transfer = colIdx("transfer_per_10");
    int c_cash     = colIdx("cash_per_10");
    int c_allot    = colIdx("allot_per_10");
    int c_allot_p  = colIdx("allot_price");
    int c_ex_price = colIdx("ex_div_price");
    int c_action   = colIdx("action_type");

    if (c_symbol < 0 || c_ex_div < 0) {
        SPDLOG_ERROR("[FinanceDB] dividend CSV missing required columns (symbol/ex_dividend_date): {}", csv_path);
        return -1;
    }

    SPDLOG_INFO("[FinanceDB] Parsing {}: {} columns, c_symbol={}, c_ex_div={}", csv_path, csv_headers.size(), c_symbol, c_ex_div);

    // ── 解析数据行 ──
    struct DivRow {
        int64_t symbol;
        String announce_date;
        String report_year;
        String ex_dividend_date;
        String record_date;
        String implement_date;
        double bonus_per_10;
        double transfer_per_10;
        double cash_per_10;
        double allot_per_10;
        double allot_price;
        String ex_div_price;
        int action_type;
    };
    Vector<DivRow> rows;
    rows.reserve(64);
    int total_lines = 0, skipped_empty_sym = 0, skipped_empty_date = 0;

    auto safeDouble = [](const String& s) -> double {
        if (s.empty()) return 0.0;
        try { return std::stod(s); } catch (...) { return 0.0; }
    };
    auto safeInt = [](const String& s) -> int {
        if (s.empty()) return 0;
        try { return std::stoi(s); } catch (...) { return 0; }
    };
    auto getField = [&](const Vector<String>& cols, int idx) -> String {
        if (idx >= 0 && idx < static_cast<int>(cols.size())) return cols[idx];
        return "";
    };

    String line;
    while (std::getline(ifs, line)) {
        if (line.empty()) continue;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        total_lines++;

        std::istringstream ss(line);
        String tok;
        Vector<String> cols;
        while (std::getline(ss, tok, ',')) cols.push_back(tok);

        DivRow r{};
        String sym_str = getField(cols, c_symbol);
        if (sym_str.empty()) { skipped_empty_sym++; continue; }
        // CSV 中的 symbol 可能是外部格式（600111.SH）或纯数字（600111），
        // 必须先转为内部格式（sh.600111）再编码，否则与 QuoteDB/recalcSymbolAdjPrices 的编码不一致
        r.symbol = encodeSymbol(toInternalSymbol(sym_str));

        r.announce_date   = getField(cols, c_announce);
        r.report_year     = getField(cols, c_year);
        r.ex_dividend_date = getField(cols, c_ex_div);
        r.record_date     = getField(cols, c_record);
        r.implement_date  = getField(cols, c_impl);
        r.bonus_per_10    = safeDouble(getField(cols, c_bonus));
        r.transfer_per_10 = safeDouble(getField(cols, c_transfer));
        r.cash_per_10     = safeDouble(getField(cols, c_cash));
        r.allot_per_10    = safeDouble(getField(cols, c_allot));
        r.allot_price     = safeDouble(getField(cols, c_allot_p));
        r.ex_div_price    = getField(cols, c_ex_price);
        r.action_type     = safeInt(getField(cols, c_action));

        if (r.ex_dividend_date.empty()) { skipped_empty_date++; continue; }
        rows.push_back(std::move(r));
    }
    ifs.close();

    SPDLOG_INFO("[FinanceDB] {}: {} data lines, {} valid, {} skipped(empty symbol), {} skipped(empty ex_div_date)",
                csv_path, total_lines, rows.size(), skipped_empty_sym, skipped_empty_date);

    if (rows.empty()) {
        SPDLOG_WARN("[FinanceDB] No valid rows in {}", csv_path);
        return 0;
    }

    // 诊断：输出首行的 symbol 编码，用于验证 toInternalSymbol 转换是否正确
    SPDLOG_INFO("[FinanceDB] dividend import: first row symbol encoded={}, decoded='{}'",
                rows[0].symbol, QuoteDB::decodeSymbol(rows[0].symbol));

    // ── 两阶段 upsert：先 SELECT 找已有键，再预编译 UPDATE/INSERT 逐行处理 ──
    //    不使用 ON CONFLICT：触发 DuckDB ART 索引 bug（参见 QuoteDB::importCsv）
    //
    //    键格式：两侧都归一化到 "YYYY-MM-DD"。
    //    ex_dividend_date 是 TIMESTAMP 列，CSV 里是纯日期串。直接
    //    CAST(ex_dividend_date AS VARCHAR) 得到的是 "2024-05-20 00:00:00"，
    //    与 CSV 侧的 "2024-05-20" 恒不相等 —— existing 永远匹配不上，
    //    upsert 退化成纯 INSERT，第二次导入同一文件就撞
    //    UNIQUE(symbol, ex_dividend_date) 而整文件回滚，接口只能返回 -1。
    //    故：DB 侧先截断到 DATE，CSV 侧取日期部分，两边都输出 "YYYY-MM-DD"。
    auto dateKey = [](const String& s) -> String {
        return s.size() >= 10 ? s.substr(0, 10) : s;
    };

    int64_t sym_encoded = rows[0].symbol;
    String min_ex = dateKey(rows[0].ex_dividend_date);
    String max_ex = min_ex;
    for (const auto& r : rows) {
        String k = dateKey(r.ex_dividend_date);
        if (k < min_ex) min_ex = k;
        if (k > max_ex) max_ex = k;
    }

    exec_unsafe("BEGIN TRANSACTION");

    UnorderedSet<std::string> existing;
    {
        duckdb_result sel;
        // 按整日区间覆盖：存了非午夜时分秒的行也不会被区间边界漏掉
        std::string sql = fmt::format(
            "SELECT CAST(CAST(ex_dividend_date AS DATE) AS VARCHAR) FROM dividend "
            "WHERE symbol = {} AND ex_dividend_date >= CAST('{}' AS DATE) "
            "AND ex_dividend_date < CAST('{}' AS DATE) + INTERVAL 1 DAY",
            sym_encoded, escapeSqlLiteral(min_ex), escapeSqlLiteral(max_ex));
        if (duckdb_query(conn(), sql.c_str(), &sel) != DuckDBSuccess) {
            const char* err = duckdb_result_error(&sel);
            SPDLOG_ERROR("[FinanceDB] select existing ex_date failed: {}", err ? err : "unknown");
            duckdb_destroy_result(&sel);
            exec_unsafe("ROLLBACK");
            return -1;
        }
        idx_t n = duckdb_row_count(&sel);
        for (idx_t i = 0; i < n; ++i) {
            char* s = duckdb_value_varchar(&sel, 0, i);
            if (s) {
                existing.insert(s);
                duckdb_free(s);
            }
        }
        duckdb_destroy_result(&sel);
    }

    duckdb_prepared_statement upd = nullptr;
    if (duckdb_prepare(conn(),
        "UPDATE dividend SET "
        "announce_date=?, report_year=?, record_date=?, implement_date=?, "
        "bonus_per_10=?, transfer_per_10=?, cash_per_10=?, "
        "allot_per_10=?, allot_price=?, ex_div_price=?, action_type=? "
        "WHERE symbol=? AND ex_dividend_date=?",
        &upd) != DuckDBSuccess) {
        const char* err = upd ? duckdb_prepare_error(upd) : "unknown";
        SPDLOG_ERROR("[FinanceDB] prepare dividend UPDATE failed: {}", err ? err : "unknown");
        if (upd) duckdb_destroy_prepare(&upd);
        exec_unsafe("ROLLBACK");
        return -1;
    }

    duckdb_prepared_statement ins = nullptr;
    if (duckdb_prepare(conn(),
        "INSERT INTO dividend (symbol, announce_date, report_year, "
        "ex_dividend_date, record_date, implement_date, bonus_per_10, "
        "transfer_per_10, cash_per_10, allot_per_10, allot_price, "
        "ex_div_price, action_type) "
        "VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?)",
        &ins) != DuckDBSuccess) {
        const char* err = ins ? duckdb_prepare_error(ins) : "unknown";
        SPDLOG_ERROR("[FinanceDB] prepare dividend INSERT failed: {}", err ? err : "unknown");
        if (ins) duckdb_destroy_prepare(&ins);
        duckdb_destroy_prepare(&upd);
        exec_unsafe("ROLLBACK");
        return -1;
    }

    auto bindDate = [&](duckdb_prepared_statement s, idx_t idx, const String& d) -> duckdb_state {
        if (d.empty()) return duckdb_bind_null(s, idx);
        return duckdb_bind_timestamp(s, idx, duckdb_timestamp{FromNaiveTimestamp(d)});
    };
    auto bindOptDouble = [&](duckdb_prepared_statement s, idx_t idx, const String& d) -> duckdb_state {
        if (d.empty()) return duckdb_bind_null(s, idx);
        try { return duckdb_bind_double(s, idx, std::stod(d)); }
        catch (...) { return duckdb_bind_null(s, idx); }
    };

    int updated = 0, inserted = 0;
    for (const auto& r : rows) {
        // 查表键与写入值统一用日期部分（"YYYY-MM-DD"），与 SELECT 侧同格式
        const String ex_key = dateKey(r.ex_dividend_date);
        bool is_update = existing.count(ex_key) > 0;
        duckdb_prepared_statement stmt = is_update ? upd : ins;
        duckdb_state st = DuckDBSuccess;

        if (is_update) {
            if (st == DuckDBSuccess) st = bindDate(stmt, 1, r.announce_date);
            if (st == DuckDBSuccess) st = duckdb_bind_varchar(stmt, 2, r.report_year.c_str());
            if (st == DuckDBSuccess) st = bindDate(stmt, 3, r.record_date);
            if (st == DuckDBSuccess) st = bindDate(stmt, 4, r.implement_date);
            if (st == DuckDBSuccess) st = duckdb_bind_double(stmt, 5, r.bonus_per_10);
            if (st == DuckDBSuccess) st = duckdb_bind_double(stmt, 6, r.transfer_per_10);
            if (st == DuckDBSuccess) st = duckdb_bind_double(stmt, 7, r.cash_per_10);
            if (st == DuckDBSuccess) st = duckdb_bind_double(stmt, 8, r.allot_per_10);
            if (st == DuckDBSuccess) st = duckdb_bind_double(stmt, 9, r.allot_price);
            if (st == DuckDBSuccess) st = bindOptDouble(stmt, 10, r.ex_div_price);
            if (st == DuckDBSuccess) st = duckdb_bind_int8(stmt, 11, r.action_type);
            if (st == DuckDBSuccess) st = duckdb_bind_int64(stmt, 12, sym_encoded);
            if (st == DuckDBSuccess) st = bindDate(stmt, 13, ex_key);
        } else {
            if (st == DuckDBSuccess) st = duckdb_bind_int64(stmt, 1, sym_encoded);
            if (st == DuckDBSuccess) st = bindDate(stmt, 2, r.announce_date);
            if (st == DuckDBSuccess) st = duckdb_bind_varchar(stmt, 3, r.report_year.c_str());
            if (st == DuckDBSuccess) st = bindDate(stmt, 4, ex_key);
            if (st == DuckDBSuccess) st = bindDate(stmt, 5, r.record_date);
            if (st == DuckDBSuccess) st = bindDate(stmt, 6, r.implement_date);
            if (st == DuckDBSuccess) st = duckdb_bind_double(stmt, 7, r.bonus_per_10);
            if (st == DuckDBSuccess) st = duckdb_bind_double(stmt, 8, r.transfer_per_10);
            if (st == DuckDBSuccess) st = duckdb_bind_double(stmt, 9, r.cash_per_10);
            if (st == DuckDBSuccess) st = duckdb_bind_double(stmt, 10, r.allot_per_10);
            if (st == DuckDBSuccess) st = duckdb_bind_double(stmt, 11, r.allot_price);
            if (st == DuckDBSuccess) st = bindOptDouble(stmt, 12, r.ex_div_price);
            if (st == DuckDBSuccess) st = duckdb_bind_int8(stmt, 13, r.action_type);
        }

        if (st != DuckDBSuccess) {
            SPDLOG_ERROR("[FinanceDB] dividend bind failed at ex_date={}", r.ex_dividend_date);
            duckdb_destroy_prepare(&upd);
            duckdb_destroy_prepare(&ins);
            exec_unsafe("ROLLBACK");
            return -1;
        }

        duckdb_result res;
        st = duckdb_execute_prepared(stmt, &res);

        if (st != DuckDBSuccess) {
            // 错误信息必须在 destroy 之前取，否则 DuckDB 原始报错（约束冲突等）
            // 会随 result 一起丢掉，日志里只剩一句没有信息量的 "failed"
            const char* err = duckdb_result_error(&res);
            SPDLOG_ERROR("[FinanceDB] dividend execute_prepared failed at ex_date={}: {}",
                         r.ex_dividend_date, err ? err : "unknown");
        }
        duckdb_destroy_result(&res);

        if (st != DuckDBSuccess) {
            duckdb_destroy_prepare(&upd);
            duckdb_destroy_prepare(&ins);
            exec_unsafe("ROLLBACK");
            return -1;
        }

        if (is_update) ++updated;
        else ++inserted;
    }

    duckdb_destroy_prepare(&upd);
    duckdb_destroy_prepare(&ins);

    exec_unsafe("COMMIT");

    int imported = updated + inserted;
    SPDLOG_INFO("[FinanceDB] Imported {} rows from {} ({} updated, {} inserted)",
                imported, csv_path, updated, inserted);
    return imported;
}

// ═══════════════════════════════════════════════════════════
//  dividend 表 — 批量导入目录下所有 CSV
// ═══════════════════════════════════════════════════════════

int FinanceDB::importAllDividends(const String& dividend_dir, const Set<String>& symbols,
                                  int* failed_files) {
    if (failed_files) *failed_files = 0;
    if (!std::filesystem::exists(dividend_dir)) {
        SPDLOG_INFO("[FinanceDB] dividend directory not found, creating: {}", dividend_dir);
        std::filesystem::create_directories(dividend_dir);
    }

    int total = 0;
    int file_count = 0;
    int skipped_out_of_scope = 0;
    int failed = 0;
    for (auto& entry : std::filesystem::directory_iterator(dividend_dir)) {
        if (!entry.is_regular_file()) continue;
        auto filename = entry.path().filename().string();
        // 匹配 {symbol}_dividend.csv
        if (filename.size() > 13 &&
            filename.substr(filename.size() - 13) == "_dividend.csv") {
            // 文件名形如 600176.SH_dividend.csv → 内部符号 sh.600176
            if (!symbols.empty()) {
                const String stem = filename.substr(0, filename.size() - 13);
                const String internal = toInternalSymbol(stem);
                if (!symbols.count(internal)) {
                    ++skipped_out_of_scope;
                    SPDLOG_INFO("[FinanceDB] Skip dividend file #{}: {} (not in requested scope)",
                                file_count + 1, filename);
                    continue;
                }
            }
            file_count++;
            SPDLOG_INFO("[FinanceDB] Importing dividend file #{}: {}", file_count, filename);
            int n = importDividendCsv(entry.path().string());
            if (n > 0) {
                total += n;
            } else if (n < 0) {
                // importDividendCsv 失败时已回滚该文件。
                // 继续导入后面的文件没问题，但必须让调用方知道这次导入不完整 ——
                // 调用方据此决定是否继续复权重算。
                ++failed;
                SPDLOG_ERROR("[FinanceDB] dividend import FAILED for {} (rolled back)", filename);
            }
        }
    }

    SPDLOG_INFO("[FinanceDB] Scanned {}: {} dividend CSV files found, {} total rows imported"
                " ({} skipped out of scope, {} failed)",
                dividend_dir, file_count, total, skipped_out_of_scope, failed);
    // 成功行数与失败文件数分开回传。早期用负返回值表示"有文件失败"，但那样
    // 会把已成功导入的行数一并丢掉，调用方无法区分"没有数据"（0）和
    // "数据不完整"（部分成功），只能拿到一个无意义的负数。
    if (failed_files) *failed_files = failed;
    return total;
}

// ═══════════════════════════════════════════════════════════
//  dividend 表 — 按日期查询
// ═══════════════════════════════════════════════════════════

nlohmann::json FinanceDB::queryDividendByDate(const String& date) {
    nlohmann::json result;

    if (!isInitialized()) {
        result["error"] = "FinanceDB not initialized";
        return result;
    }

    String sql = fmt::format(
        "SELECT symbol, CAST(announce_date AS VARCHAR), report_year, "
        "CAST(ex_dividend_date AS VARCHAR), CAST(record_date AS VARCHAR), "
        "CAST(implement_date AS VARCHAR), "
        "bonus_per_10, transfer_per_10, cash_per_10, "
        "allot_per_10, allot_price, ex_div_price, action_type "
        "FROM dividend WHERE ex_dividend_date = '{}' "
        "ORDER BY symbol", date);

    std::lock_guard<std::recursive_mutex> lock(mtx());
    duckdb_result res;
    if (duckdb_query(conn(), sql.c_str(), &res) != DuckDBSuccess) {
        const char* err = duckdb_result_error(&res);
        result["error"] = fmt::format("Query failed: {}", err ? err : "unknown");
        duckdb_destroy_result(&res);
        return result;
    }

    idx_t row_count = duckdb_row_count(&res);
    result["date"] = date;
    result["has_corporate_action"] = row_count > 0;
    result["count"] = static_cast<int>(row_count);

    nlohmann::json::array_t data;
    for (idx_t i = 0; i < row_count; i++) {
        nlohmann::json row;
        row["symbol"] = decodeSymbol(duckdb_value_int64(&res, 0, i));
        row["announce_date"] = duckdb_value_varchar(&res, 1, i);
        row["report_year"] = duckdb_value_varchar(&res, 2, i);
        row["ex_dividend_date"] = duckdb_value_varchar(&res, 3, i);
        row["record_date"] = duckdb_value_varchar(&res, 4, i);
        row["implement_date"] = duckdb_value_varchar(&res, 5, i);
        row["bonus_per_10"] = duckdb_value_double(&res, 6, i);
        row["transfer_per_10"] = duckdb_value_double(&res, 7, i);
        row["cash_per_10"] = duckdb_value_double(&res, 8, i);
        row["allot_per_10"] = duckdb_value_double(&res, 9, i);
        row["allot_price"] = duckdb_value_double(&res, 10, i);
        if (!duckdb_value_is_null(&res, 11, i))
            row["ex_div_price"] = duckdb_value_double(&res, 11, i);
        else
            row["ex_div_price"] = nullptr;
        row["action_type"] = duckdb_value_int8(&res, 12, i);
        data.push_back(std::move(row));
    }

    result["data"] = std::move(data);
    duckdb_destroy_result(&res);
    return result;
}

// ═══════════════════════════════════════════════════════════
//  dividend 表 — 按标的查询
// ═══════════════════════════════════════════════════════════

nlohmann::json FinanceDB::queryDividendBySymbol(const String& symbol,
                                                 const String& start_date,
                                                 const String& end_date) {
    nlohmann::json result;

    if (!isInitialized()) {
        result["error"] = "FinanceDB not initialized";
        return result;
    }

    int64_t sym_encoded = encodeSymbol(symbol);
    String sql = fmt::format(
        "SELECT CAST(announce_date AS VARCHAR), report_year, "
        "CAST(ex_dividend_date AS VARCHAR), CAST(record_date AS VARCHAR), "
        "CAST(implement_date AS VARCHAR), "
        "bonus_per_10, transfer_per_10, cash_per_10, "
        "allot_per_10, allot_price, ex_div_price, action_type "
        "FROM dividend WHERE symbol = {}", sym_encoded);

    if (!start_date.empty())
        sql += fmt::format(" AND ex_dividend_date >= '{}'", start_date);
    if (!end_date.empty())
        sql += fmt::format(" AND ex_dividend_date <= '{}'", end_date);

    sql += " ORDER BY ex_dividend_date ASC";

    std::lock_guard<std::recursive_mutex> lock(mtx());
    duckdb_result res;
    if (duckdb_query(conn(), sql.c_str(), &res) != DuckDBSuccess) {
        const char* err = duckdb_result_error(&res);
        result["error"] = fmt::format("Query failed: {}", err ? err : "unknown");
        duckdb_destroy_result(&res);
        return result;
    }

    idx_t row_count = duckdb_row_count(&res);
    result["code"] = symbol;
    result["count"] = static_cast<int>(row_count);

    nlohmann::json::array_t data;
    for (idx_t i = 0; i < row_count; i++) {
        nlohmann::json row;
        row["announce_date"] = duckdb_value_varchar(&res, 0, i);
        row["report_year"] = duckdb_value_varchar(&res, 1, i);
        row["ex_dividend_date"] = duckdb_value_varchar(&res, 2, i);
        row["record_date"] = duckdb_value_varchar(&res, 3, i);
        row["implement_date"] = duckdb_value_varchar(&res, 4, i);
        row["bonus_per_10"] = duckdb_value_double(&res, 5, i);
        row["transfer_per_10"] = duckdb_value_double(&res, 6, i);
        row["cash_per_10"] = duckdb_value_double(&res, 7, i);
        row["allot_per_10"] = duckdb_value_double(&res, 8, i);
        row["allot_price"] = duckdb_value_double(&res, 9, i);
        if (!duckdb_value_is_null(&res, 10, i))
            row["ex_div_price"] = duckdb_value_double(&res, 10, i);
        else
            row["ex_div_price"] = nullptr;
        row["action_type"] = duckdb_value_int8(&res, 11, i);
        data.push_back(std::move(row));
    }

    result["data"] = std::move(data);
    duckdb_destroy_result(&res);
    return result;
}

// ═══════════════════════════════════════════════════════════
//  dividend 表 — 查询全部记录（前端分页用）
// ═══════════════════════════════════════════════════════════

nlohmann::json FinanceDB::queryAllDividends(int limit, int offset) {
    nlohmann::json result;

    if (!isInitialized()) {
        result["error"] = "FinanceDB not initialized";
        return result;
    }

    // 先查总数
    String count_sql = "SELECT COUNT(*) FROM dividend";
    std::lock_guard<std::recursive_mutex> lock(mtx());
    duckdb_result cnt_res;
    if (duckdb_query(conn(), count_sql.c_str(), &cnt_res) != DuckDBSuccess) {
        duckdb_destroy_result(&cnt_res);
        result["error"] = "Count query failed";
        return result;
    }
    int total = 0;
    if (duckdb_row_count(&cnt_res) > 0) {
        total = duckdb_value_int32(&cnt_res, 0, 0);
    }
    duckdb_destroy_result(&cnt_res);

    result["total"] = total;
    if (total == 0) {
        result["data"] = nlohmann::json::array();
        return result;
    }

    String sql = fmt::format(
        "SELECT symbol, CAST(announce_date AS VARCHAR), report_year, "
        "CAST(ex_dividend_date AS VARCHAR), CAST(record_date AS VARCHAR), "
        "CAST(implement_date AS VARCHAR), "
        "bonus_per_10, transfer_per_10, cash_per_10, "
        "allot_per_10, allot_price, ex_div_price, action_type "
        "FROM dividend ORDER BY ex_dividend_date DESC, symbol "
        "LIMIT {} OFFSET {}", limit, offset);

    duckdb_result res;
    if (duckdb_query(conn(), sql.c_str(), &res) != DuckDBSuccess) {
        const char* err = duckdb_result_error(&res);
        result["error"] = fmt::format("Query failed: {}", err ? err : "unknown");
        duckdb_destroy_result(&res);
        return result;
    }

    idx_t row_count = duckdb_row_count(&res);
    nlohmann::json::array_t data;
    for (idx_t i = 0; i < row_count; i++) {
        nlohmann::json row;
        row["symbol"] = decodeSymbol(duckdb_value_int64(&res, 0, i));
        row["announce_date"] = duckdb_value_varchar(&res, 1, i);
        row["report_year"] = duckdb_value_varchar(&res, 2, i);
        row["ex_dividend_date"] = duckdb_value_varchar(&res, 3, i);
        row["record_date"] = duckdb_value_varchar(&res, 4, i);
        row["implement_date"] = duckdb_value_varchar(&res, 5, i);
        row["bonus_per_10"] = duckdb_value_double(&res, 6, i);
        row["transfer_per_10"] = duckdb_value_double(&res, 7, i);
        row["cash_per_10"] = duckdb_value_double(&res, 8, i);
        row["allot_per_10"] = duckdb_value_double(&res, 9, i);
        row["allot_price"] = duckdb_value_double(&res, 10, i);
        if (!duckdb_value_is_null(&res, 11, i))
            row["ex_div_price"] = duckdb_value_double(&res, 11, i);
        else
            row["ex_div_price"] = nullptr;
        row["action_type"] = duckdb_value_int8(&res, 12, i);
        data.push_back(std::move(row));
    }

    result["data"] = std::move(data);
    duckdb_destroy_result(&res);
    return result;
}

// ═══════════════════════════════════════════════════════════
//  dividend 表驱动的后复权价格计算
//  算法: BaoStock 涨跌幅复权法
// ═══════════════════════════════════════════════════════════

nlohmann::json FinanceDB::DividendEvent::toJson() const {
    return {
        {"symbol", symbol},
        {"ex_dividend_date", static_cast<int64_t>(ex_dividend_date)},
        {"cash_per_10", cash_per_10},
        {"bonus_per_10", bonus_per_10},
        {"transfer_per_10", transfer_per_10},
        {"allot_per_10", allot_per_10},
        {"allot_price", allot_price},
        {"ex_div_price", ex_div_price},
        {"action_type", action_type},
    };
}

double FinanceDB::calcEventAdjFactor(double prev_close, const DividendEvent& event) {
    if (prev_close <= 0) return 1.0;

    double ex_ref_price = event.ex_div_price;

    // ex_div_price 缺失时按 baostock 公式反推
    //   ex_ref_price = (P − cash_per_share + allot_per_share × allot_price)
    //                / (1 + stock_per_share + allot_per_share)
    //   其中 stock_per_share = (bonus + transfer) / 10
    //   factor = P / ex_ref_price
    if (ex_ref_price <= 0) {
        double cash_per_share  = event.cash_per_10 / 10.0;
        double stock_per_share = (event.bonus_per_10 + event.transfer_per_10) / 10.0;
        double allot_per_share = event.allot_per_10 / 10.0;
        double divisor = 1.0 + stock_per_share + allot_per_share;
        if (divisor <= 0) return 1.0;
        ex_ref_price = (prev_close - cash_per_share + allot_per_share * event.allot_price)
                     / divisor;
    }

    if (ex_ref_price <= 0) return 1.0;
    return prev_close / ex_ref_price;
}

Vector<FinanceDB::DividendEvent> FinanceDB::getDividendEvents(const String& symbol) {
    Vector<DividendEvent> result;

    if (!isInitialized()) return result;
    int64_t sym = encodeSymbol(symbol);

    String sql = fmt::format(
        "SELECT epoch(ex_dividend_date), cash_per_10, bonus_per_10, "
        "transfer_per_10, allot_per_10, allot_price, ex_div_price, action_type "
        "FROM dividend WHERE symbol = {} ORDER BY ex_dividend_date ASC", sym);

    SPDLOG_INFO("[FinanceDB] getDividendEvents: symbol='{}' encoded={}", symbol, sym);

    std::lock_guard<std::recursive_mutex> lock(mtx());
    duckdb_result res;
    if (duckdb_query(conn(), sql.c_str(), &res) != DuckDBSuccess) {
        const char* err = duckdb_result_error(&res);
        SPDLOG_ERROR("[FinanceDB] getDividendEvents query FAILED: {}", err ? err : "unknown");
        duckdb_destroy_result(&res);
        return result;
    }

    idx_t rows = duckdb_row_count(&res);
    SPDLOG_INFO("[FinanceDB] getDividendEvents: rows={}", rows);
    if (rows == 0) {
        SPDLOG_WARN("[FinanceDB] getDividendEvents: NO dividend events found for symbol='{}' encoded={}. "
                     "Check if dividend CSV was imported with correct symbol format (internal: sh.600111).",
                     symbol, sym);
    }
    result.reserve(rows);
    for (idx_t i = 0; i < rows; i++) {
        DividendEvent e;
        e.symbol = symbol;
        e.ex_dividend_date = static_cast<time_t>(duckdb_value_int64(&res, 0, i));
        e.cash_per_10    = duckdb_value_double(&res, 1, i);
        e.bonus_per_10   = duckdb_value_double(&res, 2, i);
        e.transfer_per_10= duckdb_value_double(&res, 3, i);
        e.allot_per_10   = duckdb_value_double(&res, 4, i);
        e.allot_price    = duckdb_value_double(&res, 5, i);
        e.action_type    = duckdb_value_int8(&res, 7, i);
        if (!duckdb_value_is_null(&res, 6, i))
            e.ex_div_price = duckdb_value_double(&res, 6, i);
        result.push_back(std::move(e));
    }
    duckdb_destroy_result(&res);
    return result;
}

int FinanceDB::recalcSymbolAdjPrices(const String& symbol, const Vector<DividendEvent>& events,
                                     const String& start_time, const String& end_time) {

    if (!isInitialized()) {
        SPDLOG_ERROR("[FinanceDB] recalcSymbolAdjPrices: not initialized");
        return -1;
    }

    // 1. 检查分红事件（由调用方传入，避免重复查询）
    if (events.empty()) {
        SPDLOG_WARN("[FinanceDB] No dividend events for {}, adj_* unchanged", symbol);
        return 0;
    }

    int64_t sym = encodeSymbol(symbol);

    // 2. 通过 QuoteDB 自身连接读取 stock_1d 数据
    //    不用独立连接：DuckDB MVCC 导致独立连接看不到 QuoteDB 主连接刚提交的数据
    std::lock_guard<std::recursive_mutex> lock(mtx());

    struct RawBar {
        time_t datetime;
        double open, close, high, low;
    };
    Vector<RawBar> raw_bars;

    {
        // 停牌 bar（ext bit0）不参与重算：那天没有成交，价格可能是 0/空，
        // 既不该写 adj_*，也不能拿来当其它事件的 prev_close。
        String read_sql = fmt::format(
            "SELECT epoch(datetime), open, close, high, low "
            "FROM stock_1d WHERE symbol = {} AND (ext & 1) = 0", sym);
        // 增量复查只读本次重写过的区间；不传区间时保持原来的全历史重算
        if (!start_time.empty()) read_sql += fmt::format(" AND datetime >= '{}'", start_time);
        if (!end_time.empty())   read_sql += fmt::format(" AND datetime <= '{}'", end_time);
        read_sql += " ORDER BY datetime ASC";

        auto& qdb = QuoteDB::instance();
        std::lock_guard<std::recursive_mutex> qlock(qdb.mtx());
        duckdb_result res;
        if (duckdb_query(qdb.conn(), read_sql.c_str(), &res) != DuckDBSuccess) {
            SPDLOG_ERROR("[FinanceDB] recalcSymbolAdjPrices: read failed: {}",
                         duckdb_result_error(&res));
            duckdb_destroy_result(&res);
            return -1;
        }

        idx_t n = duckdb_row_count(&res);
        SPDLOG_INFO("[FinanceDB] recalc: SELECT returned {} rows, sym_encoded={}, range=[{}, {}]",
                    n, sym, start_time.empty() ? "-inf" : start_time,
                    end_time.empty() ? "+inf" : end_time);
        if (n == 0) {
            duckdb_destroy_result(&res);
            return 0;
        }

        raw_bars.reserve(n);
        for (idx_t i = 0; i < n; i++) {
            RawBar b;
            b.datetime = static_cast<time_t>(duckdb_value_int64(&res, 0, i));
            b.open  = duckdb_value_double(&res, 1, i);
            b.close = duckdb_value_double(&res, 2, i);
            b.high  = duckdb_value_double(&res, 3, i);
            b.low   = duckdb_value_double(&res, 4, i);
            raw_bars.push_back(b);
        }
        duckdb_destroy_result(&res);
    }

    idx_t n = raw_bars.size();

    // 3. 对每个事件，找到 ex_date 之前最近一根 bar 的 close 作为 prev_close。
    //    只读区间时，区间前的 bar 不在 raw_bars 里，所以统一走
    //    (symbol, datetime) 索引单点查询 —— 取数口径与全区间扫描一致，
    //    成本是每事件一次索引查找，远小于为增量复查读一遍整段历史。
    Vector<double> prev_closes(events.size(), 0.0);
    {
        auto& qdb = QuoteDB::instance();
        std::lock_guard<std::recursive_mutex> qlock(qdb.mtx());
        for (size_t i = 0; i < events.size(); i++) {
            char timebuf[32];
            struct tm tm_val;
            time_t t = events[i].ex_dividend_date;
#ifdef _WIN32
            gmtime_s(&tm_val, &t);
#else
            gmtime_r(&t, &tm_val);
#endif
            strftime(timebuf, sizeof(timebuf), "%Y-%m-%d %H:%M:%S", &tm_val);

            String sql = fmt::format(
                "SELECT close FROM stock_1d WHERE symbol = {} AND (ext & 1) = 0 "
                "AND datetime < '{}' ORDER BY datetime DESC LIMIT 1", sym, escapeSqlLiteral(timebuf));
            duckdb_result res;
            if (duckdb_query(qdb.conn(), sql.c_str(), &res) != DuckDBSuccess) {
                SPDLOG_ERROR("[FinanceDB] recalc: prev_close query failed: {}",
                             duckdb_result_error(&res));
                duckdb_destroy_result(&res);
                continue;
            }
            if (duckdb_row_count(&res) > 0) {
                prev_closes[i] = duckdb_value_double(&res, 0, 0);
            }
            duckdb_destroy_result(&res);
            SPDLOG_INFO("[FinanceDB] recalc: event[{}] ex_date={} prev_close={}",
                         i, static_cast<int64_t>(events[i].ex_dividend_date), prev_closes[i]);
        }
    }

    // 4. 为每根 bar 计算累乘因子
    struct BarData {
        time_t datetime;
        double open, close, high, low;
        double adj_factor;
    };
    Vector<BarData> bars;
    bars.reserve(n);

    for (idx_t i = 0; i < n; i++) {
        BarData b;
        b.datetime = raw_bars[i].datetime;
        b.open  = raw_bars[i].open;
        b.close = raw_bars[i].close;
        b.high  = raw_bars[i].high;
        b.low   = raw_bars[i].low;
        b.adj_factor = 1.0;

        // 后复权：把「除权日及之后」的 bar 乘以该事件因子 prev_close/ex_ref (>1)，
        // 使复权序列在除权日保持连续 —— 除权日 raw 价格按 1/factor 下跌，乘上因子后
        // 与前一日的复权价衔接。
        for (size_t e = 0; e < events.size(); e++) {
            if (events[e].ex_dividend_date <= b.datetime && prev_closes[e] > 0) {
                b.adj_factor *= calcEventAdjFactor(prev_closes[e], events[e]);
            }
        }
        bars.push_back(b);
    }

    if (!bars.empty()) {
        SPDLOG_INFO("[FinanceDB] recalc: bar[0] dt={} open={} adj_factor={:.6f}",
                     static_cast<int64_t>(bars[0].datetime), bars[0].open, bars[0].adj_factor);
    }

    // 6. 通过 QuoteDB 自身连接写回复权价格（避免跨连接 MVCC 不可见）
    Vector<QuoteDB::AdjPriceUpdate> updates;
    updates.reserve(bars.size());
    for (auto& b : bars) {
        QuoteDB::AdjPriceUpdate u;
        char timebuf[32];
        struct tm tm_val;
        time_t t = b.datetime;
#ifdef _WIN32
        gmtime_s(&tm_val, &t);
#else
        gmtime_r(&t, &tm_val);
#endif
        strftime(timebuf, sizeof(timebuf), "%Y-%m-%d %H:%M:%S", &tm_val);
        u.datetime = timebuf;
        u.adj_open  = b.open * b.adj_factor;
        u.adj_close = b.close * b.adj_factor;
        u.adj_high  = b.high * b.adj_factor;
        u.adj_low   = b.low * b.adj_factor;
        updates.push_back(std::move(u));
    }

    // 诊断：输出前 3 条 update 的 datetime，用于对比 stock_1d 中实际存储的 datetime 格式
    // 如果 gmtime 产出的 UTC 时间与 stock_1d 中 localtime 写入的时间不一致，UPDATE 将匹配不到行
    for (size_t i = 0; i < std::min(updates.size(), size_t(3)); ++i) {
        SPDLOG_INFO("[FinanceDB] recalc: update[{}] datetime='{}' adj_close={:.4f} "
                     "(epoch={})",
                     i, updates[i].datetime, updates[i].adj_close,
                     static_cast<int64_t>(bars[i].datetime));
    }

    int updated = QuoteDB::instance().updateAdjPrices("stock_1d", sym, updates);

    SPDLOG_INFO("[FinanceDB] Recalculated adj prices for {}: {} bars, {} events, {} updated",
                symbol, bars.size(), events.size(), updated);
    if (updated == 0 && !bars.empty()) {
        SPDLOG_WARN("[FinanceDB] recalc: WARNING! 0 rows updated for {}! "
                     "Possible datetime mismatch between gmtime (UTC) and stock_1d storage (localtime). "
                     "First update datetime='{}', first bar epoch={}",
                     symbol, updates.front().datetime, static_cast<int64_t>(bars.front().datetime));
    }
    return updated;
}

nlohmann::json FinanceDB::recalcAllAdjPrices() {
    nlohmann::json result;

    if (!isInitialized()) {
        result["error"] = "FinanceDB not initialized";
        return result;
    }

    Vector<String> symbols = listSymbols("dividend");
    int total_bars = 0;
    nlohmann::json::array_t errors;

    for (auto& sym : symbols) {
        auto events = getDividendEvents(sym);
        int n = recalcSymbolAdjPrices(sym, events);
        if (n < 0) errors.push_back(sym);
        else total_bars += n;
    }

    result["symbols"] = static_cast<int>(symbols.size());
    result["bars"] = total_bars;
    result["errors"] = errors;
    SPDLOG_INFO("[FinanceDB] recalcAllAdjPrices: {} symbols, {} bars, {} errors",
                symbols.size(), total_bars, errors.size());
    return result;
}

// ═══════════════════════════════════════════════════════════
//  宏观数据
// ═══════════════════════════════════════════════════════════

namespace {

// 旧版 macro_data 以 (country, indicator, stat_date) 唯一，承载不了多序列：
// treasury_yield 的 DGS2/DGS5/DGS10/DGS30 抢同一个键，INSERT OR REPLACE
// 只剩最后一条 —— DGS10 根本取不到。新表用 series_key 区分序列。
enum class MacroTableState { Missing, Legacy, Current };

MacroTableState macroTableState(duckdb_connection conn,
                                const String& table,
                                const String& probe_column) {
    String sql = fmt::format(
        "SELECT column_name FROM duckdb_columns() WHERE table_name = '{}'",
        escapeSqlLiteral(table));
    duckdb_result res;
    if (duckdb_query(conn, sql.c_str(), &res) != DuckDBSuccess) {
        duckdb_destroy_result(&res);
        return MacroTableState::Missing;
    }
    idx_t n = duckdb_row_count(&res);
    bool has_probe = false;
    for (idx_t i = 0; i < n; i++) {
        const char* cn = duckdb_value_varchar(&res, 0, i);
        if (cn && probe_column == cn) has_probe = true;
    }
    duckdb_destroy_result(&res);
    if (n == 0) return MacroTableState::Missing;
    return has_probe ? MacroTableState::Current : MacroTableState::Legacy;
}

// 统计日必须是 YYYY-MM-DD：乱码日期（如 M2 的 "2026骞?8鏈堜唤"）在这里
// 就被挡掉，不会等到写库时才炸成「导入失败但计数照样自增」。
bool isValidStatDate(const String& s) {
    int y = 0, m = 0, d = 0;
    if (sscanf(s.c_str(), "%d-%d-%d", &y, &m, &d) != 3) return false;
    return s.size() >= 10 && y > 1900 && m >= 1 && m <= 12 && d >= 1 && d <= 31;
}

}  // namespace

void FinanceDB::ensureMacroTable() {
    // 旧表结构不兼容时改名保留（不删数据），再建新表
    if (macroTableState(conn(), "macro_data", "series_key") == MacroTableState::Legacy) {
        exec_unsafe("ALTER TABLE macro_data RENAME TO macro_data_legacy");
        SPDLOG_WARN("[FinanceDB] 旧版 macro_data 结构不兼容，已改名为 macro_data_legacy"
                    "（数据未删），按新结构重建");
    }

    // 维度表：一条记录 = 一条可独立取值的序列
    exec_unsafe(R"sql(
        CREATE TABLE IF NOT EXISTS macro_series (
            series_key     VARCHAR(80) PRIMARY KEY,
            country        VARCHAR(20) NOT NULL,
            indicator      VARCHAR(50) NOT NULL,
            series_id      VARCHAR(30) NOT NULL DEFAULT '',
            name           VARCHAR(200),
            source         VARCHAR(50),
            unit           VARCHAR(50),
            frequency      VARCHAR(10) NOT NULL DEFAULT '1d',
            UNIQUE(country, indicator, series_id)
        )
    )sql");

    // 事实表：available_date 是可得日，前视防线落在这里
    exec_unsafe(R"sql(
        CREATE TABLE IF NOT EXISTS macro_data (
            series_key     VARCHAR(80) NOT NULL,
            stat_date      TIMESTAMP NOT NULL,
            available_date TIMESTAMP NOT NULL,
            value          DOUBLE,
            updated_at     TIMESTAMP DEFAULT CURRENT_TIMESTAMP,
            UNIQUE(series_key, stat_date)
        )
    )sql");

    exec_unsafe("CREATE INDEX IF NOT EXISTS idx_macro_data_avail "
                "ON macro_data(series_key, available_date DESC)");
}

int FinanceDB::importMacroCsv(const String& csv_path,
                              const String& country,
                              const String& indicator) {
    std::lock_guard<std::recursive_mutex> lock(mtx());
    if (!isInitialized()) {
        SPDLOG_ERROR("[FinanceDB] importMacroCsv: FinanceDB not initialized, skip {}/{}",
                     country, indicator);
        return -1;
    }
    ensureMacroTable();

    std::ifstream ifs(csv_path);
    if (!ifs.is_open()) {
        SPDLOG_ERROR("[FinanceDB] importMacroCsv: cannot open {}", csv_path);
        return -1;
    }

    // ── 表头：series_id,stat_date,value ──
    String header;
    if (!std::getline(ifs, header)) {
        SPDLOG_WARN("[FinanceDB] importMacroCsv: empty file {}", csv_path);
        return 0;
    }
    if (header.size() >= 3 &&
        header[0] == '\xEF' && header[1] == '\xBB' && header[2] == '\xBF') {
        header = header.substr(3);
    }
    int col_series = -1, col_date = -1, col_value = -1;
    {
        std::istringstream ss(header);
        String tok;
        int idx = 0;
        while (std::getline(ss, tok, ',')) {
            if (!tok.empty() && tok.back() == '\r') tok.pop_back();
            if (tok == "series_id") col_series = idx;
            else if (tok == "stat_date") col_date = idx;
            else if (tok == "value") col_value = idx;
            idx++;
        }
    }
    if (col_date < 0 || col_value < 0) {
        SPDLOG_ERROR("[FinanceDB] importMacroCsv: {} 缺少 stat_date / value 列", csv_path);
        return -1;
    }

    // ── 数据行 ──
    Vector<MacroObservation> observations;
    Vector<MacroSeriesInfo> series_meta;
    Map<String, MacroSeriesInfo> meta_cache;   // series_id → 口径
    int skipped = 0;

    String line;
    while (std::getline(ifs, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;

        std::istringstream ss(line);
        String tok;
        Vector<String> cols;
        while (std::getline(ss, tok, ',')) cols.push_back(tok);

        if (col_date >= static_cast<int>(cols.size()) ||
            col_value >= static_cast<int>(cols.size())) {
            skipped++;
            continue;
        }
        String stat_date = cols[col_date];
        if (!isValidStatDate(stat_date)) {
            skipped++;
            continue;
        }
        double value = 0;
        try {
            value = std::stod(cols[col_value]);
        } catch (...) {
            skipped++;
            continue;
        }
        String series_id = (col_series >= 0 && col_series < static_cast<int>(cols.size()))
                               ? cols[col_series] : "";

        auto it = meta_cache.find(series_id);
        if (it == meta_cache.end()) {
            MacroSeriesInfo info;
            resolveMacroSeries(country, indicator, series_id, info);
            it = meta_cache.emplace(series_id, info).first;
            series_meta.push_back(info);
        }

        MacroObservation obs;
        obs._seriesKey = it->second._seriesKey;
        obs._statDate = stat_date;
        obs._availableDate = macroAvailableDate(stat_date, it->second._freq,
                                                it->second._pubLagMonths);
        obs._value = value;
        observations.push_back(std::move(obs));
    }

    int written = writeMacroObservations(observations, series_meta);
    SPDLOG_INFO("[FinanceDB] importMacroCsv {}/{}: {} 行（跳过 {} 行）",
                country, indicator, written, skipped);
    return written;
}

int FinanceDB::importMacroJson(const String& country,
                                const String& indicator,
                                const nlohmann::json& data) {
    if (!data.contains("data") || !data["data"].is_array()) {
        SPDLOG_WARN("[FinanceDB] importMacroJson: invalid data format");
        return -1;
    }

    std::lock_guard<std::recursive_mutex> lock(mtx());
    if (!isInitialized()) {
        SPDLOG_ERROR("[FinanceDB] importMacroJson: FinanceDB not initialized, skip {}/{}",
                     country, indicator);
        return -1;
    }
    ensureMacroTable();

    Vector<MacroObservation> observations;
    Vector<MacroSeriesInfo> series_meta;
    Map<String, MacroSeriesInfo> meta_cache;   // series_id → 口径
    int skipped = 0;

    for (const auto& item : data["data"]) {
        if (!item.contains("date") || !item.contains("value")) {
            skipped++;
            continue;
        }
        if (!item["date"].is_string() || !item["value"].is_number()) {
            skipped++;
            continue;
        }
        String stat_date = item["date"].get<String>();
        if (!isValidStatDate(stat_date)) {
            skipped++;
            continue;
        }
        double value = item["value"].get<double>();
        String series_id = item.contains("series_id") && item["series_id"].is_string()
                               ? item["series_id"].get<String>() : "";

        auto it = meta_cache.find(series_id);
        if (it == meta_cache.end()) {
            MacroSeriesInfo info;
            resolveMacroSeries(country, indicator, series_id, info);
            it = meta_cache.emplace(series_id, info).first;
            series_meta.push_back(info);
        }

        MacroObservation obs;
        obs._seriesKey = it->second._seriesKey;
        obs._statDate = stat_date;
        obs._availableDate = macroAvailableDate(stat_date, it->second._freq,
                                                it->second._pubLagMonths);
        obs._value = value;
        observations.push_back(std::move(obs));
    }

    int written = writeMacroObservations(observations, series_meta);
    SPDLOG_INFO("[FinanceDB] importMacroJson {}/{}: {} 行（跳过 {} 行）",
                country, indicator, written, skipped);
    return written;
}

int FinanceDB::writeMacroObservations(const Vector<MacroObservation>& observations,
                                      const Vector<MacroSeriesInfo>& series_meta) {
    if (observations.empty()) return 0;

    // ── 维度表 ──
    int series_failed = 0;
    for (const auto& s : series_meta) {
        String sql = fmt::format(
            "INSERT INTO macro_series "
            "(series_key, country, indicator, series_id, name, source, unit, frequency) "
            "VALUES ('{}', '{}', '{}', '{}', '{}', '{}', '{}', '{}') "
            "ON CONFLICT (series_key) DO UPDATE SET "
            "name = EXCLUDED.name, source = EXCLUDED.source, "
            "unit = EXCLUDED.unit, frequency = EXCLUDED.frequency",
            escapeSqlLiteral(s._seriesKey), escapeSqlLiteral(s._country),
            escapeSqlLiteral(s._indicator), escapeSqlLiteral(s._seriesId),
            escapeSqlLiteral(s._name), escapeSqlLiteral(macroSourceText(s._source)),
            escapeSqlLiteral(macroUnitText(s._unit)), escapeSqlLiteral(toString(s._freq)));
        if (!exec(sql)) {
            series_failed++;
            SPDLOG_ERROR("[FinanceDB] macro_series 写入失败: {}", s._seriesKey);
        }
    }
    if (series_failed > 0) {
        SPDLOG_ERROR("[FinanceDB] macro_series 有 {} 条写入失败", series_failed);
    }

    // ── 事实表 ──
    // 逐行 upsert 在这个量级会退化（ART 索引 + 高频 ON CONFLICT），
    // 所以先灌进无约束的临时表，再一次性 set-based upsert。
    exec_unsafe("CREATE OR REPLACE TEMP TABLE macro_stage ("
                "series_key VARCHAR, stat_date VARCHAR, "
                "available_date VARCHAR, value DOUBLE)");

    duckdb_prepared_statement stmt = nullptr;
    if (duckdb_prepare(conn(), "INSERT INTO macro_stage VALUES (?, ?, ?, ?)",
                        &stmt) != DuckDBSuccess) {
        SPDLOG_ERROR("[FinanceDB] macro_stage 预编译失败");
        return -1;
    }
    int prepared = 0;
    int failed = 0;
    String last_error;
    for (const auto& o : observations) {
        duckdb_bind_varchar(stmt, 1, o._seriesKey.c_str());
        duckdb_bind_varchar(stmt, 2, o._statDate.c_str());
        duckdb_bind_varchar(stmt, 3, o._availableDate.c_str());
        duckdb_bind_double(stmt, 4, o._value);
        duckdb_result res = {};
        const bool ok = duckdb_execute_prepared(stmt, &res) == DuckDBSuccess;
        if (ok) {
            prepared++;
        } else {
            failed++;
            if (last_error.empty()) {
                const char* err = duckdb_result_error(&res);
                if (!err) err = duckdb_prepare_error(stmt);
                last_error = err ? err : "unknown";
            }
        }
        duckdb_destroy_result(&res);
    }
    duckdb_destroy_prepare(&stmt);
    if (failed > 0) {
        SPDLOG_ERROR("[FinanceDB] macro_stage 有 {} 行写入失败: {}", failed, last_error);
    }

    String upsert = R"sql(
        INSERT INTO macro_data (series_key, stat_date, available_date, value)
        SELECT series_key, CAST(stat_date AS TIMESTAMP),
               CAST(available_date AS TIMESTAMP), value
        FROM macro_stage WHERE true
        ON CONFLICT (series_key, stat_date) DO UPDATE SET
            value = EXCLUDED.value,
            available_date = EXCLUDED.available_date,
            updated_at = now()
    )sql";
    if (!exec(upsert)) {
        SPDLOG_ERROR("[FinanceDB] macro_data 批量 upsert 失败");
        return -1;
    }

    return prepared;
}

nlohmann::json FinanceDB::queryMacro(const String& country,
                                     const String& indicator,
                                     const String& start_date,
                                     const String& end_date,
                                     int limit,
                                     const String& series_id) {
    nlohmann::json result;
    result["data"] = nlohmann::json::array();

    if (!isInitialized()) {
        result["error"] = "FinanceDB not initialized";
        return result;
    }

    std::lock_guard<std::recursive_mutex> lock(mtx());

    String sql = fmt::format(
        "SELECT CAST(d.stat_date AS VARCHAR), d.value, s.series_id "
        "FROM macro_data d JOIN macro_series s ON s.series_key = d.series_key "
        "WHERE s.country = '{}' AND s.indicator = '{}'",
        escapeSqlLiteral(country), escapeSqlLiteral(indicator)
    );

    if (!series_id.empty()) {
        sql += fmt::format(" AND s.series_id = '{}'", escapeSqlLiteral(series_id));
    }
    if (!start_date.empty()) {
        sql += fmt::format(" AND d.stat_date >= '{}'", escapeSqlLiteral(start_date));
    }
    if (!end_date.empty()) {
        sql += fmt::format(" AND d.stat_date <= '{}'", escapeSqlLiteral(end_date));
    }

    sql += fmt::format(" ORDER BY d.stat_date DESC LIMIT {}", limit);

    duckdb_result res;
    if (duckdb_query(conn(), sql.c_str(), &res) != DuckDBSuccess) {
        const char* err = duckdb_result_error(&res);
        result["error"] = fmt::format("Query failed: {}", err ? err : "unknown");
        duckdb_destroy_result(&res);
        return result;
    }

    idx_t row_count = duckdb_row_count(&res);
    for (idx_t i = 0; i < row_count; i++) {
        nlohmann::json item;
        item["date"] = duckdb_value_varchar(&res, 0, i);
        item["value"] = duckdb_value_double(&res, 1, i);
        const char* sid = duckdb_value_varchar(&res, 2, i);
        if (sid && sid[0] != '\0') {
            item["series_id"] = sid;
        }
        result["data"].push_back(item);
    }

    duckdb_destroy_result(&res);

    result["country"] = country;
    result["indicator"] = indicator;
    result["count"] = result["data"].size();

    return result;
}

nlohmann::json FinanceDB::queryMacroAsOf(const String& series_key, const String& datetime) {
    nlohmann::json result;
    result["found"] = false;

    if (!isInitialized()) {
        result["error"] = "FinanceDB not initialized";
        return result;
    }

    std::lock_guard<std::recursive_mutex> lock(mtx());

    // 可得日 ≤ 目标时点的最后一条 —— 前视防线的读取入口
    String sql = fmt::format(
        "SELECT CAST(stat_date AS VARCHAR), CAST(available_date AS VARCHAR), value "
        "FROM macro_data WHERE series_key = '{}' AND available_date <= '{}' "
        "ORDER BY available_date DESC LIMIT 1",
        escapeSqlLiteral(series_key), escapeSqlLiteral(datetime)
    );

    duckdb_result res;
    if (duckdb_query(conn(), sql.c_str(), &res) != DuckDBSuccess) {
        const char* err = duckdb_result_error(&res);
        result["error"] = fmt::format("Query failed: {}", err ? err : "unknown");
        duckdb_destroy_result(&res);
        return result;
    }

    idx_t row_count = duckdb_row_count(&res);
    if (row_count > 0 && !duckdb_value_is_null(&res, 0, 0)) {
        result["found"] = true;
        result["series_key"] = series_key;
        result["stat_date"] = duckdb_value_varchar(&res, 0, 0);
        result["available_date"] = duckdb_value_varchar(&res, 1, 0);
        result["value"] = duckdb_value_double(&res, 2, 0);
    }

    duckdb_destroy_result(&res);
    return result;
}

nlohmann::json FinanceDB::listMacroData() {
    nlohmann::json result;
    result["data"] = nlohmann::json::array();

    if (!isInitialized()) {
        result["error"] = "FinanceDB not initialized";
        return result;
    }

    std::lock_guard<std::recursive_mutex> lock(mtx());

    const char* sql =
        "SELECT s.country, s.indicator, s.series_key, s.series_id, "
        "       COUNT(*) as count, "
        "       MIN(CAST(d.stat_date AS VARCHAR)) as min_date, "
        "       MAX(CAST(d.stat_date AS VARCHAR)) as max_date "
        "FROM macro_data d JOIN macro_series s ON s.series_key = d.series_key "
        "GROUP BY s.country, s.indicator, s.series_key, s.series_id "
        "ORDER BY s.country, s.indicator, s.series_key";

    duckdb_result res;
    if (duckdb_query(conn(), sql, &res) != DuckDBSuccess) {
        const char* err = duckdb_result_error(&res);
        result["error"] = fmt::format("Query failed: {}", err ? err : "unknown");
        duckdb_destroy_result(&res);
        return result;
    }

    idx_t row_count = duckdb_row_count(&res);
    for (idx_t i = 0; i < row_count; i++) {
        nlohmann::json item;
        item["country"] = duckdb_value_varchar(&res, 0, i);
        item["indicator"] = duckdb_value_varchar(&res, 1, i);
        item["series_key"] = duckdb_value_varchar(&res, 2, i);
        item["series_id"] = duckdb_value_varchar(&res, 3, i);
        item["count"] = duckdb_value_int64(&res, 4, i);
        item["min_date"] = duckdb_value_varchar(&res, 5, i);
        item["max_date"] = duckdb_value_varchar(&res, 6, i);
        result["data"].push_back(item);
    }

    duckdb_destroy_result(&res);

    return result;
}

bool FinanceDB::deleteMacroData(const String& country, const String& indicator) {
    if (!isInitialized()) {
        return false;
    }

    std::lock_guard<std::recursive_mutex> lock(mtx());

    String sql = fmt::format(
        "DELETE FROM macro_data WHERE series_key IN "
        "(SELECT series_key FROM macro_series WHERE country = '{}' AND indicator = '{}')",
        escapeSqlLiteral(country), escapeSqlLiteral(indicator)
    );
    bool success = exec(sql);

    String sql_series = fmt::format(
        "DELETE FROM macro_series WHERE country = '{}' AND indicator = '{}'",
        escapeSqlLiteral(country), escapeSqlLiteral(indicator)
    );
    success = exec(sql_series) && success;

    SPDLOG_INFO("[FinanceDB] Deleted macro data: {}/{} (success={})",
                country, indicator, success);
    return success;
}

nlohmann::json FinanceDB::queryMacroMetadata(const String& country, const String& indicator) {
    nlohmann::json result;

    if (!isInitialized()) {
        result["error"] = "FinanceDB not initialized";
        return result;
    }

    std::lock_guard<std::recursive_mutex> lock(mtx());

    // 查询该 country+indicator 的最新更新时间
    String sql = fmt::format(
        "SELECT MAX(CAST(d.updated_at AS VARCHAR)) as latest_update "
        "FROM macro_data d JOIN macro_series s ON s.series_key = d.series_key "
        "WHERE s.country = '{}' AND s.indicator = '{}'",
        escapeSqlLiteral(country), escapeSqlLiteral(indicator)
    );

    duckdb_result res;
    if (duckdb_query(conn(), sql.c_str(), &res) != DuckDBSuccess) {
        duckdb_destroy_result(&res);
        result["exists"] = false;
        return result;
    }

    idx_t row_count = duckdb_row_count(&res);
    if (row_count == 0 || duckdb_value_is_null(&res, 0, 0)) {
        duckdb_destroy_result(&res);
        result["exists"] = false;
        return result;
    }

    result["exists"] = true;
    result["latest_update"] = duckdb_value_varchar(&res, 0, 0);

    duckdb_destroy_result(&res);

    return result;
}

// ═══════════════════════════════════════════════════════════
//  可做空标的（融资融券标的）
// ═══════════════════════════════════════════════════════════

void FinanceDB::ensureMarginStockTable() {
    const char* sql = R"sql(
        CREATE TABLE IF NOT EXISTS margin_stock (
            symbol      BIGINT NOT NULL,
            exchange    VARCHAR(10) NOT NULL,
            updated_at  TIMESTAMP DEFAULT CURRENT_TIMESTAMP,
            UNIQUE(symbol)
        )
    )sql";
    exec_unsafe(sql);

    exec_unsafe("CREATE INDEX IF NOT EXISTS idx_margin_stock_exchange "
                "ON margin_stock(exchange)");
}

int FinanceDB::importMarginStocks(const nlohmann::json& data) {
    if (!data.contains("data") || !data["data"].is_array()) {
        SPDLOG_WARN("[FinanceDB] importMarginStocks: invalid data format");
        return -1;
    }

    std::lock_guard<std::recursive_mutex> lock(mtx());
    ensureMarginStockTable();

    // 先把行解析出来再动表：本函数是全量刷新（DELETE + INSERT），而调用方是
    // 无人值守的定时任务（Server::Schedules 每周六 20:00）。抓取失败或返回
    // 空列表时若照常 DELETE，会把现有名单清干净，让所有 allowShort 策略
    // 静默退化成纯做多 —— 宁可保持旧数据不动。
    Vector<std::pair<int64_t, String>> rows;
    rows.reserve(1024);
    for (const auto& item : data["data"]) {
        if (!item.contains("code") || !item.contains("exchange")) {
            continue;
        }
        try {
            int64_t sym_encoded = encodeSymbol(toInternalSymbol(item["code"].get<String>()));
            rows.emplace_back(sym_encoded, item["exchange"].get<String>());
        } catch (const std::exception& e) {
            SPDLOG_WARN("[FinanceDB] importMarginStocks: skip malformed code '{}': {}",
                        item["code"].dump(), e.what());
        }
    }

    if (rows.empty()) {
        SPDLOG_WARN("[FinanceDB] importMarginStocks: no valid rows, keeping existing table intact");
        return 0;
    }

    exec_unsafe("BEGIN TRANSACTION");
    exec_unsafe("DELETE FROM margin_stock");

    int count = 0;
    for (const auto& [sym_encoded, exchange] : rows) {
        String sql = fmt::format(
            "INSERT INTO margin_stock (symbol, exchange, updated_at) "
            "VALUES ({}, '{}', CURRENT_TIMESTAMP)",
            sym_encoded, escapeSqlLiteral(exchange)
        );
        exec_unsafe(sql);
        count++;
    }
    exec_unsafe("COMMIT");

    SPDLOG_INFO("[FinanceDB] Imported {} margin stocks (shortable stocks)", count);
    return count;
}

nlohmann::json FinanceDB::queryMarginStocks(const String& exchange) {
    nlohmann::json result;
    result["data"] = nlohmann::json::array();

    if (!isInitialized()) {
        result["error"] = "FinanceDB not initialized";
        return result;
    }

    std::lock_guard<std::recursive_mutex> lock(mtx());

    String sql = "SELECT symbol, exchange, CAST(updated_at AS VARCHAR) FROM margin_stock";
    if (!exchange.empty()) {
        sql += fmt::format(" WHERE exchange = '{}'", exchange);
    }
    sql += " ORDER BY symbol";

    duckdb_result res;
    if (duckdb_query(conn(), sql.c_str(), &res) != DuckDBSuccess) {
        const char* err = duckdb_result_error(&res);
        result["error"] = fmt::format("Query failed: {}", err ? err : "unknown");
        duckdb_destroy_result(&res);
        return result;
    }

    idx_t row_count = duckdb_row_count(&res);
    for (idx_t i = 0; i < row_count; i++) {
        nlohmann::json item;
        int64_t sym_encoded = duckdb_value_int64(&res, 0, i);
        // decodeSymbol → get_symbol 按 _type 分支，future/option 会去查 CTP/ETF 期权
        // 注册表。表里若混入非 stock 的行（脏数据或脚本写错），.at() 会抛
        // std::out_of_range —— 那会让 SignalNode::ensureMarginStockData 整个炸掉，
        // 策略直接 500。名单是"缺一条无所谓、多一条崩全局"的性质，这里逐行兜住。
        try {
            item["code"] = decodeSymbol(sym_encoded);
        } catch (const std::exception& e) {
            SPDLOG_WARN("[FinanceDB] queryMarginStocks: skip undecodable row symbol_id={} ({})",
                        sym_encoded, e.what());
            continue;
        }
        item["exchange"] = duckdb_value_varchar(&res, 1, i);
        item["updated_at"] = duckdb_value_varchar(&res, 2, i);
        result["data"].push_back(item);
    }

    duckdb_destroy_result(&res);

    result["count"] = result["data"].size();
    return result;
}

bool FinanceDB::isMarginStock(const String& symbol) {
    if (!isInitialized()) {
        return false;
    }

    int64_t sym_encoded = encodeSymbol(symbol);

    std::lock_guard<std::recursive_mutex> lock(mtx());

    String sql = fmt::format(
        "SELECT COUNT(*) FROM margin_stock WHERE symbol = {}",
        sym_encoded
    );

    duckdb_result res;
    if (duckdb_query(conn(), sql.c_str(), &res) != DuckDBSuccess) {
        duckdb_destroy_result(&res);
        return false;
    }

    bool is_margin = false;
    if (duckdb_row_count(&res) > 0) {
        int count = duckdb_value_int32(&res, 0, 0);
        is_margin = (count > 0);
    }

    duckdb_destroy_result(&res);
    return is_margin;
}

bool FinanceDB::queryMarginDailyRange(const String& start_date,
                                      const String& end_date,
                                      Vector<MarginDailyRow>& out) {
    out.clear();
    std::lock_guard<std::recursive_mutex> lock(mtx());
    if (!isInitialized()) return false;

    String sql = "SELECT CAST(stat_date AS VARCHAR), symbol, rz_balance, rz_buy, rz_repay, "
                 "rq_balance, total_balance FROM margin_daily";
    bool has_where = false;
    if (!start_date.empty()) {
        sql += " WHERE stat_date >= '" + escapeSqlLiteral(start_date) + "'";
        has_where = true;
    }
    if (!end_date.empty()) {
        sql += has_where ? " AND " : " WHERE ";
        sql += "stat_date <= '" + escapeSqlLiteral(end_date) + "'";
    }
    sql += " ORDER BY stat_date";

    duckdb_result res;
    if (duckdb_query(conn(), sql.c_str(), &res) != DuckDBSuccess) {
        duckdb_destroy_result(&res);
        return false;
    }
    const idx_t rows = duckdb_row_count(&res);
    out.reserve(static_cast<size_t>(rows));
    for (idx_t i = 0; i < rows; ++i) {
        MarginDailyRow r;
        char* d = duckdb_value_varchar(&res, 0, i);
        r._statDate = d ? String(d, std::min<size_t>(std::strlen(d), 10)) : "";
        if (d) duckdb_free(d);
        const int64_t enc = duckdb_value_int64(&res, 1, i);
        std::memcpy(&r._symbol, &enc, sizeof(symbol_t));
        r._rzBalance = duckdb_value_is_null(&res, 2, i) ? 0.0 : duckdb_value_double(&res, 2, i);
        r._rzBuy = duckdb_value_is_null(&res, 3, i) ? 0.0 : duckdb_value_double(&res, 3, i);
        r._rzRepay = duckdb_value_is_null(&res, 4, i) ? 0.0 : duckdb_value_double(&res, 4, i);
        r._rqBalance = duckdb_value_is_null(&res, 5, i) ? 0.0 : duckdb_value_double(&res, 5, i);
        r._totalBalance = duckdb_value_is_null(&res, 6, i) ? 0.0 : duckdb_value_double(&res, 6, i);
        out.push_back(std::move(r));
    }
    duckdb_destroy_result(&res);
    return true;
}
