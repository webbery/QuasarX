#pragma once
#include "HttpHandler.h"

/// GET /v0/risk/factor?action=all|systemic|liquidity&symbol=..&start=..&end=..&interval=1d|1w|1m
/// systemic: 系统性相关状态量 ρ(τ•); liquidity: 流动性因子(占位)
class RiskFactorHandler : public HttpHandler {
public:
    RiskFactorHandler(Server* server) : HttpHandler(server) {}
    virtual void get(const httplib::Request& req, httplib::Response& res);
};
