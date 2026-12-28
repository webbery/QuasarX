#pragma once
#include "std_header.h"
#ifdef _USE_BOOST_
#include <boost/filesystem.hpp>
#include <boost/variant.hpp>
#include <boost/function_types/function_type.hpp>
#include <boost/function_types/parameter_types.hpp>
using namespace boost;
#else
#include <type_traits>
#include <utility>
#if __has_include(<filesystem>)
#include <variant>
#include <filesystem>
#elif __has_include(<experimental/filesystem>)
#include <variant>
#include <experimental/filesystem>
using namespace std::experimental;
#else
#error("compiler is not support C++17, please use boost.")
#endif
#endif // _USE_BOOST_
#include "system.h"

template<size_t N>
struct FixedString {
    constexpr FixedString(const char(&str)[N]) {
        std::ranges::copy_n(str, N, value);
    }
    char value[N] = {0};
    constexpr const char* data() const { return value; }
};

template<typename Container>
void split(const String& str, Container& ret_, const char* sep) {
  using value_type = typename Container::value_type;
  size_t pre = 0, cur = 0;
  String token;
  while ((cur = str.find(String(sep), pre)) != String::npos) {
    token = str.substr(pre, cur - pre);
    cur += 1;
    pre = cur;
    if (token.empty())
      continue;
    if constexpr (std::is_same<int64_t, value_type>::value) {
      ret_.push_back(atol(token.c_str()));
    }
    else if constexpr(std::is_same<char, value_type>::value) {
      ret_.push_back(atoi(token.c_str()));
    } else {
      ret_.push_back(token.c_str());
    }
  }
  if constexpr (std::is_same<int64_t, value_type>::value) {
    ret_.push_back(atol((str.substr(pre, str.size() - pre).c_str())));
  }
  else if constexpr(std::is_same<char, value_type>::value) {
      ret_.push_back(atoi((str.substr(pre, str.size() - pre).c_str())));
  } else {
    ret_.push_back(str.substr(pre, str.size() - pre));
  }
}

template<typename Container>
String concat(const Container& data, const char* sep) {
  String ret;
  for (auto& item: data) {
    if constexpr (std::is_same_v<typename Container::value_type, symbol_t>) {
      ret += get_symbol(item) + sep;
    } else {
      ret += item + sep;
    }
  }
  if (!ret.empty()) ret.pop_back();
  return ret;
}
// template<typename Container>
// void split(const std::pmr::string& str, Container& ret_, const std::pmr::string& sep) {
//   using value_type = typename Container::value_type;
//   size_t pre = 0, cur = 0;
//   std::pmr::string token;
//   while ((cur = str.find(sep, pre)) != String::npos) {
//     token = str.substr(pre, cur - pre);
//     cur += 1;
//     pre = cur;
//     if constexpr (std::is_same<int64_t, value_type>::value) {
//       ret_.push_back(atol(token.c_str()));
//     } else {
//       ret_.push_back(token.c_str());
//     }
//   }
//   if constexpr (std::is_same<int64_t, value_type>::value) {
//     ret_.push_back(atol((str.substr(pre, str.size() - pre).c_str())));
//   } else {
//     ret_.push_back(str.substr(pre, str.size() - pre));
//   }
// }

String to_lower(const String& str);
String to_upper(const String& str);

List<String> get_similar_words(const String& input, const List<String>& candidates);

String trim(const String& str);

/**
 * @brief 按分隔符拆分字符串列表：去首尾空白、丢弃空项、保持原序
 * @param str 原始字符串
 * @param delim 分隔符（默认逗号）
 */
Vector<String> split_list(const String& str, char delim = ',');

/**
 * @brief 转义 SQL 字符串字面量：单引号翻倍（' → ''）
 */
String escapeSqlLiteral(const String& str);

String to_dot_string(double v, char dot = ',');

String format_symbol(const String& symbol);

String to_gbk(const String& str);

String to_utf8(const String& str);

String to_base64(const String& bin);

std::wstring to_wstring(const char* c);

/**
 * @brief 将 UTF-8 字符串转换为 UTF-16 (wchar_t)
 *        仅在 Windows 下有效，用于处理中文路径等场景
 * @param utf8_str UTF-8 编码的字符串
 * @return UTF-16 编码的 wstring，转换失败返回空 wstring
 */
std::wstring utf8_to_utf16(const String& utf8_str);

/**
 * @brief 将 UTF-16 字符串转换为 UTF-8
 *        仅在 Windows 下有效
 * @param utf16_str UTF-16 编码的 wstring
 * @return UTF-8 编码的 string，转换失败返回空 string
 */
String utf16_to_utf8(const std::wstring& utf16_str);

// 
String format_sse(const String& event, const Map<String, String>& data);

/// 解析浮点数；空串或解析失败返回 NaN
double parse_double(const String& s);