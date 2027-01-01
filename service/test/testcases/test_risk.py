#!/usr/bin/env python3
"""GET /v0/risk/factor 契约与数值正确性测试。

范式同 test_cusum_api.py：Python 独立算期望值 → 调 API → 对比。

- 合成 universe：36 只标的 × 90 个交易日的日线经 /v0/quote/data 写入
  quote.db 的 stock_1d 表，标的 910001.SH ~ 910036.SH（避开真实标的），
  session 结束时逐个删除。
- 收益结构：910001~910018 前 45 天 +1%、后 45 天 -1%（覆盖奇偶规则）；
  910019~910036 奇号 +1%、偶号 -1%。因此每日涨跌家数完全可预测：
  前 45 天 U=27/D=9，后 45 天 U=9/D=27（M=36），B=(U-D)/M=±0.5。
- 所有请求都显式携带 36 个 symbol。
- tau 是 score-driven 滤波后的值，tau_raw 是未滤波的原始截面一致性 (M·B²-1)/(M-1)；
  计数口径的复核用 tau_raw，滤波值的内部自洽用 tau。

服务不可用（ConnectionError）或端点 404 / 501 时，相关用例整组 skip。
"""

from __future__ import annotations

import calendar
import math
import sys
from datetime import date, timedelta
from pathlib import Path
from typing import Dict, List

import pytest
import requests
import urllib3

urllib3.disable_warnings()

sys.path.insert(0, str(Path(__file__).parent))
from tool import (  # noqa: E402
    BASE_URL,
    get_auth_token,
)

# ============================================================
# 配置
# ============================================================

API_URL = f"{BASE_URL}/risk/factor"
VERIFY_SSL = False
TIMEOUT = 180            # 秒

N_STOCKS = 36
N_DAYS = 90
FLIP_DAY = 45            # 0-based：第 46 个交易日切换 regime
START_DATE = date(2024, 1, 2)
SYMBOLS = [f"9100{no:02d}.SH" for no in range(1, N_STOCKS + 1)]

_ROW_FIELDS = ("date", "rho", "tau", "tau_raw", "eta", "q", "breadth", "up", "down", "n_stocks")
_MODEL_FIELDS = ("omega", "alpha", "beta", "halflife_days", "overdispersion")


# ============================================================
# 断言工具
# ============================================================

def assert_close(actual, expected, rel_tol=1e-6, abs_tol=1e-9, label=""):
    """expected 接近 0 时用绝对误差; 其余用相对误差。
    为什么: expected≈0 时相对误差会把正常偏差放大成天文数字, 断言误报。"""
    if abs(expected) < 1e-6:
        assert abs(actual - expected) <= abs_tol, f"{label}: |{actual}-{expected}| > {abs_tol}"
    else:
        assert abs(actual - expected) / abs(expected) <= rel_tol, f"{label}: 相对误差超限"


def _sigmoid(x: float) -> float:
    """服务端 systemic_sigmoid 的同款实现：σ(eta)。"""
    if x >= 0.0:
        e = math.exp(-x)
        return 1.0 / (1.0 + e)
    e = math.exp(x)
    return e / (1.0 + e)


def _ok_json(resp: requests.Response, label: str):
    assert resp.status_code == 200, f"{label}: HTTP {resp.status_code}: {resp.text[:300]}"
    try:
        return resp.json()
    except ValueError as exc:
        raise AssertionError(f"{label}: 响应不是合法 JSON: {exc}; body={resp.text[:300]}")


def _is_number(value) -> bool:
    return isinstance(value, (int, float)) and not isinstance(value, bool)


# ============================================================
# 合成 universe（价格与期望值）
# ============================================================

def _trading_days(start: date, count: int) -> List[date]:
    """从 start 起取 count 个工作日（跳过周末）。"""
    days: List[date] = []
    cur = start
    while len(days) < count:
        if cur.weekday() < 5:
            days.append(cur)
        cur += timedelta(days=1)
    return days


def _daily_return(stock_no: int, day_no: int) -> float:
    """1-based 标的序号、0-based 交易日序号 → 当日收益。

    910001~910018 前 45 天 +1%、后 45 天 -1%（覆盖奇偶规则）；
    910019~910036 奇号 +1%、偶号 -1%。
    """
    if stock_no <= 18:
        return 0.01 if day_no < FLIP_DAY else -0.01
    return 0.01 if stock_no % 2 == 1 else -0.01


def _build_universe():
    days = _trading_days(START_DATE, N_DAYS)
    closes: Dict[str, List[float]] = {}
    for stock_no, symbol in enumerate(SYMBOLS, start=1):
        values: List[float] = []
        prev_close = 100.0
        # day 0 也从 100.0 基线产生 ±1% 收益，使前 45/后 45 天严格对半
        for day_no in range(N_DAYS):
            close = round(prev_close * (1.0 + _daily_return(stock_no, day_no)), 4)
            values.append(close)
            prev_close = close
        closes[symbol] = values
    return days, closes


def _csv_lines(days: List[date], closes: List[float], volume: int) -> List[str]:
    """日线 CSV 行（含表头）: datetime,open,close,high,low,volume,amount。

    open 用前收盘，high/low 覆盖 open 与 close，保证 OHLC 自洽。
    """
    lines = ["datetime,open,close,high,low,volume,amount"]
    prev_close = 100.0
    for day, close in zip(days, closes):
        open_ = prev_close
        high = round(max(open_, close) * 1.005, 4)
        low = round(min(open_, close) * 0.995, 4)
        lines.append(
            f"{day.isoformat()},{open_:.4f},{close:.4f},{high:.4f},{low:.4f},"
            f"{volume},{int(close * volume)}"
        )
        prev_close = close
    return lines


def _to_internal(symbol: str) -> str:
    """910001.SH → sh.910001"""
    code, _, market = symbol.partition(".")
    return f"{market.lower()}.{code}"


def _compute_expected(days: List[date], closes: Dict[str, List[float]]) -> Dict[str, dict]:
    """独立参考实现（不 import C++ / tools/verify_sign_concordance.py）：

    每日 U/D、B=(U-D)/M、τ̂•=(M·B²-1)/(M-1)。
    """
    expected: Dict[str, dict] = {}
    symbols = sorted(closes)
    for t in range(1, len(days)):  # 第 1 天没有前收盘，不构成涨跌
        up = down = 0
        for symbol in symbols:
            prev_close, close = closes[symbol][t - 1], closes[symbol][t]
            if close > prev_close:
                up += 1
            elif close < prev_close:
                down += 1
        m = up + down
        breadth = (up - down) / m if m else 0.0
        tau = (m * breadth * breadth - 1.0) / (m - 1) if m > 1 else float("nan")
        expected[days[t].isoformat()] = {
            "up": up,
            "down": down,
            "n": m,
            "breadth": abs(breadth),
            "tau": tau,
        }
    return expected


@pytest.fixture(scope="session")
def synthetic_universe(auth_token):
    """把 36 只合成标的 × 90 个交易日的日线写进 quote.db，yield 期望值，teardown 删除。"""
    if auth_token is None:
        pytest.skip(f"服务不可用（{BASE_URL} 登录失败）")

    headers = {"Authorization": auth_token} if auth_token else {}
    days, closes = _build_universe()
    created: List[str] = []
    try:
        for idx, symbol in enumerate(SYMBOLS):
            lines = _csv_lines(days, closes[symbol], volume=1_000_000 + idx * 10_000)
            internal = _to_internal(symbol)
            resp = requests.post(
                f"{BASE_URL}/v0/quote/data",
                json={
                    "action": "import",
                    "table": "stock_1d",
                    "symbol": internal,
                    "data": lines,
                    "data_hfq": lines,
                },
                headers=headers,
                verify=VERIFY_SSL,
                timeout=TIMEOUT,
            )
            assert resp.status_code == 200, (
                f"[risk-factor] 写 {symbol} 进 quote.db 失败: "
                f"HTTP {resp.status_code}: {resp.text[:300]}"
            )
            created.append(internal)
        yield {
            "symbols": SYMBOLS,
            "symbol_param": ",".join(SYMBOLS),
            "days": days,
            "closes": closes,
            "expected": _compute_expected(days, closes),
            "start": int(calendar.timegm((days[0] - timedelta(days=3)).timetuple())),
            "end": int(calendar.timegm((days[-1] + timedelta(days=3)).timetuple())),
        }
    finally:
        for internal in created:
            try:
                requests.delete(
                    f"{BASE_URL}/v0/quote",
                    params={"table": "stock_1d", "symbol": internal},
                    headers=headers,
                    verify=VERIFY_SSL,
                    timeout=TIMEOUT,
                )
            except Exception:
                pass


# ============================================================
# API fixtures
# ============================================================

@pytest.fixture(scope="session")
def auth_token():
    """返回 token；连接失败返回 None（由 risk_api 统一 skip，避免每用例重复登录）。"""
    try:
        return get_auth_token()
    except requests.exceptions.ConnectionError:
        return None
    except requests.exceptions.RequestException:
        # 登录失败不阻断端点契约验证；由端点响应决定通过/失败
        return ""


@pytest.fixture(scope="session")
def risk_api(auth_token, synthetic_universe):
    """带缓存的 GET 调用器；服务不可用 / 端点未实现时每个用例 skip。

    注意：skip 必须发生在调用点而不是 fixture setup——session fixture 在 setup
    阶段 raise Skipped 会被 pytest 视为未缓存，导致每个用例重跑登录（十几秒）。
    """
    if auth_token is None:
        reason = f"服务不可用（{BASE_URL} 登录失败）"

        def _skip(*args, **kwargs):
            pytest.skip(reason)

        return _skip

    headers = {"Authorization": auth_token} if auth_token else {}
    cache: Dict[tuple, requests.Response] = {}

    def _query(action: str, symbol: str | None = None, interval: str = "1d") -> dict:
        return {
            "action": action,
            "symbol": symbol if symbol is not None else synthetic_universe["symbol_param"],
            "start": synthetic_universe["start"],
            "end": synthetic_universe["end"],
            "interval": interval,
        }

    def _request(params: dict) -> requests.Response:
        try:
            return requests.get(
                API_URL,
                params=params,
                headers=headers,
                verify=VERIFY_SSL,
                timeout=TIMEOUT,
            )
        except requests.exceptions.ConnectionError as exc:
            pytest.skip(f"服务不可用（{API_URL}）: {exc}")

    probe_params = _query("systemic")
    try:
        probe = requests.get(
            API_URL,
            params=probe_params,
            headers=headers,
            verify=VERIFY_SSL,
            timeout=TIMEOUT,
        )
    except requests.exceptions.ConnectionError as exc:
        reason = f"服务不可用（{API_URL}）: {exc}"

        def _skip(*args, **kwargs):
            pytest.skip(reason)

        return _skip

    if probe.status_code in (404, 501):
        reason = f"GET {API_URL} 尚未就绪（HTTP {probe.status_code}）"

        def _skip(*args, **kwargs):
            pytest.skip(reason)

        return _skip
    cache[tuple(sorted(probe_params.items()))] = probe

    def _get(action: str, symbol: str | None = None, interval: str = "1d") -> requests.Response:
        params = _query(action, symbol, interval)
        key = tuple(sorted(params.items()))
        if key not in cache:
            cache[key] = _request(params)
        return cache[key]

    return _get


def _systemic_payload(risk_api):
    resp = risk_api("systemic")
    body = _ok_json(resp, "action=systemic")
    assert isinstance(body, dict), f"顶层应为对象, 实际 {type(body).__name__}"
    rows = body.get("systemic")
    assert isinstance(rows, list) and rows, f"systemic 应为非空数组: {str(body)[:300]}"
    return body, rows


def _matched_dates(universe, rows):
    """对齐 API 行与 Python 期望；只认 n_stocks == 合成 universe 大小的日期。"""
    by_date = {}
    for row in rows:
        d = row.get("date")
        if isinstance(d, str):
            by_date[d] = row

    expected = universe["expected"]
    m = len(universe["symbols"])
    matched = [
        d for d in sorted(expected)
        if d in by_date and by_date[d].get("n_stocks") == m
    ]
    if len(matched) < 30:
        api_sample = [
            (r.get("date"), r.get("n_stocks"), r.get("up"), r.get("down"))
            for r in rows[:3]
        ]
        exp_sample = [(d, expected[d]["up"], expected[d]["down"]) for d in sorted(expected)[:3]]
        pytest.fail(
            f"仅 {len(matched)} 个交易日能与合成 universe 对齐（要求 >=30 且 "
            f"n_stocks=={m}）。API 前几行(date,n_stocks,up,down): {api_sample}；"
            f"Python 期望前几行(date,up,down): {exp_sample}。常见原因: 服务端没有从 "
            f"quote.db 的 stock_1d 读取合成日线、或 symbol 过滤未生效。"
        )
    return by_date, matched


# ============================================================
# 用例
# ============================================================

def test_systemic_structure(risk_api):
    """action=systemic：顶层/model/逐日字段齐全且类型正确。"""
    body, rows = _systemic_payload(risk_api)
    assert body.get("action") == "systemic", f"action 回显错误: {body.get('action')!r}"

    model = body.get("model")
    assert isinstance(model, dict), f"缺少 model 对象, 顶层字段: {sorted(body)}"
    for key in _MODEL_FIELDS:
        assert key in model, f"model 缺少 {key}，实际字段: {sorted(model)}"
    for key in ("omega", "alpha", "beta", "overdispersion"):
        assert _is_number(model[key]), f"model.{key} 应为数值, 实际 {model[key]!r}"
    if model["halflife_days"] is not None:  # beta≈1 时可能无定义，由 halflife 用例处理
        assert _is_number(model["halflife_days"]), \
            f"model.halflife_days 应为数值或 null, 实际 {model['halflife_days']!r}"

    for idx, row in enumerate(rows):
        assert isinstance(row, dict), f"systemic[{idx}] 不是对象"
        for key in _ROW_FIELDS:
            assert key in row, f"systemic[{idx}] 缺少 {key}，实际字段: {sorted(row)}"
        assert isinstance(row["date"], str) and len(row["date"]) >= 10, \
            f"systemic[{idx}].date 应为 YYYY-MM-DD 字符串, 实际 {row['date']!r}"
        for key in ("rho", "tau", "tau_raw", "eta", "q", "breadth"):
            assert _is_number(row[key]), \
                f"systemic[{idx}].{key} 应为数值, 实际 {row[key]!r}"
        for key in ("up", "down", "n_stocks"):
            assert isinstance(row[key], int), \
                f"systemic[{idx}].{key} 应为整数, 实际 {row[key]!r}"
        assert row["up"] >= 0 and row["down"] >= 0
        assert row["n_stocks"] >= row["up"] + row["down"] > 0, (
            f"systemic[{idx}] n_stocks={row['n_stocks']} 小于 "
            f"up+down={row['up'] + row['down']}"
        )

    if "liquidity" in body and body["liquidity"] is not None:
        assert isinstance(body["liquidity"], list), "action=systemic 时 liquidity 应为数组"


def test_daily_up_down_and_tau_raw_match_python(risk_api, synthetic_universe):
    """逐日 up/down 与 tau_raw 与 Python 从 CSV 收盘价独立算出的结果一致。

    tau_raw 是未滤波的截面一致性 τ̂• = (M·B²-1)/(M-1)，直接由涨跌家数推出；
    tau 是 score-driven 滤波后的值，与原始口径之间只差参数估计误差。
    """
    _, rows = _systemic_payload(risk_api)
    by_date, matched = _matched_dates(synthetic_universe, rows)
    expected = synthetic_universe["expected"]

    for d in matched:
        row = by_date[d]
        exp = expected[d]
        assert (row["up"], row["down"]) == (exp["up"], exp["down"]), (
            f"{d}: API up/down=({row['up']},{row['down']})，"
            f"Python 从收盘价算出 ({exp['up']},{exp['down']})"
        )
        assert_close(float(row["tau_raw"]), exp["tau"],
                     rel_tol=1e-12, abs_tol=1e-12, label=f"{d} tau_raw")


def test_proposition_1_identity(risk_api, synthetic_universe):
    """τ̂• == (M·τ̂⋆²-1)/(M-1)，τ̂⋆=sign(R)·B ⇒ 平方后即 (M·B²-1)/(M-1)。

    只用 API 返回的 up/down 重算右端，与 tau_raw 对比，误差应为 0（容差 1e-12）。
    """
    _, rows = _systemic_payload(risk_api)
    by_date, matched = _matched_dates(synthetic_universe, rows)

    for d in matched:
        row = by_date[d]
        m = int(row["up"]) + int(row["down"])
        assert m > 1, f"{d}: M={m}，无法定义成对一致性"
        b = (int(row["up"]) - int(row["down"])) / m   # 有符号广度
        expected_tau = (m * b * b - 1.0) / (m - 1.0)
        diff = abs(float(row["tau_raw"]) - expected_tau)
        assert diff <= 1e-12, (
            f"{d}: tau_raw={row['tau_raw']!r} vs (M*B^2-1)/(M-1)={expected_tau!r}, "
            f"偏差 {diff:.3e} > 1e-12"
        )


def test_filtered_values_are_consistent(risk_api):
    """滤波后的 tau/q/rho/eta 内部自洽：q=σ(η)、tau=2q-1、rho=sin(π/2·τ)。"""
    _, rows = _systemic_payload(risk_api)
    for idx, row in enumerate(rows):
        label = f"systemic[{idx}] {row['date']}"
        eta = float(row["eta"])
        q = float(row["q"])
        tau = float(row["tau"])
        rho = float(row["rho"])

        assert_close(q, _sigmoid(eta), rel_tol=1e-12, abs_tol=1e-15,
                     label=f"{label} q vs σ(eta)")
        assert_close(tau, 2.0 * q - 1.0, rel_tol=1e-12, abs_tol=1e-15,
                     label=f"{label} tau vs 2q-1")
        assert_close(rho, math.sin(math.pi / 2.0 * tau), rel_tol=1e-12, abs_tol=1e-15,
                     label=f"{label} rho vs sin(pi/2*tau)")


def test_field_ranges_and_breadth(risk_api):
    """rho∈[0,1]、tau/tau_raw∈[-1,1]、breadth == |up-down|/(up+down)（逐行）。"""
    _, rows = _systemic_payload(risk_api)
    for idx, row in enumerate(rows):
        label = f"systemic[{idx}] {row['date']}"
        assert -1e-12 <= float(row["rho"]) <= 1.0 + 1e-12, \
            f"{label}: rho={row['rho']} 不在 [0,1]"
        assert -1.0 - 1e-12 <= float(row["tau"]) <= 1.0 + 1e-12, \
            f"{label}: tau={row['tau']} 不在 [-1,1]"
        assert -1.0 - 1e-12 <= float(row["tau_raw"]) <= 1.0 + 1e-12, \
            f"{label}: tau_raw={row['tau_raw']} 不在 [-1,1]"

        up, down = int(row["up"]), int(row["down"])
        total = up + down
        assert total > 0, f"{label}: up+down=0"
        expected_breadth = abs(up - down) / total
        diff = abs(float(row["breadth"]) - expected_breadth)
        assert diff <= 1e-12, (
            f"{label}: breadth={row['breadth']!r} vs |up-down|/(up+down)="
            f"{expected_breadth!r}, 偏差 {diff:.3e} > 1e-12"
        )


def test_halflife_matches_beta(risk_api):
    """halflife_days ≈ ln(0.5)/ln(beta)；beta 接近 1 时 halflife 病态，用宽松容差。"""
    body, _ = _systemic_payload(risk_api)
    model = body.get("model") or {}
    beta = model.get("beta")
    halflife = model.get("halflife_days")

    assert _is_number(beta), f"model.beta 不是数值: {beta!r}"
    if halflife is None:
        pytest.skip("model.halflife_days 为 null，无法校验 ln(0.5)/ln(beta)")
    if not (0.0 < float(beta) < 1.0):
        pytest.skip(f"beta={beta} 不在 (0,1)，halflife 无定义（beta→1 时趋于无穷）")

    expected = math.log(0.5) / math.log(float(beta))
    # beta 接近 1 时 ln(beta) 极小，halflife 对 beta 的拟合精度高度敏感 → 宽松容差
    assert_close(float(halflife), expected, rel_tol=0.25, abs_tol=1.0,
                 label=f"halflife_days vs ln(0.5)/ln(beta), beta={beta}")


def test_action_all_contains_both_sections(risk_api):
    """action=all：同时含 systemic 与 liquidity。"""
    body = _ok_json(risk_api("all"), "action=all")
    assert isinstance(body, dict), f"顶层应为对象, 实际 {type(body).__name__}"
    assert body.get("action") == "all", f"action 回显错误: {body.get('action')!r}"

    systemic = body.get("systemic")
    liquidity = body.get("liquidity")
    assert isinstance(systemic, list) and systemic, "action=all 时 systemic 应为非空数组"
    assert isinstance(liquidity, list), "action=all 时 liquidity 应为数组"


def test_action_liquidity_returns_array(risk_api):
    """action=liquidity：liquidity 为数组。"""
    body = _ok_json(risk_api("liquidity"), "action=liquidity")
    assert isinstance(body, dict), f"顶层应为对象, 实际 {type(body).__name__}"
    assert body.get("action") == "liquidity", f"action 回显错误: {body.get('action')!r}"
    assert isinstance(body.get("liquidity"), list), "liquidity 应为数组"


def test_invalid_action_returns_400(risk_api):
    """非法 action → 400，且 body 含可操作说明（指出合法取值）。"""
    resp = risk_api("not_a_real_action")
    assert resp.status_code == 400, (
        f"非法 action 应返回 400，实际 {resp.status_code}: {resp.text[:300]}"
    )
    body = resp.text.strip()
    assert body, "400 响应体为空，缺少可操作说明"
    low = body.lower()
    assert "action" in low, f"400 说明未提及 action: {body[:300]}"
    assert any(name in low for name in ("systemic", "liquidity", "all")), (
        f"400 说明未指出合法取值（all/systemic/liquidity）: {body[:300]}"
    )


def test_weekly_interval_has_fewer_points(risk_api):
    """interval=1w 的点数少于 1d（90 个交易日 ≈ 18 周）。"""
    daily = risk_api("systemic", interval="1d")
    weekly = risk_api("systemic", interval="1w")
    daily_rows = _ok_json(daily, "interval=1d").get("systemic") or []
    weekly_rows = _ok_json(weekly, "interval=1w").get("systemic") or []
    assert daily_rows, "interval=1d 返回空数组"
    assert weekly_rows, "interval=1w 返回空数组"
    assert len(weekly_rows) < len(daily_rows), (
        f"1w 点数应少于 1d: 1d={len(daily_rows)}, 1w={len(weekly_rows)}"
    )


# ============================================================
# POST body 传标的集
# ============================================================

def _post(auth_token, body: dict) -> requests.Response:
    if auth_token is None:
        pytest.skip(f"服务不可用（{API_URL} 登录失败）")
    headers = {"Authorization": auth_token} if auth_token else {}
    try:
        return requests.post(
            API_URL,
            json=body,
            headers=headers,
            verify=VERIFY_SSL,
            timeout=TIMEOUT,
        )
    except requests.exceptions.ConnectionError as exc:
        pytest.skip(f"服务不可用（{API_URL}）: {exc}")


def _post_body(synthetic_universe, symbols) -> dict:
    return {
        "action": "systemic",
        "symbols": symbols,
        "start": synthetic_universe["start"],
        "end": synthetic_universe["end"],
        "interval": "1d",
    }


def test_post_systemic_matches_get(auth_token, synthetic_universe):
    """POST body 传 symbols 与 GET 传 symbol 结果一致。"""
    symbols = synthetic_universe["symbols"]
    resp = _post(auth_token, _post_body(synthetic_universe, symbols))
    body = _ok_json(resp, "POST action=systemic")
    post_rows = body.get("systemic") or []
    assert post_rows, "POST 返回的 systemic 为空"

    get_resp = requests.get(
        API_URL,
        params={
            "action": "systemic",
            "symbol": ",".join(symbols),
            "start": synthetic_universe["start"],
            "end": synthetic_universe["end"],
            "interval": "1d",
        },
        headers={"Authorization": auth_token} if auth_token else {},
        verify=VERIFY_SSL,
        timeout=TIMEOUT,
    )
    get_rows = _ok_json(get_resp, "GET action=systemic").get("systemic") or []
    assert len(post_rows) == len(get_rows)
    for post_row, get_row in zip(post_rows, get_rows):
        assert post_row["date"] == get_row["date"]
        assert post_row["up"] == get_row["up"]
        assert post_row["down"] == get_row["down"]
        assert_close(float(post_row["rho"]), float(get_row["rho"]), label=post_row["date"])
        assert_close(float(post_row["tau_raw"]), float(get_row["tau_raw"]), label=post_row["date"])


def test_post_dedup_symbols(auth_token, synthetic_universe):
    """symbols 里重复的标的不会在涨跌家数里重复计数。"""
    symbols = synthetic_universe["symbols"]
    resp = _post(auth_token,
                 _post_body(synthetic_universe, symbols + symbols))
    rows = _ok_json(resp, "POST 重复 symbols").get("systemic") or []
    assert rows, "POST 返回的 systemic 为空"
    m = len(symbols)
    for row in rows:
        assert row["n_stocks"] == m, (
            f"{row['date']}: n_stocks={row['n_stocks']}，重复标的应被去重为 {m}"
        )


def test_post_accepts_internal_symbol_format(auth_token, synthetic_universe):
    """symbols 接受 sh.910001 内部格式，与 910001.SH 结果一致。"""
    external = synthetic_universe["symbols"]
    internal = [f"sh.{code.split('.')[0]}" for code in external]

    resp_ext = _post(auth_token, _post_body(synthetic_universe, external))
    resp_int = _post(auth_token, _post_body(synthetic_universe, internal))
    rows_ext = _ok_json(resp_ext, "POST 外部格式").get("systemic") or []
    rows_int = _ok_json(resp_int, "POST 内部格式").get("systemic") or []
    assert rows_ext and rows_int
    assert len(rows_ext) == len(rows_int)
    for ext_row, int_row in zip(rows_ext, rows_int):
        assert ext_row["date"] == int_row["date"]
        assert ext_row["up"] == int_row["up"]
        assert ext_row["down"] == int_row["down"]


def test_post_missing_symbols_returns_400(auth_token, synthetic_universe):
    """POST 不传 symbols → 400。"""
    resp = _post(auth_token, {
        "action": "systemic",
        "start": synthetic_universe["start"],
        "end": synthetic_universe["end"],
    })
    assert resp.status_code == 400, (
        f"缺 symbols 应返回 400，实际 {resp.status_code}: {resp.text[:300]}"
    )


def test_get_without_symbol_returns_400(auth_token, synthetic_universe):
    """GET 不传 symbol → 400。"""
    if auth_token is None:
        pytest.skip(f"服务不可用（{API_URL} 登录失败）")
    resp = requests.get(
        API_URL,
        params={"action": "systemic"},
        headers={"Authorization": auth_token} if auth_token else {},
        verify=VERIFY_SSL,
        timeout=TIMEOUT,
    )
    assert resp.status_code == 400, (
        f"缺 symbol 应返回 400，实际 {resp.status_code}: {resp.text[:300]}"
    )
