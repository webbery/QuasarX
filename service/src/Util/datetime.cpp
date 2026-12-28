#include <chrono>
#include "Util/datetime.h"
// BarFreqToSeconds 需要 BarFreq 的枚举成员；datetime.h 中仅前置声明以避免循环包含
#include "KBarBuilder.h"
#include "Util/HolidayCalendar.h"
#include "Util/string_algorithm.h"
#include <cstdio>
#include <sstream>
#include <ctime>
#include <iomanip>
#include <string.h>
#include <string>
#include <regex>
#include "Util/system.h"

time_t FromStr(const std::string& dateString, const char* fmt) {
    // 初始化一个 tm 结构体来存储解析后的日期
    std::tm tm = {};
    // 创建一个字符串流来解析日期字符串
    std::istringstream ss(dateString);
    // 使用 std::get_time 解析日期字符串
    ss >> std::get_time(&tm, fmt);
    // 检查解析是否成功
    if (ss.fail()) {
        printf("Date parsing failed!\n");
        return -1;
    }
    // tm.tm_isdst = -1;
    // 将解析后的日期转换为 time_t 值
    std::time_t date = std::mktime(&tm);
    return date;
}

time_t FromTick(const std::string& str) {
    return atoll(str.c_str());
}

bool IsYmdDate(const String& str) {
    if (str.size() != 10) return false;
    for (size_t i = 0; i < str.size(); ++i) {
        if (i == 4 || i == 7) {
            if (str[i] != '-') return false;
        } else if (str[i] < '0' || str[i] > '9') {
            return false;
        }
    }
    return true;
}

String CompactToIso(const String& str) {
    if (str.size() != 8) return str;
    for (char c : str) {
        if (c < '0' || c > '9') return str;
    }
    return str.substr(0, 4) + "-" + str.substr(4, 2) + "-" + str.substr(6, 2);
}

int64_t FromNaiveTimestamp(const std::string& str) {
    int y = 0, mo = 1, d = 1, hh = 0, mi = 0, ss = 0;
    if (str.size() >= 10) {
        y = std::stoi(str.substr(0, 4));
        mo = std::stoi(str.substr(5, 2));
        d = std::stoi(str.substr(8, 2));
    }
    if (str.size() >= 19) {
        hh = std::stoi(str.substr(11, 2));
        mi = std::stoi(str.substr(14, 2));
        ss = std::stoi(str.substr(17, 2));
    }
    // days-from-civil (Howard Hinnant)
    int64_t yy = y - (mo <= 2);
    int64_t era = (yy >= 0 ? yy : yy - 399) / 400;
    int64_t yoe = yy - era * 400;
    int64_t mp = mo + (mo > 2 ? -3 : 9);
    int64_t doy = (153 * mp + 2) / 5 + d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t days = era * 146097 + doe - 719468;
    return (days * 86400 + (int64_t)hh * 3600 + (int64_t)mi * 60 + ss) * 1000000;
}

std::string ToString(time_t t, const char* fmt) {
    // 将 time_t 转换为 tm 结构
        std::tm ltm = {};
#if defined(__linux__) || defined(__APPLE__)
    localtime_r(&t, &ltm); // Linux/macOS
#elif defined(_WIN32)
    localtime_s(&ltm, &t); // Windows
#endif
    
    // 创建一个字符数组来存储格式化后的日期字符串
    char buffer[80] = {0};
    
    // 使用 strftime 格式化日期
    strftime(buffer, sizeof(buffer), fmt, &ltm);
    return std::string(buffer, strlen(buffer));
}

time_t Now()
{
  auto now = std::chrono::system_clock::now();
  auto utc_time = std::chrono::system_clock::to_time_t(now);

  std::tm local_tm = *std::localtime(&utc_time);
  return std::mktime(&local_tm);
}

time_t DateOnly(time_t ts) {
    struct tm tm_val;
#ifdef _WIN32
    localtime_s(&tm_val, &ts);
#else
    localtime_r(&ts, &tm_val);
#endif
    tm_val.tm_hour = 0;
    tm_val.tm_min = 0;
    tm_val.tm_sec = 0;
    return mktime(&tm_val);
}

time_t ShiftDay(time_t day, int n) {
    struct tm tm_val;
#ifdef _WIN32
    localtime_s(&tm_val, &day);
#else
    localtime_r(&day, &tm_val);
#endif
    tm_val.tm_hour = 0;
    tm_val.tm_min = 0;
    tm_val.tm_sec = 0;
    tm_val.tm_isdst = -1;
    tm_val.tm_mday += n;
    return mktime(&tm_val);
}

bool IsTradingDay(time_t day) {
    struct tm tm_val;
#ifdef _WIN32
    localtime_s(&tm_val, &day);
#else
    localtime_r(&day, &tm_val);
#endif
    if (tm_val.tm_wday == 0 || tm_val.tm_wday == 6) return false;
    return !HolidayCalendar::instance().isHoliday(1900 + tm_val.tm_year,
                                                 1 + tm_val.tm_mon, tm_val.tm_mday);
}

int DaysBetween(const String& from, const String& to) {
    time_t a = FromStr(from, "%Y-%m-%d");
    time_t b = FromStr(to, "%Y-%m-%d");
    if (a == -1 || b == -1) return 0;
    return static_cast<int>((b - a) / 86400);
}

Vector<String> TradingDaysBetween(const String& from, const String& to, int max_count) {
    Vector<String> result;
    time_t day = FromStr(from, "%Y-%m-%d");
    time_t end = FromStr(to, "%Y-%m-%d");
    if (day == -1 || end == -1) return result;
    for (int i = 0; i < max_count; i++) {
        day = ShiftDay(day, 1);
        if (day > end) break;
        if (IsTradingDay(day)) result.push_back(ToString(day, "%Y-%m-%d"));
    }
    return result;
}

String LastSettledTradingDay(time_t t) {
    if (t == 0) t = Now();
    struct tm tm_val;
#ifdef _WIN32
    localtime_s(&tm_val, &t);
#else
    localtime_r(&t, &tm_val);
#endif
    // 收盘前（15:05 之前）当天还没有完整日线，从前一天开始找
    bool settled = tm_val.tm_hour > 15 || (tm_val.tm_hour == 15 && tm_val.tm_min >= 5);
    time_t day = DateOnly(t);
    if (!settled) day = ShiftDay(day, -1);
    for (int i = 0; i < 40; i++) {
        if (IsTradingDay(day)) return ToString(day, "%Y-%m-%d");
        day = ShiftDay(day, -1);
    }
    return ToString(day, "%Y-%m-%d");
}

int IsoWeekId(time_t ts) {
    struct tm tm_val;
#ifdef _WIN32
    localtime_s(&tm_val, &ts);
#else
    localtime_r(&ts, &tm_val);
#endif
    // ISO 8601: %G = 周年ISO年, %V = 周年ISO周号（周一为首日）
    char buf[16] = {0};
    if (strftime(buf, sizeof(buf), "%G", &tm_val) == 0) return -1;
    int iso_year = atoi(buf);
    if (strftime(buf, sizeof(buf), "%V", &tm_val) == 0) return -1;
    int iso_week = atoi(buf);
    return iso_year * 100 + iso_week;
}

time_t IsoWeekMonday(time_t ts) {
    time_t day = DateOnly(ts);
    struct tm tm_val;
#ifdef _WIN32
    localtime_s(&tm_val, &day);
#else
    localtime_r(&day, &tm_val);
#endif
    // tm_wday: 0=周日 ... 6=周六；转成「距周一的天数」
    int daysSinceMonday = (tm_val.tm_wday + 6) % 7;
    return day - static_cast<time_t>(daysSinceMonday) * 86400;
}

int64_t BarFreqToSeconds(BarFreq freq) {
    switch (freq) {
        case BarFreq::Min1:  return 60;
        case BarFreq::Min5:  return 300;
        case BarFreq::Min15: return 900;
        case BarFreq::Min30: return 1800;
        case BarFreq::Hour1: return 3600;
        case BarFreq::Hour2: return 7200;
        case BarFreq::Hour4: return 14400;
        case BarFreq::Day:   return 86400;
        case BarFreq::Week:  return 604800;  // ISO 周恒为 7 天
        case BarFreq::Month: return 0;        // 月长不固定，无固定秒数
    }
    return 60;
}

TimeValue ParseTimeValue(const std::string& str) {
    std::regex re(R"(^(\d+)([smhdSMHD])?$)");
    std::smatch match;
    if (!std::regex_match(str, match, re)) {
        throw std::invalid_argument("Invalid time value format: " + str);
    }
    int val = std::stoi(match[1].str());
    if (val <= 0) {
        throw std::invalid_argument("Time value must be positive: " + str);
    }
    char unit = match[2].matched ? static_cast<char>(std::tolower(match[2].str()[0])) : '\0';
    return {val, unit};
}

int TimeStringToSeconds(const std::string& str) {
    try {
        TimeValue tv = ParseTimeValue(str);
        switch (tv.unit) {
            case 's': return std::max(1, tv.value);
            case 'm': return tv.value * 60;
            case 'h': return tv.value * 3600;
            case 'd': return tv.value * 86400;  // 壁钟日历 1 天
            default:  return tv.value;            // 无单位即秒
        }
    } catch (const std::exception&) {
        return -1;  // 解析失败（格式异常/非正数）→ 跳过
    }
}

int TimeStringToMinutes(const std::string& str) {
    try {
        TimeValue tv = ParseTimeValue(str);
        switch (tv.unit) {
            case 's': return 1;                    // 不足 1 分钟按 1 分钟
            case 'm': return tv.value;
            case 'h': return tv.value * 60;
            case 'd': return tv.value * 240;       // 1 交易日 = 240 分钟
            default:  return tv.value;              // 无单位即分钟数
        }
    } catch (const std::exception&) {
        return -1;
    }
}

// std::chrono::time_point<std::chrono::system_clock> FromLocalTime(time_t t) {
//     std::tm local_tm = *std::localtime(&t);
//     return std::chrono::system_clock::from_time_t(std::mktime(&local_tm));
// }

float Hour(const std::string& time) {
    float value = -1;
    Vector<String> nums;
    split(time, nums, ":");
    if (nums.size() == 2) {
        value = atoi(nums[0].c_str());
        value += atoi(nums[1].c_str())/60.0;
    }
    return value;
}

/**
 * @brief 检查给定时间戳是否处于指定的每日时间范围内
 * 
 * 该函数将输入的 tick 时间戳转换为本地时间，然后判断其是否落在
 * 由 start_hour:end_hour 和 start_min:end_min 定义的时间区间内。
 * 
 * 典型应用场景：
 *   - 判断当前是否处于 A 股交易时段（9:30-11:30, 13:00-15:00）
 *   - 控制行情查询线程仅在工作时段内运行
 *   - 定时任务的时段过滤
 * 
 * @param tick          Unix 时间戳（将转换为本地时间进行判断）
 * @param start_hour    起始小时（24 小时制，例如 9 表示上午 9 点）
 * @param end_hour      结束小时（24 小时制，例如 11 表示上午 11 点）
 * @param start_min     起始分钟（0-59）
 * @param end_min       结束分钟（0-59）
 * @return true         tick 的本地时间处于 [start_hour:start_min, end_hour:end_min] 范围内
 * @return false        tick 的本地时间超出该范围
 * 
 * @note 该函数使用 std::chrono::zoned_time 进行时区转换，自动处理夏令时
 * @note 时间范围比较采用闭区间 [start, end]，边界值被视为在范围内
 * @note 该函数不支持跨午夜时段（如 23:00-06:00），如需跨午夜请使用 time_range::equal
 */
bool IsInTimeRange(time_t tick, char start_hour, char end_hour, char start_min, char end_min) {
    using namespace std::chrono;
    // 获取当前本地时间
    auto now = zoned_time{current_zone(), system_clock::from_time_t(tick)}.get_local_time();

    // 计算自当日午夜的持续时间
    auto midnight = floor<days>(now);
    auto since_midnight = now - midnight;

    // 定义时间范围
    auto start = hours{start_hour} + minutes{start_min};
    auto end = hours{end_hour} + minutes{end_min};

    return since_midnight >= start && since_midnight <= end;
}

time_range::time_range(int start_hour, int start_min, int start_sec, int end_hour, int end_min, int end_sec) {
    _start = ValidateAndConvert(start_hour, start_min, start_sec);
    _end = ValidateAndConvert(end_hour, end_min, end_sec);
}

time_range::time_range(int start_hour, int start_min, int end_hour, int end_min)
:time_range(start_hour, start_min, 0, end_hour, end_min, 0) {

}

fixed_time_range::fixed_time_range(const String& start, const String& end) {
    std::tm tm = {};
    std::istringstream ssStart(start);
    ssStart >> std::get_time(&tm, "%Y-%m-%d %H:%M:%S");
    if (ssStart.fail()) {
        perror("Date parsing failed!\n");
        return ;
    }
    _start = std::mktime(&tm);
    std::istringstream ssEnd(end);
    ssEnd >> std::get_time(&tm, "%Y-%m-%d %H:%M:%S");
    if (ssEnd.fail()) {
        perror("Date parsing failed!\n");
        return ;
    }
    _end = std::mktime(&tm);
}

fixed_time_range::fixed_time_range(const String& date) {
    std::tm tm = {};
    std::istringstream ss(date);
    ss >> std::get_time(&tm, "%Y-%m-%d");
    if (ss.fail()) {
        perror("Date parsing failed!\n");
        return ;
    }
    _start = std::mktime(&tm);
    
    tm.tm_hour +=23;
    tm.tm_min += 59;
    tm.tm_sec += 59;
    _end = std::mktime(&tm);
}


time_range::time_range():_start(-1), _end(-1) {}

int time_range::ValidateAndConvert(int hour, int min, int sec) {
    if (hour < 0 || hour > 23) throw std::invalid_argument("小时必须在0-23之间");
    if (min < 0 || min > 59) throw std::invalid_argument("分钟必须在0-59之间");
    if (sec < 0 || sec > 59) throw std::invalid_argument("秒必须在0-59之间");
    return hour * 3600 + min * 60 + sec;
}

bool operator == (const time_range& o1, const time_range& o2) {
    return o1.Start() == o2.Start() && o1.End() == o2.End();
}

bool operator == (const fixed_time_range& o1, const fixed_time_range& o2) {
    return o1.Start() == o2.Start() && o1.End() == o2.End();
}

bool time_range::operator == (time_t other) {
    return equal(other);
}

bool time_range::operator == (time_t other) const {
    return equal(other);
}

bool time_range::operator < (const time_range& other) const {
    return _end < other._start;
}

bool time_range::near_end(time_t t, int thresold) {
    struct tm *timeinfo = localtime(&t);
    if (!timeinfo) return false; // 时间转换失败

    int end_time = _end - 60 * thresold;
    int current_sec = timeinfo->tm_hour * 3600 + 
                        timeinfo->tm_min * 60 + 
                        timeinfo->tm_sec;
    if (_start > _end) { // TODO:
        return current_sec > end_time;
    } else { [[likely]]
        return current_sec > end_time;
    }
}

bool time_range::equal(time_t t) const {
    struct tm *timeinfo = localtime(&t);
    if (!timeinfo) return false; // 时间转换失败

    int current_sec = timeinfo->tm_hour * 3600 + 
                        timeinfo->tm_min * 60 + 
                        timeinfo->tm_sec;

    // 处理跨午夜时间段（如23:00-06:00）
    if (_start > _end) {
        return current_sec >= _start || current_sec <= _end;
    } 
    // 常规时间段
    else { [[likely]]
        return current_sec >= _start && current_sec <= _end;
    }
}

bool fixed_time_range::equal(time_t t) const {
    return t > _start && t < _end;
}

bool fixed_time_range::operator > (time_t other) const {
    return _start > other;
}

bool fixed_time_range::operator == (time_t other) const {
    return equal(other);
}

bool fixed_time_range::operator < (time_t other) const {
    return _end < other;
}

String fixed_time_range::DateTime() const {
    auto start = localtime(&_start);
    auto end = localtime(&_end);
    String ret;
    if (start->tm_year == end->tm_year) {
        ret += std::to_string(start->tm_year);
    }
    if (start->tm_mon == end->tm_mon) {
        ret += "-" + std::to_string(start->tm_mon);
    }
    if (start->tm_mday == end->tm_mday) {
        ret += "-" + std::to_string(start->tm_mday);
    }
    if (start->tm_hour == end->tm_hour) {
        ret += " " + std::to_string(start->tm_mday);
    }
    if (start->tm_min == end->tm_min) {
        ret += ":" + std::to_string(start->tm_min);
    }
    if (start->tm_sec == end->tm_sec) {
        ret += ":" + std::to_string(start->tm_sec);
    }
    return ret;
}

bool fixed_time_range::IsDaily() const {
    return true;
}

String to_string(const fixed_time_range& tr) {
    auto start = tr.Start();
    auto end = tr.End();
    std::tm *ltm = localtime(&start);
    return std::to_string(ltm->tm_year + 1900) + "-" + std::to_string(ltm->tm_mon + 1) + "-" + std::to_string(ltm->tm_mday);
}

Set<time_range> GetWorkingRange(ExchangeName name) {
    Set<time_range> result;
    switch (name) {
    case MT_Shenzhen: case MT_Shanghai: case MT_Beijing:
        result.emplace(time_range{9, 30, 11, 30});
        result.emplace(time_range{13, 00, 15, 00});
    break;
    default:
        WARN("not support time range for {}", (int)name);
    break;
    }
    return result;
}
