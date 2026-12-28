#pragma once
#include "HttpHandler.h"

#include <limits>
#include <mutex>

/// 市场情绪指数 Handler
///
/// GET  /v0/market/sentiment?action=panel[&start=][&end=][&limit=]  日频面板（每行带情绪指数）
/// GET  /v0/market/sentiment?action=index[&start=][&end=][&limit=]  情绪指数序列
/// POST /v0/market/sentiment?action=build                          构建面板并计算指数
class SentimentHandler : public HttpHandler {
public:
    explicit SentimentHandler(Server* server);

    void get(const httplib::Request& req, httplib::Response& res) override;
    void post(const httplib::Request& req, httplib::Response& res) override;

    /// 情绪指数日频面板的一行
    struct PanelRow {
        String _date;
        double _nEffective = std::numeric_limits<double>::quiet_NaN();
        double _turnoverMedianPct = std::numeric_limits<double>::quiet_NaN();
        double _turnoverMeanPct = std::numeric_limits<double>::quiet_NaN();
        double _amountSumYi = std::numeric_limits<double>::quiet_NaN();
        double _amountMedianYi = std::numeric_limits<double>::quiet_NaN();
        double _amountAvgYi = std::numeric_limits<double>::quiet_NaN();
        double _marginTotalYi = std::numeric_limits<double>::quiet_NaN();
        double _marginRzYi = std::numeric_limits<double>::quiet_NaN();
        double _marginRqYi = std::numeric_limits<double>::quiet_NaN();
        double _marginRzBuyYi = std::numeric_limits<double>::quiet_NaN();
        double _marginNetBuyYi = std::numeric_limits<double>::quiet_NaN();
        double _indexClose = std::numeric_limits<double>::quiet_NaN();
        double _indexRet = std::numeric_limits<double>::quiet_NaN();
        double _indexVol20 = std::numeric_limits<double>::quiet_NaN();
        double _equalRet = std::numeric_limits<double>::quiet_NaN();
        double _dgs10 = std::numeric_limits<double>::quiet_NaN();
        double _t10y2y = std::numeric_limits<double>::quiet_NaN();
        double _usdcny = std::numeric_limits<double>::quiet_NaN();
        double _m2Yoy = std::numeric_limits<double>::quiet_NaN();
        /// PLS 第一成分分数的 5 日滚动均值
        double _score = std::numeric_limits<double>::quiet_NaN();
        /// 情绪指数 0-100（expanding 百分位）
        double _index = std::numeric_limits<double>::quiet_NaN();
    };

    /// 构建日频面板
    bool BuildPanel(Vector<PanelRow>& out, String* err = nullptr);

    /// 在面板上计算情绪指数：宏观回归剔除 → NIPALS PLS → expanding 百分位
    ///
    /// 指数字段回填到 rows；样本外行保持 NaN。
    bool BuildIndex(Vector<PanelRow>& rows, String* err = nullptr);

    /// 读数标签：极度恐惧 / 恐惧 / 中性 / 贪婪 / 极度贪婪
    static String IndexLabel(double index);

    /// 建模诊断
    struct IndexStats {
        int _nCandidate = 0;   ///< 候选样本行数（样本起点之后）
        int _nSample = 0;      ///< 共同建模样本行数
        double _explVarX = 0;  ///< PLS 累计解释 X 方差
        double _explVarY = 0;  ///< PLS 累计解释 Y 方差
        double _corrT1Y = 0;   ///< 第一成分与目标的相关系数
    };

    IndexStats _indexStats;

private:
    std::mutex _mtx;
    Vector<PanelRow> _panelCache;
    String _panelError;
    bool _hasPanel = false;
};
