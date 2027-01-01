#include "Util/QuoteDB.h"
#include "Util/system.h"
#include "Util/datetime.h"
#include "Util/log.h"
#include "Util/string_algorithm.h"
#include <filesystem>
#include <fstream>
#include <sstream>
#include <cstring>
#include <algorithm>
#include <atomic>

// ═══════════════════════════════════════════════════════════
//  DuckDB 错误辅助
// ═══════════════════════════════════════════════════════════
//
//  DuckDBBaseT::exec() / query() 只返回 bool，会把 DuckDB 的错误文本丢掉，
//  导致「DB 已失效」和「确实没有数据」在日志和接口上完全无法区分。
//  这里用基类的 execWithError() 取到错误文本，并把 FATAL 失效单独告警。

namespace {

// 失效是致命问题且会持续刷屏（每次导入/查询都失败），只告警一次，
// 但要明确告诉运维：必须重启 service 才能恢复。
std::atomic<bool> g_invalidated_warned{false};

void reportDuckDbError(const std::string& what, const std::string& err) {
    if (DuckDBBaseT<QuoteDB>::isInvalidatedError(err)) {
        if (g_invalidated_warned.exchange(true)) return;  // 已告警过，避免刷屏
        SPDLOG_ERROR(
            "[QuoteDB] {} failed: {}\n"
            "[QuoteDB] ★ DuckDB 实例已失效（invalidated），后续所有行情读写都会失败，"
            "行情列表接口 (/v0/quote) 将返回空列表，前端表现为「暂无已导入的行情数据」。\n"
            "[QuoteDB] ★ 处理：立即重启 service 重新打开 quote.db；若重启后仍失败，"
            "需重建索引（DROP INDEX + CREATE INDEX）。\n"
            "[QuoteDB] ★ 根因参考 duckdb/duckdb#27397：自动 checkpoint 未 apply unbound index 的 "
            "buffered replay，导致索引条目丢失/残留，物理 row id 复用后触发 ART 索引损坏。",
            what, err);
        return;
    }
    SPDLOG_ERROR("[QuoteDB] {} failed: {}", what, err);
}

}  // namespace

// ═══════════════════════════════════════════════════════════
//  symbol 编解码
// ═══════════════════════════════════════════════════════════

int64_t QuoteDB::encodeSymbol(const std::string& sym) {
    symbol_t s = to_symbol(sym);
    int64_t val = 0;
    std::memcpy(&val, &s, sizeof(symbol_t));
    return val;
}

std::string QuoteDB::decodeSymbol(int64_t encoded) {
    symbol_t s;
    std::memcpy(&s, &encoded, sizeof(symbol_t));
    return get_symbol(s);
}

// ═══════════════════════════════════════════════════════════
//  表名 / 频率
// ═══════════════════════════════════════════════════════════

std::string QuoteDB::normalizeFreq(const std::string& freq) {
    if (freq == "daily") return "1d";
    return freq;
}

std::string QuoteDB::tableName(const std::string& asset_type, const std::string& freq) {
    return asset_type + "_" + normalizeFreq(freq);
}

// ═══════════════════════════════════════════════════════════
//  单例 / ensureTables
// ═══════════════════════════════════════════════════════════

QuoteDB& QuoteDB::instance() {
    static QuoteDB inst;
    return inst;
}

void QuoteDB::ensureTables() {
    // QuoteDB 表按需创建（importCsv/upsertBar 调 ensureTable），此处不做集中建表
}

// ═══════════════════════════════════════════════════════════
//  按需建表（子类内部使用）
// ═══════════════════════════════════════════════════════════

void QuoteDB::ensureTable(const std::string& table) {
    std::string sql = fmt::format(R"(
        CREATE TABLE IF NOT EXISTS {} (
            id          INTEGER,
            symbol      BIGINT NOT NULL,
            datetime    TIMESTAMP NOT NULL,
            open        DOUBLE,
            close       DOUBLE,
            high        DOUBLE,
            low         DOUBLE,
            volume        BIGINT,
            amount        DOUBLE,
            ext           TINYINT DEFAULT 0,
            adj_open      DOUBLE,
            adj_close     DOUBLE,
            adj_high      DOUBLE,
            adj_low       DOUBLE,
            turnover_rate DOUBLE,
            UNIQUE(symbol, datetime)
        )
    )", table);
    std::string err = execWithError(sql);
    if (!err.empty()) {
        reportDuckDbError(fmt::format("ensureTable({})", table), err);
        return;
    }

    err = execWithError(fmt::format("CREATE INDEX IF NOT EXISTS idx_{}_sym_time ON {}(symbol, datetime)", table, table));
    if (!err.empty()) {
        reportDuckDbError(fmt::format("ensureTable: CREATE INDEX idx_{}_sym_time({})", table, table), err);
    }

    err = execWithError(fmt::format("CREATE INDEX IF NOT EXISTS idx_{}_time ON {}(datetime DESC)", table, table));
    if (!err.empty()) {
        reportDuckDbError(fmt::format("ensureTable: CREATE INDEX idx_{}_time({})", table, table), err);
    }
}

// ═══════════════════════════════════════════════════════════
//  CSV 导入
// ═══════════════════════════════════════════════════════════

int QuoteDB::importCsv(const std::string& org_csv_path,
                       const std::string& hfq_csv_path,
                       const std::string& table,
                       const std::string& symbol_str,
                       bool overwrite) {
    auto t_start = std::chrono::high_resolution_clock::now();

    std::lock_guard<std::recursive_mutex> lock(mtx());

    if (!isInitialized()) {
        SPDLOG_ERROR("[QuoteDB] importCsv: QuoteDB not initialized, skip {}/{}", table, symbol_str);
        return -1;
    }

    ensureTable(table);

    int64_t sym_encoded = encodeSymbol(symbol_str);

    struct Row {
        std::string datetime;
        double open = 0, close = 0, high = 0, low = 0;
        double amount = 0;
        double turnover_rate = 0;
        bool has_turnover_rate = false;
        int64_t volume = 0;
        uint8_t ext = 0;
    };

    // 解析 CSV → Map<datetime, Row>（按 datetime 对齐合并）
    auto parseCsv = [](const std::string& path, Map<String, Row>& out) -> int {
        // 量额字段：空串或解析失败按 0 处理
        auto numOrZero = [](const std::string& s) -> double {
            if (s.empty()) return 0.0;
            try {
                double v = std::stod(s);
                return std::isfinite(v) ? v : 0.0;
            } catch (...) {
                return 0.0;
            }
        };
        std::ifstream ifs(path);
        if (!ifs.is_open()) {
            SPDLOG_ERROR("[QuoteDB] Cannot open: {}", path);
            return -1;
        }

        std::string line;
        bool headerSkipped = false;
        int count = 0;
        while (std::getline(ifs, line)) {
            if (line.empty()) continue;
            if (line.size() >= 3 && line[0] == '\xEF' && line[1] == '\xBB' && line[2] == '\xBF')
                line = line.substr(3);

            std::istringstream ss(line);
            std::string tok;
            std::vector<std::string> cols;
            while (std::getline(ss, tok, ',')) cols.push_back(tok);
            if (cols.size() < 7) continue;

            if (!headerSkipped) {
                std::string first = cols[0];
                std::transform(first.begin(), first.end(), first.begin(), ::tolower);
                if (first == "datetime" || first == "date") {
                    headerSkipped = true;
                    continue;
                }
                headerSkipped = true;
            }

            try {
                Row r;
                r.datetime = cols[0];
                if (r.datetime.length() == 10 && r.datetime[4] == '-' && r.datetime[7] == '-') {
                    r.datetime += " 00:00:00";
                }
                r.open   = std::stod(cols[1]);
                r.close  = std::stod(cols[2]);
                r.high   = std::stod(cols[3]);
                r.low    = std::stod(cols[4]);
                // 停牌日的量额是空串，按 0 收（当天无成交），不丢整行
                r.volume = static_cast<int64_t>(numOrZero(cols[5]));
                r.amount = numOrZero(cols[6]);
                // 第 8 列为日线换手率；分钟线只有 7 列，turnover_rate 保持 NULL
                if (cols.size() >= 8 && !cols[7].empty()) {
                    try {
                        double tr = std::stod(cols[7]);
                        if (std::isfinite(tr)) {
                            r.turnover_rate = tr;
                            r.has_turnover_rate = true;
                        }
                    } catch (...) {
                    }
                }
                r.ext = (r.volume == 0 || (r.open == 0 && r.close == 0 && r.high == 0 && r.low == 0)) ? 0x01 : 0;
                out[r.datetime] = std::move(r);
                ++count;
            } catch (const std::exception& e) {
                SPDLOG_WARN("[QuoteDB] Skip invalid row: {} ({})", line, e.what());
            }
        }
        return count;
    };

    // ── 1. 解析两份 CSV ──
    Map<String, Row> org_rows, hfq_rows;
    int org_count = parseCsv(org_csv_path, org_rows);
    int hfq_count = parseCsv(hfq_csv_path, hfq_rows);

    auto t_parse = std::chrono::high_resolution_clock::now();
    auto parse_ms = std::chrono::duration_cast<std::chrono::milliseconds>(t_parse - t_start).count();
    SPDLOG_INFO("[QuoteDB] CSV parse: org={} hfq={} in {}ms", org_count, hfq_count, parse_ms);

    if (org_rows.empty() && hfq_rows.empty()) {
        SPDLOG_WARN("[QuoteDB] No valid rows in {} / {}", org_csv_path, hfq_csv_path);
        return 0;
    }

    // ── 2. 合并：原始列取 org，adj 列取 hfq，datetime 取并集 ──
    struct MergedRow {
        std::string datetime;
        double open = 0, close = 0, high = 0, low = 0;      // 原始
        double adj_open = 0, adj_close = 0, adj_high = 0, adj_low = 0;  // 复权
        int64_t volume = 0;
        double amount = 0;
        double turnover_rate = 0;
        bool has_turnover_rate = false;
        uint8_t ext = 0;
    };
    std::vector<MergedRow> merged;
    merged.reserve(std::max(org_rows.size(), hfq_rows.size()));

    for (const auto& [dt, r] : org_rows) {
        MergedRow m;
        m.datetime = dt;
        m.open = r.open; m.close = r.close; m.high = r.high; m.low = r.low;
        m.volume = r.volume; m.amount = r.amount;
        m.turnover_rate = r.turnover_rate; m.has_turnover_rate = r.has_turnover_rate;
        m.ext = r.ext;
        auto it = hfq_rows.find(dt);
        if (it != hfq_rows.end()) {
            m.adj_open = it->second.open;
            m.adj_close = it->second.close;
            m.adj_high = it->second.high;
            m.adj_low = it->second.low;
        }
        merged.push_back(std::move(m));
    }
    // hfq 独有（org 缺失）的行：原始列 0，adj 列取 hfq
    for (const auto& [dt, r] : hfq_rows) {
        if (!org_rows.count(dt)) {
            MergedRow m;
            m.datetime = dt;
            m.adj_open = r.open; m.adj_close = r.close;
            m.adj_high = r.high; m.adj_low = r.low;
            m.volume = r.volume; m.amount = r.amount;
            m.turnover_rate = r.turnover_rate; m.has_turnover_rate = r.has_turnover_rate;
            m.ext = r.ext;
            merged.push_back(std::move(m));
        }
    }

    // ── 3. 冲突行预编译 UPDATE + 新行 Appender 插入（同一事务）──
    //    不用 DELETE：Appender 的索引更新是缓冲的（buffered replay），下一次
    //    DELETE 的表扫描触发 ApplyBufferedReplays 回放，与 DELETE 交织会触发
    //    DuckDB ART 索引损坏（BoundIndex::Delete 错误路径格式化 chunk 时卡死）
    if (merged.empty()) {
        SPDLOG_WARN("[QuoteDB] merged empty for {} ({}), skip", table, symbol_str);
        return 0;
    }

    // 覆盖模式：在事务外先 DELETE 该标的所有数据 + CHECKPOINT，
    // 确保 ART 索引完整刷新，避免 DELETE 与 Appender 在同一事务中交织
    // 触发 DuckDB ART 索引损坏（BoundIndex::Delete 错误路径格式化 chunk 时卡死）
    if (overwrite) {
        std::string del_sql = fmt::format(
            "DELETE FROM {} WHERE symbol = {}", table, sym_encoded);
        std::string del_err = execWithError(del_sql);
        if (!del_err.empty()) {
            reportDuckDbError(fmt::format("overwrite: delete existing data ({}/{})", table, symbol_str), del_err);
            return -1;
        }
        std::string ckpt_err = execWithError("CHECKPOINT");
        if (!ckpt_err.empty()) {
            reportDuckDbError(fmt::format("overwrite: CHECKPOINT ({}/{})", table, symbol_str), ckpt_err);
            return -1;
        }
        SPDLOG_INFO("[QuoteDB] overwrite: deleted existing data for {} from {}, proceeding with full insert",
                    symbol_str, table);
    }

    std::string begin_err = execWithError("BEGIN TRANSACTION");
    if (!begin_err.empty()) {
        reportDuckDbError(fmt::format("importCsv: BEGIN TRANSACTION ({}/{})", table, symbol_str), begin_err);
        return -1;
    }
    auto t_begin = std::chrono::high_resolution_clock::now();

    std::string min_dt = merged.front().datetime;
    std::string max_dt = merged.front().datetime;
    for (const auto& m : merged) {
        if (m.datetime < min_dt) min_dt = m.datetime;
        if (m.datetime > max_dt) max_dt = m.datetime;
    }

    // 已有 datetime 集合（限制在本次数据范围内，走 (symbol, datetime) 索引）
    // CAST(datetime AS VARCHAR) 与 appender 写入的 naive 字符串恒等
    UnorderedSet<std::string> existing;
    {
        duckdb_result sel;
        std::string sql = fmt::format(
            "SELECT CAST(datetime AS VARCHAR) FROM {} WHERE symbol = {} AND datetime BETWEEN '{}' AND '{}'",
            table, sym_encoded, escapeSqlLiteral(min_dt), escapeSqlLiteral(max_dt));
        if (duckdb_query(conn(), sql.c_str(), &sel) != DuckDBSuccess) {
            const char* err = duckdb_result_error(&sel);
            reportDuckDbError(fmt::format("select existing datetime ({}/{})", table, symbol_str),
                              err ? std::string(err) : std::string("unknown error"));
            duckdb_destroy_result(&sel);
            exec_unsafe("ROLLBACK");
            return -1;
        }
        idx_t rows = duckdb_row_count(&sel);
        for (idx_t i = 0; i < rows; ++i) {
            char* s = duckdb_value_varchar(&sel, 0, i);
            if (s) {
                existing.insert(s);
                duckdb_free(s);
            }
        }
        duckdb_destroy_result(&sel);
    }

    // 冲突行：预编译 UPDATE（prepare 一次逐行 bind，UNIQUE(symbol,datetime) 索引定位）
    int updated = 0;
    {
        duckdb_prepared_statement upd = nullptr;
        std::string upd_sql = fmt::format(
            "UPDATE {} SET open=?, close=?, high=?, low=?, volume=?, amount=?, turnover_rate=?, ext=?, "
            "adj_open=?, adj_close=?, adj_high=?, adj_low=? WHERE symbol=? AND datetime=?",
            table);
        if (duckdb_prepare(conn(), upd_sql.c_str(), &upd) != DuckDBSuccess) {
            const char* err = upd ? duckdb_prepare_error(upd) : "unknown";
            SPDLOG_ERROR("[QuoteDB] prepare update failed: {}", err ? err : "unknown");
            if (upd) duckdb_destroy_prepare(&upd);
            exec_unsafe("ROLLBACK");
            return -1;
        }

        for (const auto& m : merged) {
            if (!existing.count(m.datetime)) continue;
            duckdb_state st = DuckDBSuccess;
            st = duckdb_bind_double(upd, 1, m.open);
            if (st == DuckDBSuccess) st = duckdb_bind_double(upd, 2, m.close);
            if (st == DuckDBSuccess) st = duckdb_bind_double(upd, 3, m.high);
            if (st == DuckDBSuccess) st = duckdb_bind_double(upd, 4, m.low);
            if (st == DuckDBSuccess) st = duckdb_bind_int64(upd, 5, m.volume);
            if (st == DuckDBSuccess) st = duckdb_bind_double(upd, 6, m.amount);
            if (st == DuckDBSuccess) {
                st = m.has_turnover_rate ? duckdb_bind_double(upd, 7, m.turnover_rate)
                                         : duckdb_bind_null(upd, 7);
            }
            if (st == DuckDBSuccess) st = duckdb_bind_int64(upd, 8, m.ext);
            if (st == DuckDBSuccess) st = duckdb_bind_double(upd, 9, m.adj_open);
            if (st == DuckDBSuccess) st = duckdb_bind_double(upd, 10, m.adj_close);
            if (st == DuckDBSuccess) st = duckdb_bind_double(upd, 11, m.adj_high);
            if (st == DuckDBSuccess) st = duckdb_bind_double(upd, 12, m.adj_low);
            if (st == DuckDBSuccess) st = duckdb_bind_int64(upd, 13, sym_encoded);
            if (st == DuckDBSuccess) st = duckdb_bind_timestamp(upd, 14, duckdb_timestamp{FromNaiveTimestamp(m.datetime)});

            if (st != DuckDBSuccess) {
                SPDLOG_ERROR("[QuoteDB] bind update failed at {}", m.datetime);
                duckdb_destroy_prepare(&upd);
                exec_unsafe("ROLLBACK");
                return -1;
            }

            duckdb_result upd_res;
            st = duckdb_execute_prepared(upd, &upd_res);
            bool ok = (st == DuckDBSuccess);
            if (!ok) {
                const char* err = duckdb_result_error(&upd_res);
                SPDLOG_ERROR("[QuoteDB] update failed at {}: {}", m.datetime, err ? err : "unknown");
            }
            duckdb_destroy_result(&upd_res);
            if (!ok) {
                duckdb_destroy_prepare(&upd);
                exec_unsafe("ROLLBACK");
                return -1;
            }
            ++updated;
        }
        duckdb_destroy_prepare(&upd);
    }

    duckdb_appender appender = nullptr;
    if (duckdb_appender_create(conn(), nullptr, table.c_str(), &appender) != DuckDBSuccess) {
        const char* err = duckdb_appender_error(appender);
        SPDLOG_ERROR("[QuoteDB] appender create failed: {}", err ? err : "unknown");
        duckdb_appender_destroy(&appender);
        exec_unsafe("ROLLBACK");
        return -1;
    }

    bool append_ok = true;
    int inserted = 0;
    for (const auto& m : merged) {
        if (existing.count(m.datetime)) continue;  // 冲突行已走 UPDATE
        // 直接以 VARCHAR 写入 datetime 列：DuckDB 在 flush 时按 naive timestamp
        // 解析（无时区转换），保证 input "YYYY-MM-DD HH:MM:SS" → stored → output 恒等
        duckdb_state st = duckdb_append_null(appender);                    // id
        if (st == DuckDBSuccess) st = duckdb_append_int64(appender, sym_encoded);   // symbol
        if (st == DuckDBSuccess) st = duckdb_append_varchar(appender, m.datetime.c_str());  // datetime
        if (st == DuckDBSuccess) st = duckdb_append_double(appender, m.open);       // open
        if (st == DuckDBSuccess) st = duckdb_append_double(appender, m.close);      // close
        if (st == DuckDBSuccess) st = duckdb_append_double(appender, m.high);       // high
        if (st == DuckDBSuccess) st = duckdb_append_double(appender, m.low);        // low
        if (st == DuckDBSuccess) st = duckdb_append_int64(appender, m.volume);      // volume
        if (st == DuckDBSuccess) st = duckdb_append_double(appender, m.amount);     // amount
        if (st == DuckDBSuccess) st = duckdb_append_int64(appender, m.ext);         // ext
        if (st == DuckDBSuccess) st = duckdb_append_double(appender, m.adj_open);   // adj_open
        if (st == DuckDBSuccess) st = duckdb_append_double(appender, m.adj_close);  // adj_close
        if (st == DuckDBSuccess) st = duckdb_append_double(appender, m.adj_high);   // adj_high
        if (st == DuckDBSuccess) st = duckdb_append_double(appender, m.adj_low);    // adj_low
        if (st == DuckDBSuccess) {
            st = m.has_turnover_rate ? duckdb_append_double(appender, m.turnover_rate)
                                     : duckdb_append_null(appender);                // turnover_rate
        }
        if (st == DuckDBSuccess) st = duckdb_appender_end_row(appender);

        if (st != DuckDBSuccess) {
            const char* err = duckdb_appender_error(appender);
            SPDLOG_ERROR("[QuoteDB] appender append failed at {}: {}", m.datetime, err ? err : "unknown");
            append_ok = false;
            break;
        }
        ++inserted;
    }

    if (append_ok) {
        duckdb_state st = duckdb_appender_flush(appender);
        if (st != DuckDBSuccess) {
            const char* err = duckdb_appender_error(appender);
            SPDLOG_ERROR("[QuoteDB] appender flush failed: {}", err ? err : "unknown");
            append_ok = false;
        }
    }

    duckdb_appender_destroy(&appender);

    if (!append_ok) {
        exec_unsafe("ROLLBACK");
        return -1;
    }

    std::string commit_err = execWithError("COMMIT");
    if (!commit_err.empty()) {
        // COMMIT 失败意味着本次导入并未落盘，绝不能按「已导入」计数返回
        reportDuckDbError(fmt::format("importCsv: COMMIT ({}/{})", table, symbol_str), commit_err);
        return -1;
    }

    // 强制刷写 appender 的 buffered replay 到 ART 索引，
    // 避免后续查询触发 ApplyBufferedReplays 时索引不一致导致 segfault。
    //
    // 用 FORCE CHECKPOINT 而不是 PRAGMA wal_checkpoint(RESTART)：后者在 DuckDB 中
    // 并不存在，每次调用都会报错（历史上已静默失败 660 次，导致 WAL 从不截断、
    // 持续膨胀到 15MB+）。FORCE CHECKPOINT 会立即 checkpoint 并截断 WAL，
    // 且在有并发写事务时等待而不是直接失败。v1.5 / v2.0 语法一致。
    std::string ckpt_err = execWithError("FORCE CHECKPOINT");
    if (!ckpt_err.empty()) {
        reportDuckDbError(fmt::format("importCsv: FORCE CHECKPOINT ({}/{})", table, symbol_str), ckpt_err);
    }

    auto t_commit = std::chrono::high_resolution_clock::now();
    auto commit_ms = std::chrono::duration_cast<std::chrono::milliseconds>(t_commit - t_begin).count();
    SPDLOG_INFO("[QuoteDB] Transaction: {} updated + {} inserted in {}ms (BEGIN to COMMIT)", updated, inserted, commit_ms);

    auto t_end = std::chrono::high_resolution_clock::now();
    auto total_ms = std::chrono::duration_cast<std::chrono::milliseconds>(t_end - t_start).count();
    int total = updated + inserted;
    SPDLOG_INFO("[QuoteDB] Imported {} rows ({}+{}) into {} for {} in {}ms total",
                total, updated, inserted, table, symbol_str, total_ms);
    return total;
}

// ═══════════════════════════════════════════════════════════
//  插入或更新单根 bar
// ═══════════════════════════════════════════════════════════

bool QuoteDB::upsertBar(const std::string& table, const QuoteBar& bar) {
    std::lock_guard<std::recursive_mutex> lock(mtx());
    if (!isInitialized()) return false;

    ensureTable(table);

    int64_t sym_encoded = encodeSymbol(bar.symbol);

    // adj_* 为 0 时用原始价格填充（确保复权价格始终有效）
    double adj_open  = bar.adj_open  > 0 ? bar.adj_open  : bar.open;
    double adj_close = bar.adj_close > 0 ? bar.adj_close : bar.close;
    double adj_high  = bar.adj_high  > 0 ? bar.adj_high  : bar.high;
    double adj_low   = bar.adj_low   > 0 ? bar.adj_low   : bar.low;

    std::string sql = fmt::format(
        "INSERT INTO {} (symbol, datetime, open, close, high, low, volume, amount, turnover_rate, ext, "
        "adj_open, adj_close, adj_high, adj_low) "
        "VALUES ({}, '{}', {:.6f}, {:.6f}, {:.6f}, {:.6f}, {}, {:.4f}, {:.4f}, {}, "
        "{:.6f}, {:.6f}, {:.6f}, {:.6f}) "
        "ON CONFLICT(symbol, datetime) DO UPDATE SET "
        "open=excluded.open, close=excluded.close, high=excluded.high, low=excluded.low, "
        "volume=excluded.volume, amount=excluded.amount, turnover_rate=excluded.turnover_rate, "
        "ext=excluded.ext, "
        "adj_open=excluded.adj_open, adj_close=excluded.adj_close, "
        "adj_high=excluded.adj_high, adj_low=excluded.adj_low",
        table, sym_encoded, bar.datetime,
        bar.open, bar.close, bar.high, bar.low,
        bar.volume, bar.amount, bar.turnover_rate, (int)bar.ext,
        adj_open, adj_close, adj_high, adj_low);

    std::string err = execWithError(sql);
    if (!err.empty()) {
        reportDuckDbError(fmt::format("upsertBar({}, {}@{})", table, bar.symbol, bar.datetime), err);
        return false;
    }
    return true;
}

// ═══════════════════════════════════════════════════════════
//  查询
// ═══════════════════════════════════════════════════════════

std::vector<QuoteBar> QuoteDB::query(const std::string& table,
                                     const std::string& symbol,
                                     const std::string& start_time,
                                     const std::string& end_time,
                                     int limit) {
    std::lock_guard<std::recursive_mutex> lock(mtx());
    std::vector<QuoteBar> result;
    if (!isInitialized()) return result;

    // 检查表是否存在（quote.db 刚创建时表尚未建立）
    auto tables = listTables();
    if (std::find(tables.begin(), tables.end(), table) == tables.end()) {
        // tables 为空通常是 listTables 查询本身失败（错误已单独打点），
        // 而不是真的没有表，提示语要区分开，否则会把「DB 已失效」误读成「表不存在」
        SPDLOG_WARN("[QuoteDB] query: table '{}' not found in main schema (available tables: {})",
                     table, tables.empty() ? "<none, listTables 查询失败或库里确实无表>"
                                           : fmt::format("{}", fmt::join(tables, ", ")));
        return result;
    }

    int64_t sym_encoded = encodeSymbol(symbol);

    std::string sql = fmt::format(
        "SELECT symbol, CAST(datetime AS VARCHAR), open, close, high, low, volume, amount, turnover_rate, ext, "
        "adj_open, adj_close, adj_high, adj_low "
        "FROM {} WHERE symbol = {}", table, sym_encoded);

    if (!start_time.empty())
        sql += fmt::format(" AND datetime >= '{}'", start_time);
    if (!end_time.empty())
        sql += fmt::format(" AND datetime <= '{}'", end_time);

    sql += " ORDER BY datetime ASC";
    if (limit > 0)
        sql += fmt::format(" LIMIT {}", limit);

    duckdb_result res;
    if (duckdb_query(conn(), sql.c_str(), &res) != DuckDBSuccess) {
        const char* err = duckdb_result_error(&res);
        SPDLOG_ERROR("[QuoteDB] Query failed: {} (SQL: {})", err ? err : "unknown",
                     sql.size() > 200 ? sql.substr(0, 200) + "..." : sql);
        duckdb_destroy_result(&res);
        return result;
    }

    idx_t row_count = duckdb_row_count(&res);
    if (row_count == 0) {
        SPDLOG_WARN("[QuoteDB] query: table '{}' exists but returned 0 rows for symbol='{}' (encoded={})",
                     table, symbol, sym_encoded);
    }
    for (idx_t i = 0; i < row_count; i++) {
        QuoteBar bar;
        bar.symbol   = symbol;
        bar.datetime = duckdb_value_varchar(&res, 1, i);
        bar.open     = duckdb_value_double(&res, 2, i);
        bar.close    = duckdb_value_double(&res, 3, i);
        bar.high     = duckdb_value_double(&res, 4, i);
        bar.low      = duckdb_value_double(&res, 5, i);
        bar.volume   = duckdb_value_int64(&res, 6, i);
        bar.amount   = duckdb_value_double(&res, 7, i);
        bar.turnover_rate = duckdb_value_is_null(&res, 8, i)
                                ? 0.0
                                : duckdb_value_double(&res, 8, i);
        bar.ext      = static_cast<uint8_t>(duckdb_value_int8(&res, 9, i));
        bar.adj_open  = duckdb_value_double(&res, 10, i);
        bar.adj_close = duckdb_value_double(&res, 11, i);
        bar.adj_high  = duckdb_value_double(&res, 12, i);
        bar.adj_low   = duckdb_value_double(&res, 13, i);
        result.push_back(std::move(bar));
    }

    duckdb_destroy_result(&res);
    return result;
}

// ═══════════════════════════════════════════════════════════
//  列出表 / symbols
// ═══════════════════════════════════════════════════════════

std::vector<std::string> QuoteDB::listTables() {
    std::lock_guard<std::recursive_mutex> lock(mtx());
    std::vector<std::string> tables;
    if (!isInitialized()) {
        SPDLOG_ERROR("[QuoteDB] listTables: QuoteDB not initialized");
        return tables;
    }

    const std::string sql =
        "SELECT table_name FROM information_schema.tables WHERE table_schema='main' ORDER BY table_name";
    duckdb_result res;
    if (duckdb_query(conn(), sql.c_str(), &res) != DuckDBSuccess) {
        const char* err = duckdb_result_error(&res);
        reportDuckDbError("listTables", err ? std::string(err) : std::string("unknown error"));
        duckdb_destroy_result(&res);
        return tables;
    }
    idx_t rows = duckdb_row_count(&res);
    for (idx_t i = 0; i < rows; i++) {
        tables.push_back(duckdb_value_varchar(&res, 0, i));
    }
    duckdb_destroy_result(&res);
    return tables;
}

std::vector<std::string> QuoteDB::listSymbols(const std::string& table) {
    std::lock_guard<std::recursive_mutex> lock(mtx());
    std::vector<std::string> symbols;
    if (!isInitialized()) {
        SPDLOG_ERROR("[QuoteDB] listSymbols({}): QuoteDB not initialized", table);
        return symbols;
    }

    std::string sql = fmt::format("SELECT DISTINCT symbol FROM {}", table);
    duckdb_result res;
    if (duckdb_query(conn(), sql.c_str(), &res) != DuckDBSuccess) {
        const char* err = duckdb_result_error(&res);
        reportDuckDbError(fmt::format("listSymbols({})", table),
                          err ? std::string(err) : std::string("unknown error"));
        duckdb_destroy_result(&res);
        return symbols;
    }
    idx_t rows = duckdb_row_count(&res);
    for (idx_t i = 0; i < rows; i++) {
        int64_t encoded = duckdb_value_int64(&res, 0, i);
        symbols.push_back(decodeSymbol(encoded));
    }
    duckdb_destroy_result(&res);
    return symbols;
}

// ═══════════════════════════════════════════════════════════
//  删除表 / 标的
// ═══════════════════════════════════════════════════════════

bool QuoteDB::dropTable(const std::string& table) {
    std::lock_guard<std::recursive_mutex> lock(mtx());
    std::string sql = fmt::format("DROP TABLE IF EXISTS {}", table);
    std::string err = execWithError(sql);
    if (!err.empty()) {
        reportDuckDbError(fmt::format("dropTable({})", table), err);
        return false;
    }
    return true;
}

bool QuoteDB::deleteSymbol(const std::string& table, const std::string& symbol) {
    std::lock_guard<std::recursive_mutex> lock(mtx());
    int64_t sym_encoded = encodeSymbol(symbol);
    std::string sql = fmt::format("DELETE FROM {} WHERE symbol = {}", table, sym_encoded);
    std::string err = execWithError(sql);
    if (!err.empty()) {
        reportDuckDbError(fmt::format("deleteSymbol({}, {})", table, symbol), err);
        return false;
    }
    SPDLOG_INFO("[QuoteDB] Deleted symbol {} from {}", symbol, table);
    return true;
}

bool QuoteDB::deleteBar(const std::string& table, const std::string& symbol, const std::string& datetime) {
    std::lock_guard<std::recursive_mutex> lock(mtx());
    int64_t sym_encoded = encodeSymbol(symbol);
    // datetime 入参可能是 "YYYY-MM-DD" 或 "YYYY-MM-DD HH:MM:SS"；datetime 列通常为 TIMESTAMP
    // 用 prefix 匹配保证秒级以下精度差异也能命中
    std::string sql = fmt::format(
        "DELETE FROM {} WHERE symbol = {} AND CAST(datetime AS VARCHAR) LIKE '{}%'",
        table, sym_encoded, datetime);
    std::string err = execWithError(sql);
    if (!err.empty()) {
        reportDuckDbError(fmt::format("deleteBar({}, {}@{})", table, symbol, datetime), err);
        return false;
    }
    SPDLOG_INFO("[QuoteDB] Deleted bar {}@{} from {}", datetime, symbol, table);
    return true;
}

std::vector<QuoteDB::SymbolTimeRange> QuoteDB::getSymbolTimeRanges(const std::string& table) {
    std::lock_guard<std::recursive_mutex> lock(mtx());
    std::vector<SymbolTimeRange> result;
    if (!isInitialized()) {
        SPDLOG_ERROR("[QuoteDB] getSymbolTimeRanges({}): QuoteDB not initialized", table);
        return result;
    }

    std::string sql = fmt::format(
        "SELECT symbol, MIN(datetime), MAX(datetime), COUNT(*) FROM {} GROUP BY symbol ORDER BY symbol",
        table);

    duckdb_result db_result;
    if (duckdb_query(conn(), sql.c_str(), &db_result) != DuckDBSuccess) {
        const char* err = duckdb_result_error(&db_result);
        reportDuckDbError(fmt::format("getSymbolTimeRanges({})", table),
                          err ? std::string(err) : std::string("unknown error"));
        duckdb_destroy_result(&db_result);
        return result;
    }

    idx_t rows = duckdb_row_count(&db_result);
    for (idx_t i = 0; i < rows; i++) {
        SymbolTimeRange range;
        int64_t encoded = duckdb_value_int64(&db_result, 0, i);
        std::memcpy(&range.symbol, &encoded, sizeof(symbol_t));
        char* start = duckdb_value_varchar(&db_result, 1, i);
        range.start_time = start ? start : "";
        if (start) duckdb_free(start);
        char* end = duckdb_value_varchar(&db_result, 2, i);
        range.end_time = end ? end : "";
        if (end) duckdb_free(end);
        range.count = static_cast<int64_t>(duckdb_value_int64(&db_result, 3, i));
        result.push_back(std::move(range));
    }

    duckdb_destroy_result(&db_result);
    if (result.empty()) {
        SPDLOG_WARN("[QuoteDB] getSymbolTimeRanges: table '{}' returned 0 symbols", table);
    }
    return result;
}

int64_t QuoteDB::countInvalidBars(const std::string& table) {
    std::lock_guard<std::recursive_mutex> lock(mtx());
    if (!isInitialized()) {
        SPDLOG_ERROR("[QuoteDB] countInvalidBars({}): QuoteDB not initialized", table);
        return -1;
    }

    // 停牌 bar（ext bit0 置位，或全价为 0）不参与判定 —— 那几天本来就填 0
    String sql = fmt::format(
        "SELECT COUNT(*) FROM {} "
        "WHERE (ext & 1) = 0 "
        "  AND (open > 0 OR close > 0) "
        "  AND (high < open OR high < close OR low > open OR low > close OR high < low)",
        table);

    duckdb_result result;
    if (duckdb_query(conn(), sql.c_str(), &result) != DuckDBSuccess) {
        const char* err = duckdb_result_error(&result);
        reportDuckDbError(fmt::format("countInvalidBars({})", table), err ? err : "unknown");
        duckdb_destroy_result(&result);
        return -1;
    }
    int64_t n = (duckdb_row_count(&result) > 0) ? duckdb_value_int64(&result, 0, 0) : -1;
    duckdb_destroy_result(&result);
    return n;
}

int QuoteDB::updateAdjPrices(const std::string& table, int64_t encoded_symbol,
                             const std::vector<AdjPriceUpdate>& updates) {
    std::lock_guard<std::recursive_mutex> lock(mtx());
    if (!isInitialized()) {
        SPDLOG_ERROR("[QuoteDB] updateAdjPrices({}): QuoteDB not initialized", table);
        return -1;
    }

    std::string begin_err = execWithError("BEGIN TRANSACTION");
    if (!begin_err.empty()) {
        reportDuckDbError(fmt::format("updateAdjPrices: BEGIN TRANSACTION ({})", table), begin_err);
        return -1;
    }

    int updated = 0;
    int failed = 0;
    for (auto& u : updates) {
        String sql = fmt::format(
            "UPDATE {} SET adj_open={:.6f}, adj_close={:.6f}, adj_high={:.6f}, adj_low={:.6f} "
            "WHERE symbol={} AND datetime='{}'",
            table, u.adj_open, u.adj_close, u.adj_high, u.adj_low,
            encoded_symbol, escapeSqlLiteral(u.datetime));
        std::string err = execWithError(sql);
        if (err.empty()) {
            ++updated;
        } else {
            ++failed;
            // 前几条打完整错误，避免 200+ 行全打刷屏
            if (failed <= 3) {
                reportDuckDbError(fmt::format("updateAdjPrices: UPDATE ({}, {})", table, u.datetime), err);
            }
        }
    }

    std::string commit_err = execWithError("COMMIT");
    if (!commit_err.empty()) {
        reportDuckDbError(fmt::format("updateAdjPrices: COMMIT ({})", table), commit_err);
        return -1;
    }

    if (failed > 0) {
        SPDLOG_ERROR("[QuoteDB] updateAdjPrices: {}/{} rows failed for symbol={} in {}",
                     failed, updates.size(), encoded_symbol, table);
    }
    SPDLOG_INFO("[QuoteDB] updateAdjPrices: {} rows updated for symbol={}", updated, encoded_symbol);
    return updated;
}

double QuoteDB::getLatestClose(const std::string& table, const std::string& symbol_str) {
    std::lock_guard<std::recursive_mutex> lock(mtx());
    if (!isInitialized()) {
        SPDLOG_ERROR("[QuoteDB] getLatestClose({}): QuoteDB not initialized", table);
        return 0.0;
    }

    int64_t encoded = encodeSymbol(symbol_str);
    std::string sql = fmt::format(
        "SELECT close FROM {} WHERE symbol = {} ORDER BY datetime DESC LIMIT 1",
        table, encoded);

    duckdb_result result;
    if (duckdb_query(conn(), sql.c_str(), &result) != DuckDBSuccess) {
        const char* err = duckdb_result_error(&result);
        reportDuckDbError(fmt::format("getLatestClose({}, {})", table, symbol_str),
                          err ? std::string(err) : std::string("unknown error"));
        duckdb_destroy_result(&result);
        return 0.0;
    }

    double close = 0.0;
    if (duckdb_row_count(&result) > 0) {
        close = duckdb_value_double(&result, 0, 0);
    }
    duckdb_destroy_result(&result);
    return close;
}

std::vector<QuoteBar> QuoteDB::querySymbols(const std::string& table,
                                            const std::vector<symbol_t>& symbols,
                                            const std::string& start_time,
                                            const std::string& end_time) {
    std::lock_guard<std::recursive_mutex> lock(mtx());
    std::vector<QuoteBar> result;
    if (!isInitialized() || symbols.empty()) return result;

    std::string inList = "(";
    for (size_t i = 0; i < symbols.size(); ++i) {
        int64_t val = 0;
        std::memcpy(&val, &symbols[i], sizeof(symbol_t));
        if (i) inList += ",";
        inList += std::to_string(val);
    }
    inList += ")";

    std::string sql = fmt::format(
        "SELECT symbol, CAST(datetime AS VARCHAR), open, close, high, low, volume, amount, "
        "turnover_rate, ext, adj_open, adj_close, adj_high, adj_low "
        "FROM {} WHERE symbol IN {}", table, inList);
    if (!start_time.empty()) sql += fmt::format(" AND datetime >= '{}'", start_time);
    if (!end_time.empty()) sql += fmt::format(" AND datetime <= '{}'", end_time);
    sql += " ORDER BY symbol, datetime";

    duckdb_result res;
    if (duckdb_query(conn(), sql.c_str(), &res) != DuckDBSuccess) {
        const char* err = duckdb_result_error(&res);
        SPDLOG_ERROR("[QuoteDB] querySymbols failed: {}", err ? err : "unknown");
        duckdb_destroy_result(&res);
        return result;
    }

    const idx_t rows = duckdb_row_count(&res);
    result.reserve(static_cast<size_t>(rows));
    for (idx_t i = 0; i < rows; ++i) {
        QuoteBar bar;
        const int64_t sym = duckdb_value_int64(&res, 0, i);
        bar.symbol = decodeSymbol(sym);
        char* dt = duckdb_value_varchar(&res, 1, i);
        bar.datetime = dt ? dt : "";
        if (dt) duckdb_free(dt);
        bar.open = duckdb_value_double(&res, 2, i);
        bar.close = duckdb_value_double(&res, 3, i);
        bar.high = duckdb_value_double(&res, 4, i);
        bar.low = duckdb_value_double(&res, 5, i);
        bar.volume = duckdb_value_int64(&res, 6, i);
        bar.amount = duckdb_value_double(&res, 7, i);
        bar.turnover_rate = duckdb_value_is_null(&res, 8, i)
                                ? 0.0
                                : duckdb_value_double(&res, 8, i);
        bar.ext = static_cast<uint8_t>(duckdb_value_int8(&res, 9, i));
        bar.adj_open = duckdb_value_double(&res, 10, i);
        bar.adj_close = duckdb_value_double(&res, 11, i);
        bar.adj_high = duckdb_value_double(&res, 12, i);
        bar.adj_low = duckdb_value_double(&res, 13, i);
        result.push_back(std::move(bar));
    }
    duckdb_destroy_result(&res);
    return result;
}
