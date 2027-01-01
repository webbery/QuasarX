#pragma once
#include "HttpHandler.h"

#include <string>
#include <vector>

/// GET  /v0/risk/factor?action=all|systemic|liquidity&symbol=..&start=..&end=..&interval=1d|1w|1m
/// POST /v0/risk/factor  body: {action, symbols[], interval, start, end}
/// systemic: 系统性相关状态量 ρ(τ•); liquidity: 流动性因子(占位)
/// symbols 为计算 universe，由调用方指定
class RiskFactorHandler : public HttpHandler {
public:
    RiskFactorHandler(Server* server) : HttpHandler(server) {}
    virtual void get(const httplib::Request& req, httplib::Response& res);
    virtual void post(const httplib::Request& req, httplib::Response& res);

    /// 预计算系统性相关 ρ 并更新缓存
    /// target_day 非空时校验序列末日期不早于该交易日, 落后则失败
    static bool PrecomputeSystemic(const std::string& data_root,
                                   const std::vector<std::string>& symbols,
                                   const std::string& start_date,
                                   const std::string& end_date,
                                   const std::string& target_day = "",
                                   std::string* err = nullptr);

private:
    struct FactorParams {
        std::string _action = "all";
        std::string _interval = "1d";
        std::string _startDate;
        std::string _endDate;
        std::vector<std::string> _symbols;
    };

    /// 解析查询串参数
    bool parseQuery(const httplib::Request& req, FactorParams& params,
                    httplib::Response& res) const;
    /// 解析 JSON body 参数
    bool parseBody(const httplib::Request& req, FactorParams& params,
                   httplib::Response& res) const;
    /// 校验并计算
    void compute(const FactorParams& params, httplib::Response& res) const;
};
