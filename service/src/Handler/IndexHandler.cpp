#include "Handler/IndexHandler.h"
#include "Data/DownloadBase.h"
#include "ExchangeManager.h"
#include "Util/PythonRunner.h"
#include "Util/string_algorithm.h"
#include "Util/system.h"
#include "json.hpp"
#include "Bridge/exchange.h"
#include "nng/nng.h"
#include "server.h"
#include "std_header.h"
#include <filesystem>
#include <fstream>
#include <string>

namespace {

// 成份股名单的缓存目录，挂在 db_path 下
constexpr const char* kConstituentDir = "/index_constituents";

// 指数代码：纯数字，最长 8 位
bool IsIndexCode(const std::string& s) {
    if (s.empty() || s.size() > 8) return false;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
    }
    return true;
}

void SendIndexError(httplib::Response& res, int status, const std::string& message) {
    nlohmann::json body;
    body["message"] = message;
    res.status = status;
    res.set_content(body.dump(), "application/json");
}

// 取输出末尾若干字符，脚本失败时用来定位原因
std::string Tail(const std::string& s, size_t n) {
    if (s.size() <= n) return s;
    return s.substr(s.size() - n);
}

}  // namespace

IndexHandler::IndexHandler(Server* server): HttpHandler(server),_times(0) {
}

IndexHandler::~IndexHandler() {
}

void IndexHandler::get(const httplib::Request& req, httplib::Response& res) {
    auto action = req.get_param_value("action");
    if (action == "constituents") {
        getConstituents(req, res);
        return;
    }
    if (!action.empty() && action != "quote") {
        SendIndexError(res, 400,
            "invalid action '" + action + "', must be one of quote|constituents");
        return;
    }

    auto exchange = _server->GetExchangeManager()->GetExchangeByType(ExchangeType::EX_HX);
    auto indx1 = to_symbol("000001", "sh");
    auto quote = exchange->GetQuote(indx1);
    nlohmann::json jsn;
    if (quote._time != 0) {
        nlohmann::json info;
        info["code"] = "000001";
        info["price"] = quote._close;
        info["rate"] = quote._close / quote._open - 1;
        jsn.emplace_back(std::move(info));
    } else {
        String cmd = "python tools/quote_index.py " + std::to_string(_times++);
        String output;
        RunCommand(cmd, output);
        Vector<String> lines;
        split(output, lines, "\n");
        if (lines.size() == 1) {
            res.status = 400;
            return;
        }

        for (int i = 1; i < lines.size(); ++i) {
            if ( lines[i].empty())
                break;
            Vector<String> cols;
            // INFO("{}", lines[i]);
            split(lines[i], cols, " ");
            nlohmann::json info;
            info["code"] = cols[1];
            info["price"] = cols[2];
            info["rate"] = cols[3];
            jsn.emplace_back(std::move(info));
        }
    }
    res.status = 200;
    res.set_content(jsn.dump(), "application/json");
}

// GET /v0/index?action=constituents
//   index   指数代码，默认 000001
//   refresh 1 时强制重新抓取，否则优先读缓存
// 名单由 tools/fetch_index_constituents.py 抓取并落成 CSV，这里负责调脚本 + 读表。
void IndexHandler::getConstituents(const httplib::Request& req, httplib::Response& res) {
    auto index = req.get_param_value("index");
    if (index.empty()) index = "000001";
    if (!IsIndexCode(index)) {
        SendIndexError(res, 400, "invalid index '" + index + "', expected 1-8 digits");
        return;
    }

    auto refresh = req.get_param_value("refresh");
    bool force = refresh == "1" || refresh == "true";

    const std::string out_dir = _server->GetConfig().GetDatabasePath() + kConstituentDir;
    const std::string csv_path = out_dir + "/index_cons_" + index + "_constituents.csv";

    if (force || !std::filesystem::exists(csv_path)) {
        INFO("[IndexHandler] 抓取指数 {} 成份股 -> {}", index, out_dir);

        String interpreter = PythonEnv::fromConfig(_server->GetConfig().GetRawConfig()).resolve("");
#ifdef _WIN32
        // Windows 上 python3 是 Microsoft Store 的占位程序，不是真解释器
        if (interpreter == "python3") interpreter = PYTHON_CMD;
#endif

        Vector<String> args;
        args.push_back("--index");
        args.push_back(index);
        args.push_back("--out-dir");
        args.push_back(out_dir);

        String output;
        bool ok = DownloadBase::RunScript(interpreter, "fetch_index_constituents.py", args, output);
        if (!ok) {
            // 副源（交叉校验用的那个）失败时脚本退出码是 4，但 CSV 已经是有效数据，
            // 所以这里只记警告，下面读到 CSV 就照常返回。
            WARN("[IndexHandler] fetch_index_constituents.py 未成功退出: {}",
                 Tail(output, 500));
        }
    }

    Vector<String> cols;
    if (!DownloadBase::ReadCsvHeader(csv_path, cols)) {
        SendIndexError(res, 502, "failed to read constituents csv: " + csv_path);
        return;
    }
    Vector<String> expected = {"symbol", "name"};
    auto missing = DownloadBase::MissingColumns(cols, expected);
    if (!missing.empty()) {
        SendIndexError(res, 500, "constituents csv missing column: " + missing[0]);
        return;
    }
    const int c_symbol = DownloadBase::ColIndex(cols, "symbol");
    const int c_name = DownloadBase::ColIndex(cols, "name");
    const int c_code = DownloadBase::ColIndex(cols, "code");
    const int c_board = DownloadBase::ColIndex(cols, "board");

    nlohmann::json result = nlohmann::json::array();
    std::ifstream ifs(csv_path);
    if (!ifs.is_open()) {
        SendIndexError(res, 502, "failed to open constituents csv: " + csv_path);
        return;
    }
    std::string line;
    std::getline(ifs, line);  // 跳过表头
    while (std::getline(ifs, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        auto fields = DownloadBase::SplitCsvLine(line);
        if ((int)fields.size() <= c_symbol || (int)fields.size() <= c_name) continue;
        const std::string& symbol = fields[c_symbol];
        if (symbol.empty()) continue;
        const std::string code =
            (c_code >= 0 && (int)fields.size() > c_code) ? fields[c_code] : std::string();
        const std::string board =
            (c_board >= 0 && (int)fields.size() > c_board) ? fields[c_board] : std::string();
        if (IsBShareConstituent(code, board)) continue;
        nlohmann::json item = nlohmann::json::array();
        item.push_back(toInternalSymbol(symbol));
        item.push_back(fields[c_name]);
        result.push_back(std::move(item));
    }

    INFO("[IndexHandler] 指数 {} 成份股 {} 只", index, result.size());
    res.set_header("X-Constituent-Count", std::to_string(result.size()));
    res.status = 200;
    res.set_content(result.dump(), "application/json");
}
