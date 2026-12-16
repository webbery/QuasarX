#pragma once

#include "HttpHandler.h"
#include "nng/nng.h"
class IndexHandler: public HttpHandler {
public:
    IndexHandler(Server* server);
    ~IndexHandler();

    virtual void get(const httplib::Request& req, httplib::Response& res);
private:
    int _times;

    /// GET /v0/index?action=constituents —— 指数成份股名单
    void getConstituents(const httplib::Request& req, httplib::Response& res);
};
