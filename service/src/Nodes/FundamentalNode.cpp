#include "Nodes/FundamentalNode.h"
#include "Util/FinanceDB.h"
#include "Util/log.h"
#include "Util/datetime.h"
#include "Util/system.h"
#include "Util/string_algorithm.h"
#include "server.h"
#include <cmath>
#include <algorithm>
#include <limits>

namespace {

// ── 派生字段 ───────────────────────────────────────────────────────────────
// 派生字段不是 FinanceDB 里的列，由节点按报告期算出来：
//   profit.revenue_ttm —— 营收 TTM
//     年报（12-31）：全年营收；半年报（06-30）：今年 H1 + 去年全年 − 去年 H1；
//     其它报告期：沿用上一期有效值
//   profit.total_share_adj —— 除权日口径的总股本
//     股本的生效时点定到除权日，不等报告公告日；用独立的对齐索引查找

bool isDerivedFieldOf(const String& category, const String& field) {
    if (category != "profit") return false;
    return field == "revenue_ttm" || field == "total_share_adj";
}

// total_share_adj 用对齐索引查找，其它字段用公告日索引
bool isAdjShareFieldOf(const String& category, const String& field) {
    return category == "profit" && field == "total_share_adj";
}

// "2025-06-30" → (2025, 6, 30)
bool parseYmd(const String& s, int& year, int& month, int& day) {
    if (s.size() < 10) return false;
    try {
        year = std::stoi(s.substr(0, 4));
        month = std::stoi(s.substr(5, 2));
        day = std::stoi(s.substr(8, 2));
    } catch (...) {
        return false;
    }
    return true;
}

double rowNumber(const nlohmann::json& row, const String& key) {
    if (!row.contains(key) || row[key].is_null()) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    try {
        return row[key].get<double>();
    } catch (...) {
        return std::numeric_limits<double>::quiet_NaN();
    }
}

// 报告期 -> 营收（MBRevenue）的查找表。
// 同一报告期有多条记录（更正/重发）时，取公告日最新的那条。
Map<String, double> buildRevenueMap(const nlohmann::json& rows) {
    Map<String, double> revByStatDate;
    Map<String, time_t> pubByStatDate;
    for (const auto& row : rows) {
        String statDateStr = row.value("stat_date", "");
        if (statDateStr.empty()) continue;
        double rev = rowNumber(row, "mb_revenue");
        if (std::isnan(rev)) continue;
        time_t pubDate = FromStr(row.value("pub_date", ""));
        auto it = pubByStatDate.find(statDateStr);
        if (it == pubByStatDate.end() || pubDate >= it->second) {
            revByStatDate[statDateStr] = rev;
            pubByStatDate[statDateStr] = pubDate;
        }
    }
    return revByStatDate;
}

// 某一报告期的营收 TTM；拼不出来（Q1/Q3、缺去年同期）返回 NaN
double revenueTtmOf(const String& statDateStr, double rev,
                    const Map<String, double>& revByStatDate) {
    const double nan = std::numeric_limits<double>::quiet_NaN();
    int year = 0, month = 0, day = 0;
    if (!parseYmd(statDateStr, year, month, day)) return nan;

    if (month == 12 && day == 31) {
        return rev;                       // 年报：本身就是全年
    }
    if (month == 6 && day == 30) {
        // 半年报：今年 H1 + 去年全年 − 去年 H1
        auto fy = revByStatDate.find(fmt::format("{}-12-31", year - 1));
        auto same = revByStatDate.find(fmt::format("{}-06-30", year - 1));
        if (fy != revByStatDate.end() && same != revByStatDate.end() && !std::isnan(rev)) {
            return rev + fy->second - same->second;
        }
    }
    return nan;
}

// 取 JSON 行里的字符串字段（null / 非字符串一律当空）
String rowString(const nlohmann::json& row, const String& key) {
    if (!row.contains(key) || !row[key].is_string()) return String();
    return row[key].get<String>();
}

// 解析 dividend 表里的股本变动事件
// 纯现金分红不改变股本，标记 shareAffecting=false
Vector<FundamentalShareEvent> parseShareEvents(const nlohmann::json& result) {
    Vector<FundamentalShareEvent> events;
    if (!result.contains("data") || !result["data"].is_array()) return events;

    for (const auto& row : result["data"]) {
        FundamentalShareEvent ev;
        ev.exDate = FromStr(rowString(row, "ex_dividend_date"));
        if (ev.exDate <= 0) continue;

        double bonus = rowNumber(row, "bonus_per_10");
        double transfer = rowNumber(row, "transfer_per_10");
        double allot = rowNumber(row, "allot_per_10");
        if (std::isnan(bonus)) bonus = 0.0;
        if (std::isnan(transfer)) transfer = 0.0;
        if (std::isnan(allot)) allot = 0.0;

        double aff = bonus + transfer + allot;
        ev.mult = 1.0 + aff / 10.0;
        ev.shareAffecting = aff > 0;
        events.push_back(ev);
    }
    return events;
}

}  // namespace

FundamentalNode::FundamentalNode(Server* server) : _server(server) {}

bool FundamentalNode::isDerivedField(const String& category, const String& field) {
    return isDerivedFieldOf(category, field);
}

const nlohmann::json FundamentalNode::getParams() {
    return nlohmann::json::parse(R"({
        "categories": {"type": "text", "label": "数据类别", "default": "", "description": "逗号分隔的类别列表（profit/growth/balance/operation/cashflow/dupont），空=自动推断"},
        "fields": {"type": "text", "label": "字段", "default": "", "description": "逗号分隔的字段名，空=该类别全部字段"},
        "lookback": {"type": "number", "label": "历史期数", "default": 8, "description": "读取历史财报期数（默认 8 = 2 年季报）"},
        "alignMode": {"type": "select", "label": "时间对齐", "default": "latest", "options": ["latest", "interpolate"], "description": "latest=前向填充，interpolate=线性插值"}
    })");
}

bool FundamentalNode::Init(const nlohmann::json& config) {
    auto params = config.value("params", nlohmann::json::object());

    // 解析参数：readString/readInt 同时兼容画布格式 {"key": {"value": ...}}
    // 与脚本格式 {"key": 扁平值}；参数一律使用英文 key
    String categoriesStr = readString(params, "categories");
    String fieldsStr = readString(params, "fields");
    _lookback = readInt(params, "lookback", 8);
    String mode = readString(params, "alignMode", "latest");
    _alignMode = AlignMode::Latest;

    // 解析类别列表
    if (!categoriesStr.empty()) {
        Vector<String> cats;
        split(categoriesStr, cats, ",");
        for (auto& cat : cats) {
            if (!cat.empty()) {
                _categories.insert(cat);
            }
        }
    }

    // 解析字段列表
    if (!fieldsStr.empty()) {
        split(fieldsStr, _fields, ",");
        // 移除空字符串
        _fields.erase(std::remove_if(_fields.begin(), _fields.end(),
                     [](const String& s) { return s.empty(); }), _fields.end());
    }

    // 从上游连接发现 symbols
    _symbols = discoverUpstreamSymbols();
    if (_symbols.empty()) {
        WARN("[FundamentalNode:{}] 未发现上游 symbol", _id);
        return false;
    }

    DEBUG_INFO("[FundamentalNode:{}] Init: symbols={}, categories={}, fields={}, lookback={}, alignMode={}",
         _id, _symbols.size(), categoriesStr.empty() ? "(auto)" : categoriesStr,
         fieldsStr.empty() ? "(all)" : fieldsStr, _lookback, (int)_alignMode);

    // 解析输出字段
    resolveOutputFields();

    // 加载基本面数据
    loadFinanceData();

    return true;
}

void FundamentalNode::resolveOutputFields() {
    auto& financeDB = FinanceDB::instance();
    _resolvedOutputs.clear();

    // 1. 发现所有后继节点
    auto downstreamNodes = discoverDownstreamNodes();
    INFO("[FundamentalNode:{}] 发现 {} 个后继节点", _id, downstreamNodes.size());

    // 2. 收集所有后继节点需要的特征
    Set<String> requiredFeatures;
    for (auto* node : downstreamNodes) {
        auto features = node->getRequiredFeatures();
        requiredFeatures.insert(features.begin(), features.end());
    }
    INFO("[FundamentalNode:{}] 后继节点需要 {} 个特征", _id, requiredFeatures.size());

    // 3. 从特征名中提取基本面相关的 category.field
    //    基本面特征格式: "category.field" (如 "profit.roe_avg")
    //    如果用户显式指定了 categories/fields，则使用用户指定；否则从下游推断
    if (_categories.empty() && _fields.empty() && !requiredFeatures.empty()) {
        // 动态推断模式：从下游节点需要的特征中提取
        for (const auto& feature : requiredFeatures) {
            auto dotPos = feature.find('.');
            if (dotPos != String::npos) {
                String category = feature.substr(0, dotPos);
                String field = feature.substr(dotPos + 1);

                // 检查是否是有效的基本面类别
                if (financeDB.isValidCategory(category)) {
                    const auto& fieldDefs = financeDB.categoryFields(category);
                    // 验证字段是否存在（DB 列，或节点自己算的派生字段）
                    bool fieldExists = isDerivedFieldOf(category, field);
                    for (const auto& [csvCol, dbCol] : fieldDefs) {
                        if (dbCol == field) {
                            fieldExists = true;
                            break;
                        }
                    }
                    if (fieldExists) {
                        _resolvedOutputs[category].push_back(field);
                        INFO("[FundamentalNode:{}] 动态推断需要: {}.{}", _id, category, field);
                    } else {
                        WARN("[FundamentalNode:{}] 字段 {}.{} 不存在", _id, category, field);
                    }
                }
            }
        }
    } else {
        // 用户显式指定模式：使用配置的 categories 和 fields
        if (_categories.empty()) {
            _categories = {"profit", "growth", "balance", "operation", "cashflow", "dupont"};
        }

        for (const auto& category : _categories) {
            if (!financeDB.isValidCategory(category)) {
                WARN("[FundamentalNode:{}] 未知类别: {}", _id, category);
                continue;
            }

            const auto& fieldDefs = financeDB.categoryFields(category);
            Vector<String> fields;

            if (_fields.empty()) {
                // 使用该类别全部字段
                for (const auto& [csvCol, dbCol] : fieldDefs) {
                    fields.push_back(dbCol);
                }
            } else {
                // 只使用指定的字段（DB 列或派生字段）
                Set<String> validFields;
                for (const auto& [csvCol, dbCol] : fieldDefs) {
                    validFields.insert(dbCol);
                }
                for (const auto& f : _fields) {
                    if (validFields.count(f) > 0 || isDerivedFieldOf(category, f)) {
                        fields.push_back(f);
                    } else {
                        WARN("[FundamentalNode:{}] 字段 {} 在类别 {} 中不存在", _id, f, category);
                    }
                }
            }

            if (!fields.empty()) {
                _resolvedOutputs[category] = fields;
            }
        }
    }

    INFO("[FundamentalNode:{}] 解析输出: {} 个类别, {} 个字段",
         _id, _resolvedOutputs.size(),
         std::accumulate(_resolvedOutputs.begin(), _resolvedOutputs.end(), 0,
                         [](int acc, const auto& p) { return acc + p.second.size(); }));
}

void FundamentalNode::loadFinanceData() {
    auto& financeDB = FinanceDB::instance();
    if (!financeDB.isInitialized()) {
        String db_path = _server->GetConfig().GetDatabasePath();
        if (!financeDB.init(db_path + "/finance", "finance.db")) {
            WARN("[FundamentalNode:{}] 无法初始化 FinanceDB", _id);
            return;
        }
    }

    _cachedData.clear();
    _shareEvents.clear();

    // 是否需要除权日口径股本
    bool needAdjShare = false;
    for (const auto& [category, fields] : _resolvedOutputs) {
        for (const auto& field : fields) {
            if (isAdjShareFieldOf(category, field)) {
                needAdjShare = true;
                break;
            }
        }
    }

    for (const auto& symbol : _symbols) {
        String symbolStr = get_symbol(symbol);

        // dividend 表每个 symbol 只查一次，各 category 共用
        Vector<FundamentalShareEvent> events;
        if (needAdjShare) {
            auto divResult = financeDB.queryDividendBySymbol(symbolStr);
            if (divResult.contains("error")) {
                WARN("[FundamentalNode:{}] dividend 查询失败: {} - {}",
                     _id, symbolStr, divResult["error"].get<String>());
            } else {
                events = parseShareEvents(divResult);
            }
            _shareEvents[symbol] = events;
        }

        for (const auto& [category, fields] : _resolvedOutputs) {
            // 查询该 symbol 和 category 的数据
            auto result = financeDB.query(category, symbolStr, "", "", _lookback * 10);

            if (result.contains("error")) {
                WARN("[FundamentalNode:{}] 查询失败: {} {} - {}",
                     _id, symbolStr, category, result["error"].get<String>());
                continue;
            }

            if (!result.contains("data") || result["data"].empty()) {
                continue;
            }

            FinanceData data;
            const auto& dataArray = result["data"];

            // DB 列与派生字段分开处理：派生字段不在 query 的返回列里
            Vector<String> dbFields;
            bool needRevenueTtm = false;
            bool needAdjShareField = false;
            for (const auto& field : fields) {
                if (isDerivedFieldOf(category, field)) {
                    if (field == "revenue_ttm") {
                        needRevenueTtm = true;
                    } else if (isAdjShareFieldOf(category, field)) {
                        needAdjShareField = true;
                    }
                } else {
                    dbFields.push_back(field);
                }
            }

            // 营收 TTM 需要"报告期 -> 营收"的查找表（去年年报/半年报）
            Map<String, double> revByStatDate;
            if (needRevenueTtm) {
                revByStatDate = buildRevenueMap(dataArray);
            }

            // 总股本（total_share_adj 的原料），与 statDates 同序
            Vector<double> shares;

            for (const auto& row : dataArray) {
                // 解析日期
                String statDateStr = row.value("stat_date", "");
                String pubDateStr = row.value("pub_date", "");

                time_t statDate = FromStr(statDateStr);
                time_t pubDate = FromStr(pubDateStr);

                if (statDate == 0) continue;

                data.statDates.push_back(statDate);
                data.pubDates.push_back(pubDate);

                // 解析字段值
                for (const auto& field : dbFields) {
                    if (!data.values.count(field)) {
                        data.values[field] = Vector<double>();
                    }

                    if (row.contains(field) && !row[field].is_null()) {
                        data.values[field].push_back(row[field].get<double>());
                    } else {
                        data.values[field].push_back(std::numeric_limits<double>::quiet_NaN());
                    }
                }

                // 派生字段：营收 TTM（与上面的 values 同序）
                if (needRevenueTtm) {
                    double rev = rowNumber(row, "mb_revenue");
                    double ttm = revenueTtmOf(statDateStr, rev, revByStatDate);
                    if (!data.derivedValues.count("revenue_ttm")) {
                        data.derivedValues["revenue_ttm"] = Vector<double>();
                    }
                    data.derivedValues["revenue_ttm"].push_back(ttm);
                }

                if (needAdjShareField) {
                    shares.push_back(rowNumber(row, "total_share"));
                }
            }

            if (!data.statDates.empty()) {
                // 有效值前向填充：Q1/Q3 等拼不出 TTM 的报告期沿用上一期有效值，
                // 与 Python 侧 asof_vals 的 ffill 一致（否则整段 PS 变 NaN）
                auto ttmIt = data.derivedValues.find("revenue_ttm");
                if (ttmIt != data.derivedValues.end()) {
                    double last = std::numeric_limits<double>::quiet_NaN();
                    for (auto& v : ttmIt->second) {
                        if (std::isnan(v)) {
                            v = last;
                        } else {
                            last = v;
                        }
                    }
                }

                // 构建区间树索引：按 pub_date 排序，用于 O(log n) 查找
                for (int i = 0; i < static_cast<int>(data.pubDates.size()); ++i) {
                    data.pubDateIndex[data.pubDates[i]] = i;
                }

                // 派生字段：除权日口径的总股本（与 statDates 同序，另配对齐索引）
                if (needAdjShareField) {
                    data.derivedValues["total_share_adj"] = shares;
                    buildAdjShareIndex(symbolStr, data.statDates, data.pubDates,
                                       shares, events, data.adjShareIndex);
                }

                _cachedData[symbol][category] = std::move(data);
            }
        }
    }

    INFO("[FundamentalNode:{}] 加载缓存数据: {} 个标的", _id, _cachedData.size());
}

// 构建对齐股本索引（key = 对齐生效日，value = 报告行号）
//   台阶：相邻两期 total_share 有变化（|ratio - 1| > 1e-6）
//   窗口 W = (stat_date_{i-1}, stat_date_i]
//   候选事件：bonus+transfer+allot > 0，除权日在 W 内，且不晚于公告日
//   候选非空 → 生效日 e = 候选里最早的除权日
//   候选为空 → 生效日 e = stat_date_i（未标注事件：定增 / 可转债转股等）
//   effDate = min(pub_date, e)，再强制单调不减
//   诊断：|窗口内事件乘积 - ratio| >= 5% 时告警（窗口内混有未标注事件）
void FundamentalNode::buildAdjShareIndex(const String& symbolStr,
                                         const Vector<time_t>& statDates,
                                         const Vector<time_t>& pubDates,
                                         const Vector<double>& shares,
                                         const Vector<FundamentalShareEvent>& events,
                                         std::map<time_t, int>& outIndex) {
    const int n = static_cast<int>(statDates.size());
    time_t prevEff = 0;
    bool hasPrevEff = false;

    for (int i = 0; i < n; ++i) {
        time_t pubDate = pubDates[i];
        time_t effDate = pubDate;

        double ratio = 1.0;
        bool isStep = false;
        if (i > 0 && statDates[i] > statDates[i - 1] &&
            !std::isnan(shares[i]) && !std::isnan(shares[i - 1]) && shares[i - 1] != 0.0) {
            ratio = shares[i] / shares[i - 1];
            isStep = std::abs(ratio - 1.0) > 1e-6;
        }

        if (isStep) {
            time_t winBegin = statDates[i - 1];
            time_t winEnd = statDates[i];

            time_t firstEx = 0;        // 窗口内最早的股本变动事件
            double combinedMult = 1.0; // 窗口内事件的乘积（诊断用）
            int candCount = 0;
            for (const auto& ev : events) {
                if (!ev.shareAffecting) continue;
                if (ev.exDate <= winBegin || ev.exDate > winEnd) continue;
                if (ev.exDate > pubDate) continue;
                ++candCount;
                combinedMult *= ev.mult;
                if (firstEx == 0 || ev.exDate < firstEx) firstEx = ev.exDate;
            }

            time_t e;
            if (candCount > 0) {
                e = firstEx;
                if (std::abs(combinedMult - ratio) >= 0.05) {
                    // fmt 没有 % 展示类型（非法格式串会让 consteval 编译期校验直接失败），
                    // 百分比按乘 100 后用 {:.2f}% 输出
                    WARN("[FundamentalNode:{}] {} 报告期 {} 股本变动 {:+.2f}% 与已标注事件乘数 {:+.2f}% 不符，"
                         "窗口内混有未标注事件（定增/可转债转股），生效日 {} 的股本口径存在短暂误差",
                         _id, symbolStr, ToString(statDates[i], "%Y-%m-%d"),
                         (ratio - 1.0) * 100.0, (combinedMult - 1.0) * 100.0,
                         ToString(firstEx, "%Y-%m-%d"));
                }
            } else {
                e = statDates[i];
            }
            effDate = std::min(pubDate, e);
        }

        // 强制单调不减，避免点对点查找取到旧行
        if (hasPrevEff && effDate < prevEff) effDate = prevEff;
        prevEff = effDate;
        hasPrevEff = true;

        outIndex[effDate] = i;
    }
}

NodeProcessResult FundamentalNode::Process(const String& strategy, DataContext& context) {
    const auto& times = context.GetTime();
    if (times.empty()) {
        return NodeProcessResult::Skip;
    }

    time_t currentTime = times.back();

    for (const auto& symbol : _symbols) {
        String symbolStr = get_symbol(symbol);
        Map<String, double> currentValues;

        // 获取当前日期之前最新已发布的数据
        for (const auto& [category, data] : _cachedData[symbol]) {
            if (data.statDates.empty() || data.pubDateIndex.empty()) continue;

            // O(log n) 查找：找 pub_date <= currentTime 的最新记录
            // upper_bound 返回第一个 > currentTime 的迭代器，前一个就是 <= currentTime 的最大值
            auto it = data.pubDateIndex.upper_bound(currentTime);
            int latestIdx = -1;

            if (it != data.pubDateIndex.begin()) {
                --it;
                latestIdx = it->second;
            }

            if (latestIdx >= 0) {
                // 提取该期的字段值
                for (const auto& field : _resolvedOutputs[category]) {
                    String key = symbolStr + "." + category + "." + field;
                    double value = std::numeric_limits<double>::quiet_NaN();

                    // total_share_adj 用对齐索引（除权日口径），其它字段用公告日索引
                    int idx = latestIdx;
                    if (isAdjShareFieldOf(category, field)) {
                        idx = -1;
                        auto adjIt = data.adjShareIndex.upper_bound(currentTime);
                        if (adjIt != data.adjShareIndex.begin()) {
                            --adjIt;
                            idx = adjIt->second;
                        }
                    }

                    // 派生字段（revenue_ttm / total_share_adj）与 DB 列分开存
                    auto derivedIt = data.derivedValues.find(field);
                    if (derivedIt != data.derivedValues.end()) {
                        if (idx >= 0 && idx < static_cast<int>(derivedIt->second.size())) {
                            value = derivedIt->second[idx];
                        }
                    } else {
                        auto fieldIt = data.values.find(field);
                        if (fieldIt != data.values.end() &&
                            idx >= 0 && idx < static_cast<int>(fieldIt->second.size())) {
                            value = fieldIt->second[idx];
                        }
                    }

                    // 写入 context
                    if (context.exist(key)) {
                        context.add(key, value);
                    } else {
                        context.set(key, Vector<double>{value});
                    }

                    currentValues[key] = value;
                }
            } else {
                // 没有已发布的数据，写 NaN
                for (const auto& field : _resolvedOutputs[category]) {
                    String key = symbolStr + "." + category + "." + field;
                    double nanValue = std::numeric_limits<double>::quiet_NaN();

                    if (context.exist(key)) {
                        context.add(key, nanValue);
                    } else {
                        context.set(key, Vector<double>{nanValue});
                    }

                    currentValues[key] = nanValue;
                }
            }
        }

        // 更新最新值缓存（用于前向填充）
        _latestValues[symbol] = currentValues;
    }

    return NodeProcessResult::Success;
}

Map<String, ArgType> FundamentalNode::out_elements() {
    Map<String, ArgType> elements;

    for (const auto& symbol : _symbols) {
        String symbolStr = get_symbol(symbol);

        for (const auto& [category, fields] : _resolvedOutputs) {
            for (const auto& field : fields) {
                String key = symbolStr + "." + category + "." + field;
                elements[key] = ArgType::Double_TimeSeries;
            }
        }
    }

    return elements;
}
