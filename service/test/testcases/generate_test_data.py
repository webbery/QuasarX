#!/usr/bin/env python3
"""
生成回测指标验证的标准测试数据

为每个测试用例生成：
1. CSV 格式的价格数据（供 C++ 回测引擎使用）
2. JSON 格式的预期指标值（供 Python 对比使用）
3. 策略脚本 JSON（供回测 API 使用）

输出目录：service/test/data/metric_test/
"""

import os
import csv
import json
import shutil
import sys
import numpy as np
from datetime import datetime, timedelta
from pathlib import Path

# ============================================================
# 配置
# ============================================================

# 路径统一从 tool.py 解析
sys.path.insert(0, str(Path(__file__).parent))
from tool import _DATA_DIR as SERVICE_DATA_DIR

# 股票数据路径（T1 日线模式）
# 后复权数据（用于指标计算）
HFQ_DIR = SERVICE_DATA_DIR / "A_hfq"
# 原始价格数据（用于实际交易撮合）
ORG_DIR = SERVICE_DATA_DIR / "AStock"

# 股票分钟频数据路径（按频率分层，与 download_quote_bs.py --asset-type stock 的输出同构）
# 导入侧：conftest.py 的 upload_test_data 扫 stock_hfq/{freq}/ → 表 stock_{freq}
INTRADAY_HFQ_ROOT = SERVICE_DATA_DIR / "stock_hfq"
INTRADAY_ORG_ROOT = SERVICE_DATA_DIR / "stock_org"
INTRADAY_FREQ = "30m"
# A 股 30 分钟 bar 的结束时刻（BaoStock 同口径），每日 8 根
INTRADAY_BAR_TIMES = ["10:00", "10:30", "11:00", "11:30",
                      "13:30", "14:00", "14:30", "15:00"]

# 确保目录存在
HFQ_DIR.mkdir(parents=True, exist_ok=True)
ORG_DIR.mkdir(parents=True, exist_ok=True)

# 测试用例汇总输出到 testcases 目录
TESTCASES_DIR = Path(__file__).parent
METRIC_TEST_DIR = TESTCASES_DIR / "metric_test_data"
METRIC_TEST_DIR.mkdir(parents=True, exist_ok=True)

START_DATE = datetime(2023, 1, 1)
YEAR_DAYS = 252


# ============================================================
# 价格序列生成器
# ============================================================

def generate_up_trend(days=60):
    """单边上涨"""
    prices = [100.0]
    for _ in range(days - 1):
        prices.append(prices[-1] * (1 + 0.003))  # 每日涨 0.3%
    return prices


def generate_down_trend(days=60):
    """单边下跌"""
    prices = [100.0]
    for _ in range(days - 1):
        prices.append(prices[-1] * (1 - 0.003))  # 每日跌 0.3%
    return prices


def generate_rise_fall(days=60):
    """先涨后跌"""
    prices = [100.0]
    # 前 1/3 上涨
    for _ in range(days // 3):
        prices.append(prices[-1] * (1 + 0.005))
    # 中间 1/3 下跌
    for _ in range(days // 3):
        prices.append(prices[-1] * (1 - 0.005))
    # 最后 1/3 震荡
    np.random.seed(42)
    for _ in range(days - len(prices)):
        prices.append(prices[-1] * (1 + np.random.normal(0, 0.002)))
    return prices


def generate_sideways(days=60):
    """横盘震荡"""
    np.random.seed(42)
    prices = [100.0]
    for _ in range(days - 1):
        prices.append(prices[-1] * (1 + np.random.normal(0, 0.003)))
    return prices


def generate_high_volatility(days=60):
    """高波动率"""
    np.random.seed(42)
    prices = [100.0]
    for _ in range(days - 1):
        prices.append(prices[-1] * (1 + np.random.normal(0, 0.02)))  # 2% 波动
    return prices


def generate_steady_trend(days=120):
    """稳定上涨趋势"""
    np.random.seed(42)
    prices = [100.0]
    for _ in range(days - 1):
        # 漂移 0.05% + 噪声 0.5%
        prices.append(prices[-1] * (1 + 0.0005 + np.random.normal(0, 0.005)))
    return prices


def generate_mean_shift(total_days=200, shift_point=100, base_price=100.0,
                        noise_std=0.005, shift_size=0.01):
    """
    生成均值偏移数据（用于 CUSUM 变点检测验证）

    收益率序列有持续均值偏移：
    - 前 shift_point 天：returns ~ N(0, noise_std)
    - 后 (total_days - shift_point) 天：returns ~ N(shift_size, noise_std)

    然后用随机游走重构价格序列。已知变点在 shift_point 位置。

    参数:
        total_days: 总天数
        shift_point: 变点位置（第几天开始偏移）
        base_price: 起始价格
        noise_std: 收益率噪声标准差
        shift_size: 收益率均值偏移量

    返回:
        prices: 价格序列
    """
    np.random.seed(42)
    # 1. 生成有均值偏移的收益率序列
    returns = []
    for i in range(total_days):
        if i < shift_point:
            r = np.random.normal(0, noise_std)
        else:
            r = np.random.normal(shift_size, noise_std)
        returns.append(r)

    # 2. 用随机游走重构价格
    prices = [base_price]
    for r in returns[1:]:
        prices.append(round(prices[-1] * (1 + r), 2))
    return prices


# ============================================================
# 格兰杰因果检验 + 协整检验数据生成
# ============================================================

def generate_granger_data(n_samples: int = 500):
    """
    生成 VAR(1) 模型数据，Y → X 单向因果关系

    Y_t = 0.5 * Y_{t-1} + ε_t
    X_t = 0.3 * Y_{t-1} + 0.7 * X_{t-1} + η_t

    Y 是 X 的格兰杰原因（Y 的滞后项显著影响 X）
    X 不是 Y 的格兰杰原因

    返回:
        (X, Y) - 两个时间序列
    """
    np.random.seed(42)
    Y = np.zeros(n_samples)
    X = np.zeros(n_samples)

    # 初始值
    Y[0] = np.random.normal(0, 1)
    X[0] = np.random.normal(0, 1)

    for t in range(1, n_samples):
        eps_y = np.random.normal(0, 1)
        eps_x = np.random.normal(0, 1)

        Y[t] = 0.5 * Y[t-1] + eps_y
        X[t] = 0.3 * Y[t-1] + 0.7 * X[t-1] + eps_x

    return X, Y


def generate_cointegration_data(n_samples: int = 500):
    """
    生成协整序列：共同随机游走趋势 + 平稳噪声

    Z_t = Z_{t-1} + ε_t          # 共同随机游走
    A_t = Z_t + η_t              # 平稳噪声
    B_t = 2 * Z_t + ξ_t          # 平稳噪声，系数为 2

    A 和 B 存在协整关系，协整向量约为 (1, -0.5)
    即 B - 2*A 是平稳序列

    返回:
        (A, B) - 两个协整序列
    """
    np.random.seed(42)
    Z = np.zeros(n_samples)
    A = np.zeros(n_samples)
    B = np.zeros(n_samples)

    # 共同趋势
    Z[0] = 100  # 初始值
    for t in range(1, n_samples):
        Z[t] = Z[t-1] + np.random.normal(0, 0.5)

    # 平稳噪声
    for t in range(n_samples):
        A[t] = Z[t] + np.random.normal(0, 1)
        B[t] = 2 * Z[t] + np.random.normal(0, 1)

    return A, B


def generate_granger_cointegration_test_data():
    """
    生成格兰杰因果检验和协整检验的测试数据

    生成 4 个标的：
    - sz.910001: X 序列（被 Y 格兰杰引起）
    - sz.910002: Y 序列（X 的格兰杰原因）
    - sz.910003: 协整序列 A
    - sz.910004: 协整序列 B（与 A 协整，B ≈ 2*A）
    """
    print("\n" + "=" * 80)
    print("生成格兰杰因果检验 + 协整检验测试数据")
    print("=" * 80)

    n_samples = 500
    start_date = datetime(2020, 1, 2)

    # 生成日期序列（跳过周末）
    dates = []
    current_date = start_date
    while len(dates) < n_samples:
        if current_date.weekday() < 5:  # 周一到周五
            dates.append(current_date)
        current_date += timedelta(days=1)

    # 1. 格兰杰因果数据
    print("\n1. 格兰杰因果检验数据 (Y → X)")
    X, Y = generate_granger_data(n_samples)

    symbol_x = "sz.910001"
    symbol_y = "sz.910002"

    hfq_path_x = HFQ_DIR / f"{symbol_x}.csv"
    hfq_path_y = HFQ_DIR / f"{symbol_y}.csv"
    org_path_x = ORG_DIR / f"{symbol_x}.csv"
    org_path_y = ORG_DIR / f"{symbol_y}.csv"

    generate_csv(symbol_x, X, start_date, hfq_path_x, org_path_x)
    generate_csv(symbol_y, Y, start_date, hfq_path_y, org_path_y)

    print(f"  {symbol_x} (X): {hfq_path_x}")
    print(f"  {symbol_y} (Y): {hfq_path_y}")
    print(f"  数据条数: {n_samples}")
    print(f"  预期: Y 是 X 的格兰杰原因")

    # 2. 协整数据
    print("\n2. 协整检验数据 (A 和 B 协整)")
    A, B = generate_cointegration_data(n_samples)

    symbol_a = "sz.910003"
    symbol_b = "sz.910004"

    hfq_path_a = HFQ_DIR / f"{symbol_a}.csv"
    hfq_path_b = HFQ_DIR / f"{symbol_b}.csv"
    org_path_a = ORG_DIR / f"{symbol_a}.csv"
    org_path_b = ORG_DIR / f"{symbol_b}.csv"

    generate_csv(symbol_a, A, start_date, hfq_path_a, org_path_a)
    generate_csv(symbol_b, B, start_date, hfq_path_b, org_path_b)

    print(f"  {symbol_a} (A): {hfq_path_a}")
    print(f"  {symbol_b} (B): {hfq_path_b}")
    print(f"  数据条数: {n_samples}")
    print(f"  预期: A 和 B 存在协整关系，B ≈ 2*A")

    print("\n" + "=" * 80)


# ============================================================
# CSV 数据生成
# ============================================================

def generate_csv(symbol, prices, start_date, hfq_path, org_path, daily_sink=None):
    """
    生成标准 CSV 格式的价格数据
    同时生成后复权（用于指标计算）和原始价格（用于交易撮合）

    格式：datetime,open,close,high,low,volume,amount

    daily_sink: 传入 list 时，逐日追加 {date, close, volume}，供分钟频派生复用，
                保证同一 symbol 的日线与分钟频落在同一组交易日上。

    返回:
        opens: 开盘价序列
    """
    np.random.seed(42)  # 固定种子保证可重复
    opens = []

    # 后复权数据：在后复权目录中，价格与原始数据相同（测试用例不需要复权调整）
    with open(hfq_path, 'w', newline='') as f:
        writer = csv.writer(f)
        writer.writerow(['datetime', 'open', 'close', 'high', 'low', 'volume', 'amount'])

        current_date = start_date
        for i, close in enumerate(prices):
            # 跳过周末
            while current_date.weekday() >= 5:
                current_date += timedelta(days=1)

            # 使用日期字符串格式（服务期望的格式）
            date_str = current_date.strftime("%Y-%m-%d")
            open_price = close * (1 + np.random.normal(0, 0.001))
            opens.append(round(open_price, 2))
            high = max(open_price, close) * (1 + abs(np.random.normal(0, 0.002)))
            low = min(open_price, close) * (1 - abs(np.random.normal(0, 0.002)))
            volume = int(np.random.uniform(1000000, 5000000))
            amount = round(volume * close, 2)

            writer.writerow([date_str, round(open_price, 2), round(close, 2),
                             round(high, 2), round(low, 2), volume, amount])

            if daily_sink is not None:
                daily_sink.append({"date": date_str, "close": round(close, 2),
                                   "volume": volume})

            current_date += timedelta(days=1)

    # 原始价格数据：直接复制后复权数据（测试场景下两者相同）
    import shutil
    shutil.copy2(hfq_path, org_path)

    return opens


def generate_intraday_csv(symbol, daily_rows, freq=INTRADAY_FREQ, seed=42):
    """
    由日线派生分钟频 CSV → stock_hfq/{freq}/{symbol}.csv + stock_org/{freq}/{symbol}.csv

    每日 8 根 30 分钟 bar（BaoStock 同口径，bar 记结束时刻）。约束：
      - 当日最后一根 bar 的 close == 当日日线 close，volume 合计 == 当日日线 volume
        （分钟频聚合成日线后与日线表一致，便于两个频率的用例互相对照）
      - 同一 symbol 的分钟频与日线共用同一组交易日
      - org 与 hfq 内容相同（测试场景不需要复权差异，与日线侧 generate_csv 的处理一致）

    返回: (hfq_path, org_path)
    """
    rng = np.random.default_rng(seed)
    bars_per_day = len(INTRADAY_BAR_TIMES)

    hfq_path = INTRADAY_HFQ_ROOT / freq / f"{symbol}.csv"
    org_path = INTRADAY_ORG_ROOT / freq / f"{symbol}.csv"
    hfq_path.parent.mkdir(parents=True, exist_ok=True)
    org_path.parent.mkdir(parents=True, exist_ok=True)

    prev_close = None
    with open(hfq_path, 'w', newline='') as f:
        writer = csv.writer(f)
        writer.writerow(['datetime', 'open', 'close', 'high', 'low', 'volume', 'amount'])

        for row in daily_rows:
            day_close, day_volume = row["close"], row["volume"]
            # 当日第一根 bar 的开盘价 = 前一日收盘价（首日无前值，用当日收盘价近似）
            start_price = prev_close if prev_close is not None else day_close

            # 8 个收盘价在 start_price → day_close 之间均匀插值并叠加噪声；
            # 末位强制落回 day_close，保证日内聚合与日线一致
            closes = list(np.linspace(start_price, day_close, bars_per_day))
            closes[-1] = day_close
            jitter = rng.normal(0, 0.0015, bars_per_day - 1)
            closes[:-1] = np.maximum(0.01, closes[:-1] * (1 + jitter))

            # 日成交量均分到各 bar，末根吃掉取整余数，合计 == day_volume
            volumes = [day_volume // bars_per_day] * bars_per_day
            volumes[-1] += day_volume - sum(volumes)

            prev_bar_close = start_price
            for k, bar_time in enumerate(INTRADAY_BAR_TIMES):
                open_price = prev_bar_close
                close = float(closes[k])
                high = max(open_price, close) * (1 + abs(rng.normal(0, 0.001)))
                low = min(open_price, close) * (1 - abs(rng.normal(0, 0.001)))
                volume = volumes[k]
                writer.writerow([
                    f"{row['date']} {bar_time}:00",
                    round(open_price, 2), round(close, 2),
                    round(high, 2), round(low, 2), volume,
                    round(volume * close, 2),
                ])
                prev_bar_close = close

            prev_close = day_close

    import shutil
    shutil.copy2(hfq_path, org_path)
    return hfq_path, org_path


# ============================================================
# 预期指标计算（Python 本地）
# ============================================================

def compute_expected_metrics_from_csv(csv_path, initial_capital=500000.0):
    """
    从实际 CSV 文件读取收盘价计算预期指标（与 C++ 使用相同数据）

    参数:
        csv_path: CSV 文件路径
        initial_capital: 初始资金
    """
    with open(csv_path, 'r') as f:
        rows = list(csv.DictReader(f))

    closes = [float(r['close']) for r in rows]
    opens = [float(r['open']) for r in rows]

    # C++ 使用 GetPrimitivePrice 返回收盘价作为订单成交价
    # 整手买入（100股整数倍）

    # C++ 实际时序（从日志反推）：
    # Day 0: stepForward(curIndex: 0→1) → RunGraph → 但订单未生成或被拒绝
    # Day 1: stepForward(curIndex: 1→2) → RunGraph → 生成订单（price=closes[1]）
    # Day 2: stepForward(curIndex: 2→3) → matchOrders（撮合Day 1订单）→ recordDailySnapshot
    # 原因：Day 0 的 RunGraph 可能因 GetPrimitivePrice 返回 0 而未生成有效订单
    buy_price = closes[1]  # Day 1 的收盘价
    shares = int(initial_capital / buy_price / 100) * 100
    # 佣金（与测试策略配置一致）
    commission = shares * buy_price * 0.0003
    cost = shares * buy_price + commission
    remaining = initial_capital - cost

    # 每日总资产 = 剩余资金 + 持仓市值（按收盘价）
    # 与 C++ 一致：Day 0、Day 1 都是现金，Day 2 起才有持仓
    values = [initial_capital, initial_capital]  # Day 0, Day 1 现金
    for i in range(2, len(closes)):
        values.append(remaining + shares * closes[i])

    # 计算收益率
    daily_returns = [(values[i] - values[i-1]) / values[i-1] for i in range(1, len(values))]

    # 总收益率：从第一天持仓到最后一天
    total_return = (values[-1] - values[0]) / values[0]

    # 年化收益率
    n = len(daily_returns)
    annual_return = (1 + total_return) ** (YEAR_DAYS / n) - 1 if total_return > -1 else 0.0

    # 年化波动率
    annual_vol = np.std(daily_returns, ddof=1) * np.sqrt(YEAR_DAYS) if len(daily_returns) > 1 else 0.0

    # 夏普比率
    if annual_vol < 1e-6:
        sharpe = 0.0
    else:
        sharpe = (annual_return - 0.0) / annual_vol

    # 最大回撤
    peak = values[0]
    max_dd = 0.0
    for v in values:
        if v > peak:
            peak = v
        dd = (peak - v) / peak if peak > 0 else 0
        if dd > max_dd:
            max_dd = dd

    # 胜率
    win_rate = sum(1 for r in daily_returns if r > 0) / len(daily_returns) if daily_returns else 0.0

    # 卡玛比率
    calmar = annual_return / max_dd if max_dd > 0 else 0.0

    # R²
    r_squared = compute_r_squared(values)

    # VaR / CVaR（与 C++ compute_var/compute_cvar 一致：损失度量截断到非负）
    # 单边上涨样本的分位数收益为正，表示"最差 5% 仍然盈利"，不是风险
    sorted_returns = sorted(daily_returns)
    var_index = int(0.05 * len(sorted_returns))
    var_95 = max(0.0, -sorted_returns[var_index]) if var_index < len(sorted_returns) else 0.0
    cvar_95 = max(0.0, -sum(sorted_returns[:var_index+1]) / (var_index + 1)) \
        if var_index < len(sorted_returns) else 0.0

    return {
        "total_return": round(total_return, 6),
        "annual_return": round(annual_return, 6),
        "annual_volatility": round(annual_vol, 6),
        "sharpe": round(sharpe, 6),
        "max_drawdown": round(max_dd, 6),
        "win_rate": round(win_rate, 6),
        "calmar": round(calmar, 6),
        "r_squared": round(r_squared, 6),
        "var_95": round(var_95, 6),
        "cvar_95": round(cvar_95, 6),
        "days": n + 1,  # 包括 Day 0
        "daily_returns": [round(r, 6) for r in daily_returns],
    }


def compute_r_squared(values):
    """R² 计算"""
    n = len(values)
    if n < 2:
        return 0.0

    mean_y = sum(values) / n
    mean_x = (n - 1) / 2.0

    sxx = sum((i - mean_x) ** 2 for i in range(n))
    sxy = sum((i - mean_x) * (values[i] - mean_y) for i in range(n))
    sst = sum((v - mean_y) ** 2 for v in values)

    if sxx == 0 or sst == 0:
        return 0.0

    return (sxy * sxy) / (sxx * sst)


# ============================================================
# 策略脚本生成
# ============================================================

def generate_strategy_script(symbol, strategy_id, start_date, end_date, disable_costs=False):
    """
    生成简单的买入持有策略脚本
    """
    commission = 0.0 if disable_costs else 0.0003
    stamp_duty = 0.0 if disable_costs else 0.001
    slippage = 0.0 if disable_costs else 0.0

    return {
        "id": strategy_id,
        "name": f"指标测试_{strategy_id}",
        "version": 1,
        "description": "买入持有策略（用于指标验证）",
        "backtest": {
            "start": start_date.strftime("%Y-%m-%d"),
            "end": end_date.strftime("%Y-%m-%d")
        },
        "nodes": [
            {
                "id": "1",
                "type": "custom",
                "data": {
                    "label": "行情数据",
                    "nodeType": "input",
                    "params": {
                        "source": {"value": "股票", "type": "select"},
                        "code": {"value": [symbol], "type": "text"},
                        "freq": {"value": "1d", "type": "select"},
                        "close": {"value": "close", "type": "text"},
                        "open": {"value": "open", "type": "text"},
                        "high": {"value": "high", "type": "text"},
                        "low": {"value": "low", "type": "text"},
                        "volume": {"value": "volume", "type": "text"}
                    }
                }
            },
            {
                "id": "2",
                "type": "custom",
                "data": {
                    "label": "买入信号",
                    "nodeType": "signal",
                    "params": {
                        "code": {"value": [symbol], "type": "text"},
                        "buy": {"value": "true", "type": "text"},
                        "sell": {"value": "false", "type": "text"}
                    }
                }
            },
            {
                "id": "3",
                "type": "custom",
                "data": {
                    "label": "投资组合",
                    "nodeType": "portfolio",
                    "params": {
                        "positionRatio": {"value": 1.0, "type": "number"}
                    }
                }
            },
            {
                "id": "4",
                "type": "custom",
                "data": {
                    "label": "交易执行",
                    "nodeType": "execution",
                    "params": {
                        "commission": {"value": commission, "type": "number"},
                        "stampDuty": {"value": stamp_duty, "type": "number"},
                        "minFee": {"value": 0, "type": "number"},
                        "slippageModel": {"value": 0, "type": "number"},
                        "slippage": {"value": slippage, "type": "number"},
                        "type": {"value": 1, "type": "select"},
                        "contract": {"value": 0, "type": "select"}
                    }
                }
            }
        ],
        "edges": [
            {"id": "1->2", "source": "1", "target": "2", "sourceHandle": "1", "targetHandle": "2"},
            {"id": "2->3", "source": "2", "target": "3", "sourceHandle": "2", "targetHandle": "3"},
            {"id": "3->4", "source": "3", "target": "4", "sourceHandle": "3", "targetHandle": "4"}
        ]
    }


# ============================================================
# 分红事件数据生成
# ============================================================

DIVIDEND_DIR = SERVICE_DATA_DIR / "dividend"


def generate_dividend_data():
    """为测试标的生成分红事件 CSV，供 FinanceDB 导入"""
    DIVIDEND_DIR.mkdir(parents=True, exist_ok=True)

    # 为 high_volatility 标的 sz.900005 生成一次现金分红
    # 数据期: 2023-01-01 起 60 天 ≈ 到 2023-03-31
    # 除权日设在第 30 个交易日 (约 2023-02-10)
    dividends = [
        {
            "symbol": "sz.900005",
            "announce_date": "2023-02-05",
            "report_year": "2022",
            "ex_dividend_date": "2023-02-10",
            "record_date": "2023-02-09",
            "implement_date": "2023-02-10",
            "bonus_per_10": 0,
            "transfer_per_10": 0,
            "cash_per_10": 3.0,    # 每10股派3元
            "allot_per_10": 0,
            "allot_price": 0,
            "ex_div_price": 0,
            "action_type": 0,
        },
    ]

    csv_path = DIVIDEND_DIR / "sz.900005.csv"
    fieldnames = [
        "symbol", "announce_date", "report_year", "ex_dividend_date",
        "record_date", "implement_date", "bonus_per_10", "transfer_per_10",
        "cash_per_10", "allot_per_10", "allot_price", "ex_div_price", "action_type",
    ]
    with open(csv_path, 'w', newline='', encoding='utf-8') as f:
        writer = csv.DictWriter(f, fieldnames=fieldnames)
        writer.writeheader()
        for row in dividends:
            writer.writerow(row)

    print(f"\n分红数据: {csv_path} ({len(dividends)} 条)")


# ============================================================
# 主流程
# ============================================================

def main():
    test_cases = {
        "up_trend": {
            "name": "单边上涨",
            "symbol": "sz.900001",  # 每个用例独立 symbol，避免 CSV 覆盖
            "generator": generate_up_trend,
            "kwargs": {"days": 60}
        },
        "down_trend": {
            "name": "单边下跌",
            "symbol": "sz.900002",
            "generator": generate_down_trend,
            "kwargs": {"days": 60}
        },
        "rise_fall": {
            "name": "先涨后跌",
            "symbol": "sz.900003",
            "generator": generate_rise_fall,
            "kwargs": {"days": 60}
        },
        "sideways": {
            "name": "横盘震荡",
            "symbol": "sz.900004",
            "generator": generate_sideways,
            "kwargs": {"days": 60}
        },
        "high_volatility": {
            "name": "高波动率",
            "symbol": "sz.900005",
            "generator": generate_high_volatility,
            "kwargs": {"days": 180}
        },
        "steady_trend": {
            "name": "稳定趋势",
            "symbol": "sz.900006",
            "generator": generate_steady_trend,
            "kwargs": {"days": 120}
        },
        "mean_shift": {
            "name": "均值偏移（CUSUM变点检测）",
            "symbol": "sz.900007",
            "generator": generate_mean_shift,
            "kwargs": {"total_days": 200, "shift_point": 100, "base_price": 100.0,
                       "noise_std": 0.001, "shift_size": 0.01}
        }
    }

    all_cases = {}

    for case_id, case_info in test_cases.items():
        symbol = case_info["symbol"]
        print(f"\n生成测试用例: {case_info['name']} ({case_id}) @ {symbol}")

        # 1. 生成价格序列
        prices = case_info["generator"](**case_info["kwargs"])

        # 2. 生成 CSV 数据到服务数据目录
        hfq_path = HFQ_DIR / f"{symbol}.csv"
        org_path = ORG_DIR / f"{symbol}.csv"
        daily_rows = []
        opens = generate_csv(symbol, prices, START_DATE, hfq_path, org_path,
                             daily_sink=daily_rows)
        print(f"  后复权数据: {hfq_path}")
        print(f"  原始数据:   {org_path}")
        print(f"  数据条数:   {len(prices)}")

        # 2b. 由日线派生分钟频数据（与日线同一组交易日，最后一根 bar 的 close
        #     与 volume 合计对齐当日日线）→ stock_hfq|stock_org/{INTRADAY_FREQ}/
        intraday_hfq, intraday_org = generate_intraday_csv(symbol, daily_rows)
        print(f"  分钟频({INTRADAY_FREQ}): {intraday_hfq.name} "
              f"({len(daily_rows) * len(INTRADAY_BAR_TIMES)} bars)")

        # 3. 计算预期指标（从实际 CSV 读取，与 C++ 使用相同数据）
        expected = compute_expected_metrics_from_csv(hfq_path)

        # 4. 生成策略脚本
        end_date = datetime.strptime(daily_rows[-1]["date"], "%Y-%m-%d")
        strategy = generate_strategy_script(
            symbol, f"test_{case_id}", START_DATE, end_date, True
        )

        strategy_path = METRIC_TEST_DIR / f"{case_id}_strategy.json"
        with open(strategy_path, 'w') as f:
            json.dump(strategy, f, indent=2)
        print(f"  策略脚本: {strategy_path}")

        # 5. 保存预期指标
        case_data = {
            "name": case_info["name"],
            "symbol": symbol,
            "days": len(prices),
            "expected": expected,
            "strategy_file": str(strategy_path),
            "data_file": str(hfq_path)  # 后复权数据路径
        }
        all_cases[case_id] = case_data

    # 6. 生成 symbol_market.csv（保留原有数据，追加测试 symbol）
    market_csv_path = SERVICE_DATA_DIR / "symbol_market.csv"
    market_backup_path = SERVICE_DATA_DIR / "symbol_market.csv.backup"
    
    # 读取现有数据（如果有）
    existing_rows = []
    existing_symbols = set()
    # 沿用原文件的表头：run_task.py 写出的列是 代码/交易所/name/market，
    # 写死 ['代码','交易所','name'] 会让 DictWriter 抛 ValueError
    market_fields = ['代码', '交易所', 'name']
    if market_csv_path.exists():
        import shutil
        shutil.copy2(market_csv_path, market_backup_path)
        with open(market_csv_path, 'r', newline='', encoding='utf-8') as f:
            reader = csv.DictReader(f)
            market_fields = reader.fieldnames or market_fields
            for row in reader:
                existing_rows.append(row)
                existing_symbols.add(row.get('代码', ''))

    # 追加新的测试 symbol（去重）
    new_rows = []
    for case_id, case_info in test_cases.items():
        symbol = case_info["symbol"]
        parts = symbol.split('.')
        exchange = parts[0].upper()
        code_num = parts[1]
        if code_num not in existing_symbols:
            new_rows.append({'代码': code_num, '交易所': exchange, 'name': case_info["name"]})

    if new_rows:
        # 先写临时文件再替换：直接 open('w') 会先截断原文件，
        # 中途抛异常就把全 A 股列表弄丢了
        tmp_path = market_csv_path.with_suffix('.csv.tmp')
        with open(tmp_path, 'w', newline='', encoding='utf-8') as f:
            writer = csv.DictWriter(f, fieldnames=market_fields)
            writer.writeheader()
            for row in existing_rows + new_rows:
                writer.writerow({k: row.get(k, '') for k in market_fields})
        import os
        os.replace(tmp_path, market_csv_path)
        print(f"\n  市场数据: {market_csv_path} (新增 {len(new_rows)} 个测试 symbol)")
    else:
        print(f"\n  市场数据: {market_csv_path} (已存在，无需追加)")

    # 7. 生成测试用例汇总文件
    summary_path = METRIC_TEST_DIR / "test_cases_summary.json"
    with open(summary_path, 'w') as f:
        json.dump(all_cases, f, indent=2, ensure_ascii=False)
    print(f"\n测试用例汇总: {summary_path}")

    # 8. 打印预期指标对比表
    print("\n" + "=" * 80)
    print("预期指标汇总表")
    print("=" * 80)
    print(f"{'用例':<12} {'总收益':>8} {'年化':>8} {'夏普':>8} {'回撤':>8} {'胜率':>8} {'卡玛':>8}")
    print("-" * 80)

    for case_id, case_data in all_cases.items():
        exp = case_data["expected"]
        print(f"{case_data['name']:<12} "
              f"{exp['total_return']:>8.4f} "
              f"{exp['annual_return']:>8.4f} "
              f"{exp['sharpe']:>8.4f} "
              f"{exp['max_drawdown']:>8.4f} "
              f"{exp['win_rate']:>8.4f} "
              f"{exp['calmar']:>8.4f}")

    print("=" * 80)
    print(f"\n生成完成！共 {len(all_cases)} 个测试用例")
    print(f"服务数据目录: {SERVICE_DATA_DIR}")
    print(f"策略脚本目录:   {METRIC_TEST_DIR}")

    # 9. 生成格兰杰因果检验 + 协整检验测试数据
    generate_granger_cointegration_test_data()

    # 10. 生成分红事件数据
    generate_dividend_data()


# ============================================================
# XGBoost 交叉验证测试数据生成
# ============================================================

def generate_xgb_matrix_csv(path, n_days=400, n_symbols=3, seed=42):
    """
    生成 XGBoost matrix 模式测试数据（多标的 × 多日期）

    每个标的包含：
    - f1: 过去 1 日收益（滞后特征）
    - f2: 10 日滚动均值（滞后特征）
    - f3: 20 日滚动标准差（滞后特征）
    - quote.close: 收盘价（用于计算标签）

    参数:
        path: CSV 文件路径
        n_days: 交易天数（默认 400）
        n_symbols: 标的数量（默认 3）
        seed: 随机种子（默认 42）

    返回:
        str: CSV 文件路径
    """
    import pandas as pd
    rng = np.random.default_rng(seed)
    dates = pd.date_range("2020-01-01", periods=n_days, freq="D")
    data = {"date": dates}

    for i in range(n_symbols):
        sym = f"sh.60000{i}."
        ret = rng.normal(0, 0.02, n_days)
        close = 100 * np.exp(np.cumsum(ret))
        f1 = np.r_[0, ret[:-1]]
        f2 = pd.Series(f1).rolling(10, min_periods=3).mean().fillna(0).to_numpy()
        f3 = pd.Series(f1).rolling(20, min_periods=5).std().fillna(0).to_numpy()
        data[sym + "f1"] = f1
        data[sym + "f2"] = f2
        data[sym + "f3"] = f3
        data[sym + "quote.close"] = close

    df = pd.DataFrame(data)
    df.to_csv(path, index=False)
    return str(path)


def generate_xgb_vector_csv(path, n_days=400, seed=42):
    """
    生成 XGBoost vector 模式测试数据（单标的）

    包含：
    - f1: 过去 1 日收益（滞后特征）
    - f2: 10 日滚动均值（滞后特征）
    - f3: 20 日滚动标准差（滞后特征）
    - close: 收盘价（用于计算标签）

    参数:
        path: CSV 文件路径
        n_days: 交易天数（默认 400）
        seed: 随机种子（默认 42）

    返回:
        str: CSV 文件路径
    """
    import pandas as pd
    rng = np.random.default_rng(seed)
    dates = pd.date_range("2020-01-01", periods=n_days, freq="D")
    ret = rng.normal(0, 0.02, n_days)
    close = 100 * np.exp(np.cumsum(ret))
    f1 = np.r_[0, ret[:-1]]
    f2 = pd.Series(f1).rolling(10, min_periods=3).mean().fillna(0).to_numpy()
    f3 = pd.Series(f1).rolling(20, min_periods=5).std().fillna(0).to_numpy()

    df = pd.DataFrame({
        "date": dates,
        "f1": f1,
        "f2": f2,
        "f3": f3,
        "close": close,
    })
    df.to_csv(path, index=False)
    return str(path)


def generate_screen_feature_cache(path, n_days=320, n_symbols=20, seed=42):
    """生成 feature_screen 门禁测试用的特征缓存宽表。

    列名约定与 C++ /v0/ml action=collect 一致：``date`` + ``<symbol>.<feature>``，
    且每个标的都有 ``<symbol>.close``。

    三个特征族的预期结论（tools/test/test_feature_screen.py 的 API 测试依赖）：

      sig   —— AR(1) φ=0.97，且未来收益由它驱动
               → IC 高、应进 A 档；滞后判定 persistent
      fast  —— iid，只驱动次日收益（不在 5 日前瞻窗口的起点之后重复出现）
               → 有 IC；滞后判定 decaying
      noise —— 与收益无关 → 不应入选

    收益构造保证因果性：``r[t] = 0.002*sig[t-1] + 0.01*fast[t-1] + ε``。
    只有 sig[t-1] / fast[t-1] 参与 r[t]，不会用到 t 之后的信息。

    返回 dict（不是 str）：测试需要日期切分点和预期特征名。
    """
    import pandas as pd

    rng = np.random.default_rng(seed)
    dates = pd.date_range("2023-01-02", periods=n_days, freq="B")
    data = {"date": dates}
    symbols = []

    for i in range(n_symbols):
        sym = f"sh.{600000 + i:06d}"
        symbols.append(sym)

        sig = np.zeros(n_days)
        for t in range(1, n_days):
            sig[t] = 0.97 * sig[t - 1] + rng.normal()

        fast = rng.normal(size=n_days)
        noise = rng.normal(size=n_days)
        eps = rng.normal(scale=0.01, size=n_days)

        ret = np.zeros(n_days)
        ret[1:] = 0.002 * sig[:-1] + 0.01 * fast[:-1] + eps[1:]
        close = 100.0 * np.exp(np.cumsum(ret))

        data[f"{sym}.close"] = close
        data[f"{sym}.sig"] = sig
        data[f"{sym}.fast"] = fast
        data[f"{sym}.noise"] = noise

    pd.DataFrame(data).to_csv(path, index=False)

    # DEV/TEST 切分：留最后 80 天做 TEST，显式传给 API 避免 80/20 回退
    return {
        "path": str(path),
        "symbols": symbols,
        "features": ["sig", "fast", "noise"],
        "dev_end": str(dates[-81].date()),
        "test_start": str(dates[-80].date()),
        "date_start": str(dates[0].date()),
        "date_end": str(dates[-1].date()),
    }


def generate_screen_ohlcv(path, cache_path, seed=43):
    """基于特征缓存的 close 生成配套 OHLCV 宽表（--entry next_open 用）。

    列名 ``<symbol>.open/.high/.low/.close/.volume/.amount/.turnover_rate``，与
    feature_screen.load_ohlcv 的宽表格式一致。开盘价取前一日收盘附近加微小
    跳空，保证涨跌停掩码不会把样本全部过滤掉。
    """
    import pandas as pd

    df = pd.read_csv(cache_path, parse_dates=["date"])
    rng = np.random.default_rng(seed)
    out = {"date": df["date"]}

    for col in [c for c in df.columns if str(c).endswith(".close")]:
        col = str(col)
        sym = col[:-len(".close")]
        close = df[col].to_numpy(dtype=float)

        op = np.r_[close[0], close[:-1]] * (
            1.0 + rng.normal(scale=0.002, size=len(close)))
        high = np.maximum(op, close) * (
            1.0 + np.abs(rng.normal(scale=0.003, size=len(close))))
        low = np.minimum(op, close) * (
            1.0 - np.abs(rng.normal(scale=0.003, size=len(close))))
        volume = rng.uniform(1e5, 1e6, size=len(close))
        amount = volume * close
        turnover_rate = rng.uniform(0.5, 5.0, size=len(close))

        out[f"{sym}.open"] = op
        out[f"{sym}.high"] = high
        out[f"{sym}.low"] = low
        out[f"{sym}.close"] = close
        out[f"{sym}.volume"] = volume
        out[f"{sym}.amount"] = amount
        out[f"{sym}.turnover_rate"] = turnover_rate

    pd.DataFrame(out).to_csv(path, index=False)
    return str(path)


if __name__ == "__main__":
    main()
