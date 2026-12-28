#include "Handler/QuoteDataHandler.h"
#include "Util/QuoteDB.h"
#include "Util/data.h"
#include "server.h"
#include <filesystem>
#include <fstream>
#include <sstream>
#include "json.hpp"
#include <fmt/format.h>

namespace fs = std::filesystem;

void QuoteDataHandler::post(const httplib::Request& req, httplib::Response& res) {
    // 解析 JSON 请求
    QuoteDataRequest data_req;
    std::string error_msg;
    if (!parseRequest(req.body, data_req, error_msg)) {
        res.status = 400;
        nlohmann::json resp;
        resp["error"] = error_msg;
        res.set_content(resp.dump(), "application/json");
        return;
    }

    // 初始化 QuoteDB（如果未初始化）
    auto& quoteDB = QuoteDB::instance();
    if (!quoteDB.isInitialized()) {
        auto db_path = _server->GetConfig().GetDatabasePath();
        if (!quoteDB.init(db_path + "/quote", "quote.db")) {
            res.status = 500;
            res.set_content(R"({"error":"QuoteDB not initialized"})", "application/json");
            return;
        }
    }

    // 根据 action 路由
    if (data_req.action == "import") {
        int imported_rows = 0;
        if (!importCsv(data_req, imported_rows, error_msg)) {
            res.status = 500;
            nlohmann::json resp;
            resp["error"] = error_msg;
            res.set_content(resp.dump(), "application/json");
            return;
        }

        nlohmann::json resp;
        resp["message"] = "Import successful";
        resp["table"] = data_req.table;
        resp["symbol"] = data_req.symbol;
        resp["imported_rows"] = imported_rows;
        res.set_content(resp.dump(), "application/json");

    } else if (data_req.action == "export") {
        std::string output;
        if (!exportCsv(data_req, output, error_msg)) {
            res.status = 500;
            nlohmann::json resp;
            resp["error"] = error_msg;
            res.set_content(resp.dump(), "application/json");
            return;
        }

        // 根据格式返回
        if (data_req.format == "json") {
            nlohmann::json resp;
            resp["table"] = data_req.table;
            resp["symbol"] = data_req.symbol;
            resp["data"] = output;
            res.set_content(resp.dump(), "application/json");
        } else {
            res.set_header("Content-Type", "text/csv");
            res.set_header("Content-Disposition",
                          fmt::format("attachment; filename={}_{}.csv", data_req.symbol, data_req.table));
            res.set_content(output, "text/csv");
        }

    } else {
        res.status = 400;
        nlohmann::json resp;
        resp["error"] = "Invalid action. Use 'import' or 'export'";
        res.set_content(resp.dump(), "application/json");
    }
}

// ═══════════════════════════════════════════════════════════
//  DELETE /v0/quote/data — 清理测试数据
// ═══════════════════════════════════════════════════════════

void QuoteDataHandler::del(const httplib::Request& req, httplib::Response& res) {
    // 解析 JSON 请求
    QuoteDataRequest data_req;
    std::string error_msg;
    if (!parseRequest(req.body, data_req, error_msg)) {
        res.status = 400;
        nlohmann::json resp;
        resp["error"] = error_msg;
        res.set_content(resp.dump(), "application/json");
        return;
    }

    data_req.action = "cleanup";

    // 初始化 QuoteDB
    auto& quoteDB = QuoteDB::instance();
    if (!quoteDB.isInitialized()) {
        auto db_path = _server->GetConfig().GetDatabasePath();
        if (!quoteDB.init(db_path + "/quote", "quote.db")) {
            res.status = 500;
            res.set_content(R"({"error":"QuoteDB not initialized"})", "application/json");
            return;
        }
    }

    // 清理数据
    std::string message;
    if (!cleanup(data_req, message, error_msg)) {
        res.status = 500;
        nlohmann::json resp;
        resp["error"] = error_msg;
        res.set_content(resp.dump(), "application/json");
        return;
    }

    nlohmann::json resp;
    resp["message"] = message;
    res.set_content(resp.dump(), "application/json");
}

// ═══════════════════════════════════════════════════════════
//  私有方法实现
// ═══════════════════════════════════════════════════════════

bool QuoteDataHandler::parseRequest(const std::string& json_str,
                                    QuoteDataRequest& req,
                                    std::string& error_msg) {
    try {
        auto json = nlohmann::json::parse(json_str);

        req.action = json.value("action", "");
        req.table = json.value("table", "");
        req.symbol = json.value("symbol", "");
        req.adj_type = json.value("adj", "hfq");
        req.start_time = json.value("start_time", "");
        req.end_time = json.value("end_time", "");
        req.format = json.value("format", "csv");
        req.csv_lines = json.value("data", std::vector<std::string>());
        // data_hfq 缺省时复用 data（常见于测试：同一文件同时作为原始/复权数据）
        req.csv_lines_hfq = json.value("data_hfq", req.csv_lines);

        if (req.action.empty()) {
            error_msg = "Missing required field: action (import/export/cleanup)";
            return false;
        }

        if (req.action != "cleanup" && req.table.empty()) {
            error_msg = "Missing required field: table";
            return false;
        }
        if (req.action != "cleanup" && req.symbol.empty()) {
            error_msg = "Missing required field: symbol";
            return false;
        }
        if (req.action == "import" && req.csv_lines.empty()) {
            error_msg = "Missing required field: data (CSV lines)";
            return false;
        }

        return true;
    } catch (const std::exception& e) {
        error_msg = fmt::format("Invalid JSON: {}", e.what());
        return false;
    }
}

bool QuoteDataHandler::importCsv(const QuoteDataRequest& req,
                                 int& imported_rows,
                                 std::string& error_msg) {
    try {
        std::string name = fmt::format("{}_{}", req.symbol, req.table);
        auto tmp_org = DataUtil::WriteTempCsv(req.csv_lines, name + "_org");
        auto tmp_hfq = DataUtil::WriteTempCsv(req.csv_lines_hfq, name + "_hfq");
        if (tmp_org.empty() || tmp_hfq.empty()) {
            error_msg = "Failed to create temp CSV file";
            DataUtil::CleanupTempFile(tmp_org);
            DataUtil::CleanupTempFile(tmp_hfq);
            return false;
        }

        auto& quoteDB = QuoteDB::instance();
        imported_rows = quoteDB.importCsv(tmp_org, tmp_hfq, req.table, req.symbol);

        DataUtil::CleanupTempFile(tmp_org);
        DataUtil::CleanupTempFile(tmp_hfq);

        if (imported_rows < 0) {
            error_msg = "QuoteDB::importCsv failed";
            return false;
        }

        return true;
    } catch (const std::exception& e) {
        error_msg = fmt::format("Import failed: {}", e.what());
        return false;
    }
}

bool QuoteDataHandler::exportCsv(const QuoteDataRequest& req,
                                 std::string& output,
                                 std::string& error_msg) {
    try {
        auto& quoteDB = QuoteDB::instance();

        // 查询数据
        auto bars = quoteDB.query(req.table, req.symbol, req.start_time, req.end_time, 100000);
        if (bars.empty()) {
            error_msg = fmt::format("No data found for symbol {} in table {}", req.symbol, req.table);
            return false;
        }

        // 日线表只输出日期；分钟表必须保留时分秒 —— 只留日期会把同一天的 N 根
        // bar 压成同一个时间戳，导出的 CSV 无法再导回（QuoteDB 唯一键是
        // (symbol, datetime)），也无法用来验证分钟粒度。
        const std::string& t = req.table;
        const bool daily = (t.size() >= 3 && t.compare(t.size() - 3, 3, "_1d") == 0) ||
                           (t.size() >= 6 && t.compare(t.size() - 6, 6, "_daily") == 0);

        // 构建 CSV
        std::ostringstream oss;
        oss << (daily ? "date" : "datetime")
            << ",open,high,low,close,volume,amount,turnover_rate,adj_open,adj_high,adj_low,adj_close\n";

        for (const auto& bar : bars) {
            const std::string ts = daily ? bar.datetime.substr(0, 10) : bar.datetime;

            oss << fmt::format("{},{:.2f},{:.2f},{:.2f},{:.2f},{},{:.2f},{:.4f},{:.2f},{:.2f},{:.2f},{:.2f}\n",
                             ts,
                             bar.open, bar.high, bar.low, bar.close,
                             bar.volume, bar.amount, bar.turnover_rate,
                             bar.adj_open, bar.adj_high, bar.adj_low, bar.adj_close);
        }

        output = oss.str();
        return true;
    } catch (const std::exception& e) {
        error_msg = fmt::format("Export failed: {}", e.what());
        return false;
    }
}

bool QuoteDataHandler::cleanup(const QuoteDataRequest& req,
                               std::string& message,
                               std::string& error_msg) {
    try {
        auto& quoteDB = QuoteDB::instance();

        DataUtil::DBCleanupOps ops;
        ops.delete_symbol = [&quoteDB](const std::string& t, const std::string& s) {
            return quoteDB.deleteSymbol(t, s);
        };
        ops.drop_table = [&quoteDB](const std::string& t) {
            return quoteDB.dropTable(t);
        };
        ops.list_tables = [&quoteDB]() {
            return quoteDB.listTables();
        };

        auto [ok, msg] = DataUtil::CleanupDBData(req.table, req.symbol, ops);
        if (ok) {
            message = msg;
            return true;
        } else {
            error_msg = msg;
            return false;
        }
    } catch (const std::exception& e) {
        error_msg = fmt::format("Cleanup failed: {}", e.what());
        return false;
    }
}
