#pragma once

#include "Guard.h"
#include "BasicGuards.h"
#include "AdvancedGuards.h"
#include "Util/system.h"
#include "json.hpp"

/**
 * @brief Guard 工厂类
 * 
 * 根据配置动态创建 Guard 实例。
 * 支持两种配置格式：
 * 1. 扁平格式: "stop_loss_enabled": { "value": true }, "stop_loss_percent": { "value": 0.05 }
 * 2. 嵌套格式: "stop_loss": { "enabled": true, "percent": 0.05 }
 */
class GuardFactory {
public:
    /**
     * @brief 从配置创建 Guard 列表
     * @param params 配置参数（ProtectionNode::Init 的 params 对象）
     * @return 创建成功的 Guard 列表（unique_ptr 管理）
     */
    static Vector<std::unique_ptr<Guard>> createGuards(const nlohmann::json& params) {
        Vector<std::unique_ptr<Guard>> guards;

        // 两种配置格式
        if (params.contains("stop_loss_enabled")) {
            // 扁平格式
            createFromEnglishFormat(params, guards);
        } else if (params.contains("stop_loss")) {
            // 嵌套格式
            createFromNestedFormat(params, guards);
        }

        return guards;
    }

private:
    // 扁平格式
    static void createFromEnglishFormat(const nlohmann::json& params,
                                        Vector<std::unique_ptr<Guard>>& guards) {
        // 止损
        if (read<bool>(params, "stop_loss_enabled", false)) {
            auto guard = std::make_unique<StopLossGuard>();
            guard->setPercent(read<double>(params, "stop_loss_percent", 0.05));
            guards.push_back(std::move(guard));
        }

        // 止盈
        if (read<bool>(params, "take_profit_enabled", false)) {
            auto guard = std::make_unique<TakeProfitGuard>();
            guard->setPercent(read<double>(params, "take_profit_percent", 0.15));
            guards.push_back(std::move(guard));
        }

        // 追踪止损
        if (read<bool>(params, "trailing_stop_enabled", false)) {
            auto guard = std::make_unique<TrailingStopGuard>();
            guard->setPercent(read<double>(params, "trailing_stop_percent", 0.03));
            guards.push_back(std::move(guard));
        }

        // 时间止损
        if (read<bool>(params, "time_stop_enabled", false)) {
            auto guard = std::make_unique<TimeStopGuard>();
            guard->setMaxBars(read<int>(params, "max_bars", 20));
            guards.push_back(std::move(guard));
        }

        // ATR/MA/R2/MAE 止损
        if (read<bool>(params, "atr_stop_loss_enabled", false)) {
            int period = read<int>(params, "atr_period", 20);
            double mult = read<double>(params, "atr_multiplier", 2.0);
            guards.push_back(std::make_unique<AtrStopLossGuard>(period, mult));
        }

        if (read<bool>(params, "ma_stop_loss_enabled", false)) {
            int period = read<int>(params, "ma_period", 20);
            guards.push_back(std::make_unique<MaStopLossGuard>(period));
        }

        if (read<bool>(params, "r2_stop_loss_enabled", false)) {
            int period = read<int>(params, "r2_period", 10);
            double threshold = read<double>(params, "r2_threshold", 0.5);
            guards.push_back(std::make_unique<R2StopLossGuard>(period, threshold));
        }

        if (read<bool>(params, "mae_stop_loss_enabled", false)) {
            double percent = read<double>(params, "mae_percent", 0.05);
            guards.push_back(std::make_unique<MaeStopLossGuard>(percent));
        }
    }

    // 嵌套格式
    static void createFromNestedFormat(const nlohmann::json& params,
                                       Vector<std::unique_ptr<Guard>>& guards) {
        // 止损
        auto stopLoss = nested(params, "stop_loss");
        if (read<bool>(stopLoss, "enabled", false)) {
            auto guard = std::make_unique<StopLossGuard>();
            guard->setPercent(read<double>(stopLoss, "percent", 0.05));
            guards.push_back(std::move(guard));
        }

        // 止盈
        auto takeProfit = nested(params, "take_profit");
        if (read<bool>(takeProfit, "enabled", false)) {
            auto guard = std::make_unique<TakeProfitGuard>();
            guard->setPercent(read<double>(takeProfit, "percent", 0.05));
            guards.push_back(std::move(guard));
        }

        // 追踪止损
        auto trailingStop = nested(params, "trailing_stop");
        if (read<bool>(trailingStop, "enabled", false)) {
            auto guard = std::make_unique<TrailingStopGuard>();
            guard->setPercent(read<double>(trailingStop, "percent", 0.03));
            guards.push_back(std::move(guard));
        }

        // 时间止损
        auto timeStop = nested(params, "time_stop");
        if (read<bool>(timeStop, "enabled", false)) {
            auto guard = std::make_unique<TimeStopGuard>();
            guard->setMaxBars(read<int>(timeStop, "max_bars", 10));
            guards.push_back(std::move(guard));
        }

        // ATR 止损
        auto atrStopLoss = nested(params, "atr_stop_loss");
        if (read<bool>(atrStopLoss, "enabled", false)) {
            int period = read<int>(atrStopLoss, "period", 20);
            double mult = read<double>(atrStopLoss, "multiplier", 2.0);
            guards.push_back(std::make_unique<AtrStopLossGuard>(period, mult));
        }

        // MA 止损
        auto maStopLoss = nested(params, "ma_stop_loss");
        if (read<bool>(maStopLoss, "enabled", false)) {
            int period = read<int>(maStopLoss, "period", 20);
            guards.push_back(std::make_unique<MaStopLossGuard>(period));
        }

        // R² 止损
        auto r2StopLoss = nested(params, "r2_stop_loss");
        if (read<bool>(r2StopLoss, "enabled", false)) {
            int period = read<int>(r2StopLoss, "period", 10);
            double threshold = read<double>(r2StopLoss, "threshold", 0.5);
            guards.push_back(std::make_unique<R2StopLossGuard>(period, threshold));
        }

        // MAE 止损
        auto maeStopLoss = nested(params, "mae_stop_loss");
        if (read<bool>(maeStopLoss, "enabled", false)) {
            double percent = read<double>(maeStopLoss, "percent", 0.05);
            guards.push_back(std::make_unique<MaeStopLossGuard>(percent));
        }
    }
};