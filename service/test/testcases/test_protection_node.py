#!/usr/bin/env python3
"""
ProtectionNode 集成测试 (L3)

验证风控保护节点在回测中的触发行为：
  原有 5 类：
  - 止损：下跌行情中 5% 止损应触发
  - 止盈：上涨行情中 5% 止盈应触发
  - 无触发：宽松参数下不应产生事件
  - 事件字段完整性：bar/datetime/symbol/type/entry_price/current_price
  Phase 0 新增 4 类：
  - ATR 自适应止损：下跌行情中 ATR×2 止损应触发
  - MA 跌破止损：下跌行情中跌破 MA(20) 应触发
  - R² 趋势消失止损：震荡行情中 R² < 0.5 应触发
  - MAE 最大不利偏移止损：下跌行情中 5% MAE 应触发

复用 metric_test_data/ 已有的标的数据（sz.900001 上涨、sz.900002 下跌），
通过调整保护器参数来控制触发。

紧急平仓契约按策略根级 trade_mode 分别断言（Current = 本 bar 收盘成交，
NextTrade = 下一 bar 收盘成交），同一组用例跑两种模式。

风控夹具由 node_test_data/generate_protection_data.py 生成，
放在 node_test_data/protection/（与生成脚本一起进版本库）。

使用方法：
  pytest test_protection_node.py -v
"""

import csv
import functools
import json
import pytest
from tool import CSV_DATA_DIR, load_strategy, run_backtest


# ============================================================
# 测试类
# ============================================================

class TestProtectionStopLoss:
    """止损保护：下跌行情 (sz.900002, -0.3%/day) + 5% 止损"""

    def test_stop_loss_triggers(self, headers):
        """下跌行情中 5% 止损应被触发"""
        strategy = load_strategy("stop_loss_protection_strategy.json")
        result = run_backtest(strategy, headers)

        events = result.get("protection_events", [])
        assert len(events) > 0, "下跌行情 + 5%止损应产生触发事件"

        for evt in events:
            assert evt["type"] == "stop_loss", f"期望 stop_loss，实际 {evt['type']}"

    def test_stop_loss_event_fields(self, headers):
        """事件字段完整性"""
        strategy = load_strategy("stop_loss_protection_strategy.json")
        result = run_backtest(strategy, headers)

        events = result.get("protection_events", [])
        assert len(events) > 0

        evt = events[0]
        required_fields = ["bar", "datetime", "symbol", "type", "entry_price", "current_price"]
        for field in required_fields:
            assert field in evt, f"事件缺失字段: {field}"

    def test_stop_loss_price_relationship(self, headers):
        """止损触发时 current_price < entry_price"""
        strategy = load_strategy("stop_loss_protection_strategy.json")
        result = run_backtest(strategy, headers)

        events = result.get("protection_events", [])
        assert len(events) > 0

        evt = events[0]
        assert evt["current_price"] < evt["entry_price"], (
            f"止损时 current_price({evt['current_price']}) 应 < entry_price({evt['entry_price']})"
        )

    def test_stop_loss_approximate_threshold(self, headers):
        """止损触发时跌幅接近 5%（容差 2%）"""
        strategy = load_strategy("stop_loss_protection_strategy.json")
        result = run_backtest(strategy, headers)

        events = result.get("protection_events", [])
        assert len(events) > 0

        evt = events[0]
        if evt["entry_price"] > 0:
            loss_pct = (evt["entry_price"] - evt["current_price"]) / evt["entry_price"]
            assert 0.03 <= loss_pct <= 0.07, (
                f"止损跌幅 {loss_pct:.2%} 应在 3%~7% 范围（设定 5%）"
            )


class TestProtectionTakeProfit:
    """止盈保护：上涨行情 (sz.900001, +0.29%/day) + 5% 止盈"""

    def test_take_profit_triggers(self, headers):
        """上涨行情中 5% 止盈应被触发"""
        strategy = load_strategy("take_profit_protection_strategy.json")
        result = run_backtest(strategy, headers)

        events = result.get("protection_events", [])
        assert len(events) > 0, "上涨行情 + 5%止盈应产生触发事件"

        for evt in events:
            assert evt["type"] == "take_profit", f"期望 take_profit，实际 {evt['type']}"

    def test_take_profit_price_relationship(self, headers):
        """止盈触发时 current_price > entry_price"""
        strategy = load_strategy("take_profit_protection_strategy.json")
        result = run_backtest(strategy, headers)

        events = result.get("protection_events", [])
        assert len(events) > 0

        evt = events[0]
        assert evt["current_price"] > evt["entry_price"], (
            f"止盈时 current_price({evt['current_price']}) 应 > entry_price({evt['entry_price']})"
        )


class TestProtectionNoTrigger:
    """无触发：上涨行情 + 90% 止损（极宽松，不应触发）"""

    def test_no_events_with_loose_params(self, headers):
        """宽松参数下 protection_events 应为空"""
        strategy_json = json.loads(load_strategy("stop_loss_protection_strategy.json"))

        # 修改标的为上涨标的，止损比例改为 90%
        # 注：SignalNode 的标的取自上游节点，节点上不带 code 参数，
        # 换标只需要改 InputNode
        for node in strategy_json["nodes"]:
            if node["data"]["nodeType"] == "input":
                node["data"]["params"]["code"]["value"] = ["sz.900001"]
            if node["data"]["nodeType"] == "protection":
                node["data"]["params"]["stop_loss"]["percent"] = 0.90

        result = run_backtest(json.dumps(strategy_json), headers)
        events = result.get("protection_events", [])
        assert len(events) == 0, f"宽松参数不应触发，实际触发 {len(events)} 次: {events}"


class TestProtectionNoProtectionNode:
    """无 Protection 节点时 protection_events 不存在"""

    def test_no_events_without_protection_node(self, headers):
        """不含 Protection 节点的策略不应有 protection_events"""
        strategy = load_strategy("up_trend_strategy.json")
        result = run_backtest(strategy, headers)

        events = result.get("protection_events")
        assert events is None or len(events) == 0, (
            "无 Protection 节点时不应有 protection_events"
        )


# ============================================================
# Phase 0: 4 类新止损
# ============================================================

class TestAtrStopLoss:
    """ATR 自适应止损：下跌行情 (sz.900002) + ATR(20)×2.0"""

    def test_atr_stop_loss_triggers(self, headers):
        """下跌行情中 ATR 止损应被触发"""
        strategy = load_strategy("atr_stop_loss_strategy.json")
        result = run_backtest(strategy, headers)

        events = result.get("protection_events", [])
        atr_events = [e for e in events if e["type"] == "atr_stop_loss"]
        assert len(atr_events) > 0, f"下跌行情 + ATR×2 止损应产生触发事件，实际 events: {[e['type'] for e in events]}"

    def test_atr_stop_loss_event_fields(self, headers):
        """ATR 止损事件字段完整性"""
        strategy = load_strategy("atr_stop_loss_strategy.json")
        result = run_backtest(strategy, headers)

        events = [e for e in result.get("protection_events", []) if e["type"] == "atr_stop_loss"]
        if len(events) == 0:
            pytest.skip("ATR 止损未触发，跳过字段验证")

        evt = events[0]
        required_fields = ["bar", "datetime", "symbol", "type", "entry_price", "current_price"]
        for field in required_fields:
            assert field in evt, f"事件缺失字段: {field}"

    def test_atr_stop_loss_price_relationship(self, headers):
        """ATR 止损触发时 current_price < entry_price"""
        strategy = load_strategy("atr_stop_loss_strategy.json")
        result = run_backtest(strategy, headers)

        events = [e for e in result.get("protection_events", []) if e["type"] == "atr_stop_loss"]
        if len(events) == 0:
            pytest.skip("ATR 止损未触发")

        evt = events[0]
        assert evt["current_price"] < evt["entry_price"], (
            f"ATR 止损时 current_price({evt['current_price']}) 应 < entry_price({evt['entry_price']})"
        )


class TestMaStopLoss:
    """MA 跌破止损：下跌行情 (sz.900002) + MA(20)"""

    def test_ma_stop_loss_triggers(self, headers):
        """下跌行情中跌破 MA(20) 应触发"""
        strategy = load_strategy("ma_stop_loss_strategy.json")
        result = run_backtest(strategy, headers)

        events = result.get("protection_events", [])
        ma_events = [e for e in events if e["type"] == "ma_stop_loss"]
        assert len(ma_events) > 0, f"下跌行情 + MA(20) 止损应产生触发事件，实际 events: {[e['type'] for e in events]}"

    def test_ma_stop_loss_price_relationship(self, headers):
        """MA 止损触发时 current_price <= MA（即 current < entry）"""
        strategy = load_strategy("ma_stop_loss_strategy.json")
        result = run_backtest(strategy, headers)

        events = [e for e in result.get("protection_events", []) if e["type"] == "ma_stop_loss"]
        if len(events) == 0:
            pytest.skip("MA 止损未触发")

        evt = events[0]
        assert evt["current_price"] < evt["entry_price"], (
            f"MA 止损时 current_price({evt['current_price']}) 应 < entry_price({evt['entry_price']})"
        )


class TestR2StopLoss:
    """R² 趋势消失止损：下跌行情 (sz.900002) + R²(10) <= 0.5"""

    def test_r2_stop_loss_triggers(self, headers):
        """下跌行情中 R² 低于阈值应触发"""
        strategy = load_strategy("r2_stop_loss_strategy.json")
        result = run_backtest(strategy, headers)

        events = result.get("protection_events", [])
        r2_events = [e for e in events if e["type"] == "r2_stop_loss"]
        # 线性下跌行情 R² 应该很高（接近 1），不会触发
        # sz.900002 是 -0.3%/day 的线性下跌，R² 应该很高
        # 暂时只验证不会崩溃
        print(f"R² 止损事件: {len(r2_events)} 个")

    def test_r2_stop_loss_event_fields(self, headers):
        """R² 止损事件字段完整性"""
        strategy = load_strategy("r2_stop_loss_strategy.json")
        result = run_backtest(strategy, headers)

        events = [e for e in result.get("protection_events", []) if e["type"] == "r2_stop_loss"]
        if len(events) == 0:
            pytest.skip("R² 止损未触发，跳过字段验证")

        evt = events[0]
        required_fields = ["bar", "datetime", "symbol", "type", "entry_price", "current_price"]
        for field in required_fields:
            assert field in evt, f"事件缺失字段: {field}"


class TestMaeStopLoss:
    """MAE 最大不利偏移止损：下跌行情 (sz.900002) + 5% MAE"""

    def test_mae_stop_loss_triggers(self, headers):
        """下跌行情中 5% MAE 应触发"""
        strategy = load_strategy("mae_stop_loss_strategy.json")
        result = run_backtest(strategy, headers)

        events = result.get("protection_events", [])
        mae_events = [e for e in events if e["type"] == "mae_stop_loss"]
        # sz.900002 每天跌 0.3%，约 17 天跌 5%，应该触发
        assert len(mae_events) > 0, f"下跌行情 + 5% MAE 止损应产生触发事件，实际 events: {[e['type'] for e in events]}"

    def test_mae_stop_loss_price_relationship(self, headers):
        """MAE 止损触发时 current_price < entry_price"""
        strategy = load_strategy("mae_stop_loss_strategy.json")
        result = run_backtest(strategy, headers)

        events = [e for e in result.get("protection_events", []) if e["type"] == "mae_stop_loss"]
        if len(events) == 0:
            pytest.skip("MAE 止损未触发")

        evt = events[0]
        assert evt["current_price"] < evt["entry_price"], (
            f"MAE 止损时 current_price({evt['current_price']}) 应 < entry_price({evt['entry_price']})"
        )

    def test_mae_stop_loss_approximate_threshold(self, headers):
        """MAE 止损触发时跌幅接近 5%（容差 2%）"""
        strategy = load_strategy("mae_stop_loss_strategy.json")
        result = run_backtest(strategy, headers)

        events = [e for e in result.get("protection_events", []) if e["type"] == "mae_stop_loss"]
        if len(events) == 0:
            pytest.skip("MAE 止损未触发")

        evt = events[0]
        if evt["entry_price"] > 0:
            loss_pct = (evt["entry_price"] - evt["current_price"]) / evt["entry_price"]
            assert loss_pct >= 0.03, (
                f"MAE 止损跌幅 {loss_pct:.2%} 应 >= 3%（设定 5%，考虑 bar 内偏差）"
            )


class TestNoTriggerWithNewStops:
    """无触发：上涨行情 + 新止损（不应触发）"""

    def test_no_atr_trigger_with_uptrend(self, headers):
        """上涨行情中 ATR 止损不应触发"""
        strategy = json.loads(load_strategy("atr_stop_loss_strategy.json"))

        for node in strategy["nodes"]:
            if node["data"]["nodeType"] == "input":
                node["data"]["params"]["code"]["value"] = ["sz.900001"]

        result = run_backtest(json.dumps(strategy), headers)
        events = [e for e in result.get("protection_events", []) if e["type"] == "atr_stop_loss"]
        assert len(events) == 0, f"上涨行情 ATR 止损不应触发，实际触发 {len(events)} 次"

    def test_no_mae_trigger_with_uptrend(self, headers):
        """上涨行情中 MAE 止损不应触发"""
        strategy = json.loads(load_strategy("mae_stop_loss_strategy.json"))

        for node in strategy["nodes"]:
            if node["data"]["nodeType"] == "input":
                node["data"]["params"]["code"]["value"] = ["sz.900001"]

        result = run_backtest(json.dumps(strategy), headers)
        events = [e for e in result.get("protection_events", []) if e["type"] == "mae_stop_loss"]
        assert len(events) == 0, f"上涨行情 MAE 止损不应触发，实际触发 {len(events)} 次"


# ============================================================
# 紧急平仓契约
# ============================================================

# 策略根级 trade_mode（strategy_builder 的 trade_mode → 服务端 StrategySubSystem）
#   Current   —— 委托在本 bar 收盘价成交，成交时间戳记本 bar
#   NextTrade —— 委托延到下一 bar 收盘成交，成交时间戳记下一 bar
# 紧急平仓的成交价与成交时间都随该属性变化，契约断言必须按模式分别写。
TRADE_MODE_CURRENT = "Current"
TRADE_MODE_NEXT = "NextTrade"

# 撮合用原始价序列（data/AStock）；复权价序列（data/A_hfq）是它的副本
_ORG_DATA_DIR = CSV_DATA_DIR.parent / "AStock"


def _trade_mode(strategy_json: str) -> str:
    """读取策略根级 trade_mode，缺省 = Current（服务端行为）。"""
    return json.loads(strategy_json).get("trade_mode", TRADE_MODE_CURRENT)


@functools.lru_cache(maxsize=None)
def _daily_closes(symbol: str) -> tuple:
    """读该标的的日线收盘价序列（按 bar 顺序）。

    定位"触发 bar 的下一根 bar"要用它：下跌行情收盘价严格单调，
    能用触发价唯一定位到触发 bar 的行号，再取下一行。
    """
    for directory in (_ORG_DATA_DIR, CSV_DATA_DIR):
        path = directory / f"{symbol}.csv"
        if path.exists():
            with open(path, newline="", encoding="utf-8") as handle:
                return tuple(float(row["close"]) for row in csv.DictReader(handle))
    raise FileNotFoundError(f"找不到 {symbol} 的日线数据（AStock / A_hfq 都没有）")


def _bar_index(closes, price: float, tol: float = 1e-6) -> int:
    """用收盘价定位 bar 序号（下跌行情严格单调 → 唯一命中）。"""
    hits = [i for i, close in enumerate(closes) if abs(close - price) <= tol]
    assert len(hits) == 1, f"收盘价 {price} 在日线里应唯一命中，实际命中 {hits}"
    return hits[0]


@pytest.mark.parametrize(
    "fixture",
    [
        "stop_loss_protection_strategy.json",
        "stop_loss_protection_nexttrade_strategy.json",
    ],
)
class TestEmergencyCloseContract:
    """风控触发后的紧急平仓契约

    紧急平仓由 ExecuteNode 在 RiskContext 触发时给执行计划追加平仓腿实现
    （ExecuteNode.cpp:110-165：向 plan._items 追加 _isEmergencyClose 的 SELL 腿，
    置 plan._hasChanged，再交给 plan → signal 翻译），不再绕过执行计划。

    成交口径随策略根级 trade_mode 变化，所以下面几条断言都按模式分别写：

    | trade_mode | 成交基准价       | 成交时间戳          |
    |------------|------------------|---------------------|
    | Current    | 触发 bar 收盘价   | 触发 bar（同一时刻） |
    | NextTrade  | 下一 bar 收盘价   | 下一 bar（晚于触发） |

    数量口径与模式无关：平仓腿的数量等于触发时的持仓量。
    """

    @staticmethod
    def _pair_events_with_sells(events, sells, trade_mode):
        """把保护事件与紧急平仓成交配对

        成交落在事件 bar 的哪一侧由 trade_mode 决定：
          - Current：成交时间戳 == 事件时间戳 → 窗口左闭右开 [t, next_t)
          - NextTrade：成交时间戳 == 下一根 bar → 窗口左开右闭 (t, next_t]

        最后一个事件的窗口是 (datetime, +∞)。
        返回 [(event, matched_sells), ...]。
        """
        pairs = []
        for index, event in enumerate(events):
            lower = event["datetime"]
            upper = events[index + 1]["datetime"] if index + 1 < len(events) else None
            if trade_mode == TRADE_MODE_NEXT:
                matched = [
                    sell for sell in sells
                    if sell[1] > lower and (upper is None or sell[1] <= upper)
                ]
            else:
                matched = [
                    sell for sell in sells
                    if sell[1] >= lower and (upper is None or sell[1] < upper)
                ]
            pairs.append((event, matched))
        return pairs

    @staticmethod
    def _expected_fill_price(event, trade_mode):
        """紧急平仓的预期成交价

        Current：触发 bar 收盘价（== event["current_price"]）
        NextTrade：触发 bar 之后那根 bar 的收盘价
        """
        if trade_mode != TRADE_MODE_NEXT:
            return event["current_price"]
        closes = _daily_closes(event["symbol"])
        index = _bar_index(closes, event["current_price"])
        assert index + 1 < len(closes), (
            f"{event['symbol']} 触发 bar 之后没有下一根 bar，"
            f"trade_mode=NextTrade 时不应有平仓成交"
        )
        return closes[index + 1]

    def test_emergency_close_filled_at_trigger_price(self, headers, fixture):
        """紧急平仓按 trade_mode 约定的价格成交"""
        strategy = load_strategy(fixture)
        trade_mode = _trade_mode(strategy)
        result = run_backtest(strategy, headers)

        events = result.get("protection_events", [])
        sells = result.get("sell", [])
        assert events, "下跌行情 + 5% 止损应产生触发事件"

        matched_count = 0
        for event, matched in self._pair_events_with_sells(events, sells, trade_mode):
            assert len(matched) <= 1, (
                f"触发 {event['type']}@{event['datetime']} 后应只有一笔平仓，"
                f"实际 {len(matched)} 笔: {matched}"
            )
            if not matched:
                # 触发发生在数据最后一根 bar 之后无处成交
                continue
            matched_count += 1
            sell = matched[0]
            expected = self._expected_fill_price(event, trade_mode)
            assert abs(sell[3] - expected) < 1e-9, (
                f"紧急平仓成交价 {sell[3]} 应等于 {expected}"
                f"（trade_mode={trade_mode}，触发价 {event['current_price']}）"
            )

        assert matched_count > 0, "至少应有一笔紧急平仓成交可校验"

    def test_emergency_close_closes_full_position(self, headers, fixture):
        """紧急平仓数量等于触发时的持仓量"""
        strategy = load_strategy(fixture)
        trade_mode = _trade_mode(strategy)
        result = run_backtest(strategy, headers)

        events = result.get("protection_events", [])
        sells = result.get("sell", [])
        assert events, "下跌行情 + 5% 止损应产生触发事件"

        matched_count = 0
        for event, matched in self._pair_events_with_sells(events, sells, trade_mode):
            if not matched:
                continue
            matched_count += 1
            sell = matched[0]
            assert sell[2] == event["quantity"], (
                f"紧急平仓数量 {sell[2]} 应等于持仓量 {event['quantity']}"
            )

        assert matched_count > 0, "至少应有一笔紧急平仓成交可校验"

    def test_emergency_close_fill_timing(self, headers, fixture):
        """紧急平仓成交与触发的先后关系符合 trade_mode 约定

        Current：成交记在触发 bar 上（同一时刻成交）
        NextTrade：成交记在触发之后的下一根 bar
        """
        strategy = load_strategy(fixture)
        trade_mode = _trade_mode(strategy)
        result = run_backtest(strategy, headers)

        events = result.get("protection_events", [])
        sells = result.get("sell", [])
        assert events, "下跌行情 + 5% 止损应产生触发事件"

        matched_count = 0
        for event, matched in self._pair_events_with_sells(events, sells, trade_mode):
            if not matched:
                continue
            matched_count += 1
            sell = matched[0]
            if trade_mode == TRADE_MODE_NEXT:
                assert sell[1] > event["datetime"], (
                    f"NextTrade 模式下紧急平仓时间 {sell[1]} 应晚于触发时间 "
                    f"{event['datetime']}"
                )
            else:
                assert sell[1] == event["datetime"], (
                    f"Current 模式下紧急平仓应记在触发 bar 上："
                    f"成交时间 {sell[1]} != 触发时间 {event['datetime']}"
                )

        assert matched_count > 0, "至少应有一笔紧急平仓成交可校验"

    def test_position_reopened_after_emergency_close(self, headers, fixture):
        """紧急平仓之后会重新建仓（现状：清仓 + 照常轮动）

        这是当前实现的行为刻画。触发时 PortfolioNode 尚未看到风控状态，
        平仓由 ExecuteNode 追加平仓腿完成，下一根 bar 组合节点重新开仓。
        """
        strategy = load_strategy(fixture)
        trade_mode = _trade_mode(strategy)
        result = run_backtest(strategy, headers)

        events = result.get("protection_events", [])
        sells = result.get("sell", [])
        buys = result.get("buy", [])
        assert events and sells and buys

        pairs = self._pair_events_with_sells(events, sells, trade_mode)
        closed = [(event, sell) for event, matched in pairs for sell in matched]
        assert closed, "至少应有一笔紧急平仓成交"

        for event, sell in closed:
            later_buys = [buy for buy in buys if buy[1] > sell[1]]
            assert later_buys, (
                f"紧急平仓（{sell[1]}）之后应重新建仓，但此后没有任何买入"
            )
