"""
使用 BaoStock 下载 ETF/股票 分钟级/日线历史数据

数据源: BaoStock (http://baostock.com)
优点: 免费、稳定、官方数据源、不易被封
限制: 不支持 1m（BaoStock 无此频率），日线数据完整
      支持频率: 5m, 15m, 30m, 60m, daily
      分钟线可回溯数年（实测 30m 至少 5 年，2021-10 ~ 2026-10 共 9696 根）

用法:
  # 日线数据（完整历史）
  python download_quote_bs.py 510300.SH build/data --freq daily

  # 30分钟数据（默认回溯 5 年）
  python download_quote_bs.py 510300.SH build/data --freq 30m

  # 多只标的
  python download_quote_bs.py "510300.SH,159919.SZ" build/data --freq 5m

  # 指定日期范围
  python download_quote_bs.py 510300.SH build/data --freq 5m --start 2024-01-01 --end 2024-12-31
"""
import argparse
import os
import socket
import sys
import time
import zlib
from datetime import datetime, timedelta
from pathlib import Path

try:
    import baostock as bs
    import pandas as pd
except ImportError:
    print("错误: 请先安装 baostock 和 pandas:")
    print("  pip install baostock pandas")
    sys.exit(1)

import baostock.common.contants as bs_cons
import baostock.common.context as bs_context
import baostock.util.socketutil as bs_sock


# baostock 的 socket 默认无超时，服务端漏回完整报文时 recv 会永久阻塞。
# 超时后抛 socket.timeout，脚本以非零码退出，由调用方按下载失败处理。
socket.setdefaulttimeout(int(os.environ.get("BAOSTOCK_TIMEOUT", "45")))

# 单次请求的墙钟上限（秒）
DEADLINE_SEC = float(os.environ.get("BAOSTOCK_DEADLINE", "60"))

# 单次响应累计上限（字节）
MAX_RECV_BYTES = int(os.environ.get("BAOSTOCK_MAX_RECV", str(64 * 1024 * 1024)))

# baostock 的报文结束符
BS_END = b"<![CDATA[]]>\n"

# 连接是否已判为坏。为 True 时，下一次请求前重建连接
_bs_dirty = False


class BsTimeout(Exception):
    """请求超过墙钟 deadline"""


class BsProtocolError(Exception):
    """响应格式异常（空响应 / 超长 / 连接已断）"""


def _bs_recv_with_deadline(sock_obj, deadline):
    """按结束符收报文，带墙钟 deadline。"""
    receive = b""
    while True:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise BsTimeout("baostock 响应超时")
        # 每次 recv 前把 socket 超时压到剩余时间内：
        # 服务端完全静默时靠它返回，慢速滴字节时靠墙钟 deadline 兜底
        sock_obj.settimeout(min(remaining, 5.0))
        try:
            chunk = sock_obj.recv(8192)
        except socket.timeout:
            continue
        if not chunk:
            raise BsProtocolError("baostock 连接已被服务端关闭")
        receive += chunk
        if len(receive) > MAX_RECV_BYTES:
            raise BsProtocolError(
                "baostock 响应超过 {} 字节上限".format(MAX_RECV_BYTES))
        if receive[-len(BS_END):] == BS_END:
            return receive


def _bs_send_msg(msg):
    """替代 baostock 的 send_msg：套墙钟 deadline，空响应/超长立即报错。

    坏连接会被标记下来，下一次请求前重建连接。
    """
    global _bs_dirty

    sock_obj = getattr(bs_context, "default_socket", None)
    if sock_obj is None:
        raise BsProtocolError("baostock 未登录")

    deadline = time.monotonic() + DEADLINE_SEC

    try:
        sock_obj.send((msg + "\n").encode("utf-8"))
        receive = _bs_recv_with_deadline(sock_obj, deadline)

        head_bytes = receive[0:bs_cons.MESSAGE_HEADER_LENGTH]
        head_str = bytes.decode(head_bytes)
        head_arr = head_str.split(bs_cons.MESSAGE_SPLIT)
        if head_arr[1] in bs_cons.COMPRESSED_MESSAGE_TYPE_TUPLE:
            head_inner_length = int(head_arr[2])
            body_str = bytes.decode(zlib.decompress(
                receive[bs_cons.MESSAGE_HEADER_LENGTH:
                        bs_cons.MESSAGE_HEADER_LENGTH + head_inner_length]))
            return head_str + body_str
        return bytes.decode(receive)
    except (BsTimeout, BsProtocolError):
        _bs_dirty = True
        raise
    except Exception as ex:
        _bs_dirty = True
        raise BsProtocolError("baostock 请求失败: {}".format(ex))


def _bs_ensure_connection():
    """连接缺失或已判为坏时重新 login 建新连接。"""
    global _bs_dirty

    sock_obj = getattr(bs_context, "default_socket", None)
    if sock_obj is not None and not _bs_dirty:
        return

    if sock_obj is not None:
        try:
            sock_obj.close()
        except OSError:
            pass
        bs_context.default_socket = None

    lg = bs.login()
    if lg.error_code != '0':
        _bs_dirty = True
        raise BsProtocolError("baostock 重新登录失败: {}".format(lg.error_msg))
    _bs_dirty = False


def _bs_guarded_call(fn, *args, **kwargs):
    """执行一次 baostock 调用；连接坏掉时先重建连接再重试一次。

    只在坏连接时重连，好连接继续复用。
    """
    global _bs_dirty

    try:
        _bs_ensure_connection()
        return fn(*args, **kwargs)
    except (BsTimeout, BsProtocolError):
        _bs_dirty = True
        _bs_ensure_connection()
        return fn(*args, **kwargs)


# 接管 baostock 的收发
bs_sock.send_msg = _bs_send_msg

# 输出被服务端捕获时（管道）只用 ASCII：服务端把 stdout 按字节截断写日志，
# 截在多字节字符中间会产出非法 UTF-8。终端里直接跑时保留原编码。
if sys.platform == "win32" and not sys.stdout.isatty():
    sys.stdout.reconfigure(encoding="ascii", errors="replace")


# ============================================================
# 代码格式转换
# ============================================================

def convert_to_baostock_code(symbol: str) -> str:
    """
    将多种格式转为 baostock 格式 (sh.510300 / sz.159919)

    支持输入:
      "510300.SH" -> "sh.510300"
      "sh.510300" -> "sh.510300"
      "510300"    -> "sh.510300" (按前缀推断)
      "159919.SZ" -> "sz.159919"
    """
    sym = symbol.strip().upper()

    # 510300.SH / 159919.SZ 格式
    if "." in sym:
        parts = sym.split(".")
        code = parts[0]
        market = parts[1]
        if market in ("SH", "SSE"):
            return f"sh.{code}"
        elif market in ("SZ", "SZSE"):
            return f"sz.{code}"
        return f"{market.lower()}.{code}"

    # 纯数字代码
    code = sym
    if code.startswith(("51", "56", "58")):
        return f"sh.{code}"
    elif code.startswith(("15", "16")):
        return f"sz.{code}"
    else:
        return f"sh.{code}"


def to_code_exchange(symbol: str) -> str:
    """
    将 BaoStock 格式或大写交易所格式转为 CODE.EXCHANGE 格式
    如 "sh.510300" -> "510300.SH"，"sz.159919" -> "159919.SZ"
    如果已经是 CODE.EXCHANGE 格式则直接返回
    """
    sym = symbol.strip()
    if "." not in sym:
        return sym  # 纯代码，原样返回

    parts = sym.split(".")
    if len(parts) != 2:
        return sym

    left, right = parts[0], parts[1].upper()

    # 如果左边是数字，右边是交易所 -> 已经是 CODE.EXCHANGE 格式
    if left.isdigit():
        return sym.upper() if right in ("SH", "SZ", "SSE", "SZSE", "BJ") else sym

    # BaoStock 格式: sh.510300 -> 510300.SH
    exchange_map = {"sh": "SH", "sse": "SH", "sz": "SZ", "szse": "SZ", "bj": "BJ"}
    exchange = exchange_map.get(left.lower(), right)
    return f"{right}.{exchange}"


# ============================================================
# 频率映射
# ============================================================

FREQ_MAP = {
    "daily": "d",
    # BaoStock 无 1m 频率
    "5m": "5",
    "15m": "15",
    "30m": "30",
    "60m": "60",
}

# 分钟线可用的指标字段（不含 turn/tradestatus/pctChg/isST —— 这些是日线专属，
# 分钟线传入会被服务端拒绝: "30分钟线指标参数传入错误:turn"）
DAILY_FIELDS = "date,open,high,low,close,volume,amount,turn"
MINUTE_FIELDS = "date,time,code,open,high,low,close,volume,amount"

# 未指定 --start 时，分钟线默认回溯年数（BaoStock 分钟线实际可回溯数年，
# 30m 实测 2021-10 ~ 2026-10 共 9696 根，不是「最近 3 个月」）
MINUTE_LOOKBACK_YEARS = 5
DAILY_DEFAULT_START = "2010-01-01"


# ============================================================
# 分页取数
# ============================================================

def fetch_all_pages(rs) -> pd.DataFrame:
    """
    逐页取全量数据，返回 DataFrame（失败返回空表）

    不能用 rs.get_data()：它内部用 DataFrame.append() 拼接分页结果，该 API 在
    pandas 2.0 已被移除 → 只要结果超过一页（BAOSTOCK_PER_PAGE_COUNT = 500 行）
    就抛 AttributeError: 'DataFrame' object has no attribute 'append'。
    日线长历史和全部分钟线数据都会跨页，必须自行翻页。
    """
    if rs is None or rs.error_code != '0':
        return pd.DataFrame()

    rows = []
    while rs.next():
        row = rs.get_row_data()
        if row:
            rows.append(row)

    if not rows:
        return pd.DataFrame()
    return pd.DataFrame(rows, columns=rs.fields)


# ============================================================
# 数据下载
# ============================================================

def download_etf_data(
    symbol: str,
    freq: str = "daily",
    start_date: str = None,
    end_date: str = None,
    adjust: str = "3",
) -> pd.DataFrame:
    """
    使用 BaoStock 下载 ETF 数据

    Args:
        symbol: baostock 格式代码 (如 "sh.510300")
        freq: 频率 daily/5m/15m/30m/60m
        start_date: 开始日期 YYYY-MM-DD
        end_date: 结束日期
        adjust: 1=后复权 2=前复权 3=不复权

    Returns:
        DataFrame
    """
    frequency = FREQ_MAP.get(freq, "d")

    if not start_date:
        if frequency == "d":
            start_date = DAILY_DEFAULT_START
        else:
            start_date = (datetime.now() - timedelta(days=365 * MINUTE_LOOKBACK_YEARS)).strftime("%Y-%m-%d")

    if not end_date:
        end_date = datetime.now().strftime("%Y-%m-%d")

    # 字段：分钟线没有 turn（换手率），只有 amount
    if frequency == "d":
        fields = DAILY_FIELDS
    else:
        fields = MINUTE_FIELDS

    def _query_all_pages():
        rs = bs.query_history_k_data_plus(
            symbol,
            fields,
            start_date=start_date,
            end_date=end_date,
            frequency=frequency,
            adjustflag=adjust,
        )
        if rs.error_code != '0':
            print(f"  [{symbol}] 查询失败: {rs.error_msg}")
            return pd.DataFrame()
        return fetch_all_pages(rs)

    try:
        df = _bs_guarded_call(_query_all_pages)

        if df.empty:
            print(f"  [{symbol}] 无数据 ({freq}, {start_date} ~ {end_date})")
            return pd.DataFrame()

        return df

    except Exception as e:
        print(f"  [{symbol}] 下载异常: {e}")
        return pd.DataFrame()


# ============================================================
# 数据标准化
# ============================================================

def normalize_columns(df: pd.DataFrame, freq: str) -> pd.DataFrame:
    """标准化列名，合并 date + time -> datetime"""
    if df.empty:
        return df

    col_map = {
        'date': 'datetime',
        'time': '_time',
        'open': 'open',
        'high': 'high',
        'low': 'low',
        'close': 'close',
        'volume': 'volume',
        'amount': 'amount',          # 成交额(元)
        'turn': 'turnover_rate',     # 换手率(%)，仅日线
    }
    df = df.rename(columns=col_map)

    # 分钟数据: 合并 date + time
    if freq != "daily" and '_time' in df.columns:
        # BaoStock time 格式: YYYYMMDDHHMMSS000（bar 结束时刻）
        # 取 HH:MM 与 date 的 YYYYMMDD 拼接成 datetime
        day = df['datetime'].astype(str).str.slice(0, 10).str.replace('-', '', regex=False)
        t = df['_time'].astype(str).str.strip()
        hhmm = t.str.slice(8, 12)
        hhmm = hhmm.where(t.str.len() >= 12, '0000')
        df['datetime'] = day + ' ' + hhmm.str.slice(0, 2) + ':' + hhmm.str.slice(2, 4) + ':00'
        df = df.drop(columns=['_time'])

    df['datetime'] = pd.to_datetime(df['datetime'])

    required = ['datetime', 'open', 'high', 'low', 'close', 'volume', 'amount']
    if freq == "daily":
        required.append('turnover_rate')
    for col in required:
        if col not in df.columns:
            return pd.DataFrame()

    df = df[required].copy()
    df = df.sort_values('datetime').reset_index(drop=True)

    for col in required:
        if col == 'datetime':
            continue
        df[col] = pd.to_numeric(df[col], errors='coerce')

    return df


# ============================================================
# CSV 输出
# ============================================================

def save_csv(df: pd.DataFrame, filepath: str, use_timestamp: bool = False):
    """
    保存 CSV

    use_timestamp=False: Python 格式 (YYYY-MM-DD HH:MM:SS)
    use_timestamp=True:  C++ 格式 (Unix 时间戳)
    """
    if df is None or df.empty:
        return False

    os.makedirs(os.path.dirname(filepath), exist_ok=True)

    has_turnover_rate = 'turnover_rate' in df.columns

    if use_timestamp:
        # C++ 格式: datetime 为 Unix 时间戳
        lines = []
        for _, row in df.iterrows():
            ts = int(pd.Timestamp(row['datetime']).timestamp())
            line = (
                f"{ts},{row['open']:.4f},{row['close']:.4f},"
                f"{row['high']:.4f},{row['low']:.4f},{int(row['volume'])},"
                f"{row['amount']:.4f}"
            )
            if has_turnover_rate:
                line += f",{row['turnover_rate']:.4f}"
            lines.append(line)
        header = "datetime,open,close,high,low,volume,amount"
        if has_turnover_rate:
            header += ",turnover_rate"
        csv_content = header + "\n" + "\n".join(lines)
        with open(filepath, "w", encoding="utf-8") as f:
            f.write(csv_content)
    else:
        # Python 格式: 标准 datetime 列；日线 8 列（含换手率），分钟线 7 列
        out_cols = ['datetime', 'open', 'close', 'high', 'low', 'volume', 'amount']
        if has_turnover_rate:
            out_cols.append('turnover_rate')
        df[out_cols].to_csv(filepath, index=False)

    label = "C++" if use_timestamp else "Python"
    print(f"  [OK] {label} 格式: {filepath} ({len(df)} 条)")
    return True


# ============================================================
# 单只标的下载
# ============================================================

def download_single_data(symbol, data_dir, freq, start_date, end_date, asset_type="etf",
                         adjust="both"):
    """下载后复权 + 不复权数据

    不复权(org)是原始价，是下游导入 close 列的唯一来源，必须拿到。
    只有后复权、没有不复权时，导入层曾把后复权价当成原始价写进 close，
    原始价被放大成累计复权因子倍（27.45 → 429.40，×15.64），
    污染所有滚动窗口特征。因此这里缺 org 就删掉 hfq 并返回失败。
    """
    bs_code = convert_to_baostock_code(symbol)
    print(f"\n[{bs_code}] 下载 {freq}...")

    written = {}  # subdir -> 文件路径

    # adjust="both" 下载两套；"1"/"3" 只下载其中一套，查询次数减半
    plan = [
        ("1", f"{asset_type}_hfq", "后复权"),
        ("3", f"{asset_type}_org", "不复权"),
    ]
    if adjust == "1":
        plan = plan[:1]
    elif adjust == "3":
        plan = plan[1:]

    for adjust_flag, subdir, label in plan:
        df = download_etf_data(
            symbol=bs_code, freq=freq,
            start_date=start_date, end_date=end_date,
            adjust=adjust_flag,
        )

        if df.empty:
            print(f"  [{bs_code}] {label} 无数据")
            continue

        df = normalize_columns(df, freq)
        if df.empty:
            continue

        out_dir = os.path.join(data_dir, subdir, freq)
        os.makedirs(out_dir, exist_ok=True)

        # 文件名统一使用 CODE.EXCHANGE.csv 格式（如 510300.SH.csv / 000001.SZ.csv）
        # 注意：使用 bs_code（已转为 sh.510300 格式）保证一致性，避免输入格式不统一
        csv_name = to_code_exchange(bs_code)
        filename = f"{csv_name}.csv"

        # 只保存 Python 格式 (YYYY-MM-DD HH:MM:SS)
        path = os.path.join(out_dir, filename)
        save_csv(df, path, use_timestamp=False)
        written[subdir] = path

        time.sleep(0.5)

    org_subdir = f"{asset_type}_org"
    if adjust == "both" and org_subdir not in written:
        # 没有不复权数据 = 没有原始价。删掉后复权残留，
        # 绝不让导入层把它当成原始价。
        for path in written.values():
            try:
                os.remove(path)
            except OSError:
                pass
        print(f"  [{bs_code}] 缺不复权数据，已丢弃后复权残留，导入层将跳过该标的")
        return False

    return True


# ============================================================
# 主流程
# ============================================================

def main():
    parser = argparse.ArgumentParser(
        description="使用 BaoStock 下载 ETF 历史数据",
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument("symbols", nargs="?", default="510300.SH")
    parser.add_argument("data_dir", nargs="?", default="build/data")
    parser.add_argument("--freq", default="5m",
                        choices=list(FREQ_MAP.keys()),
                        help="BaoStock 不支持 1m 数据")
    parser.add_argument("--start", default=None, help="开始日期 YYYY-MM-DD")
    parser.add_argument("--end", default=None, help="结束日期 YYYY-MM-DD")
    parser.add_argument("--asset-type", default="etf", choices=["etf", "stock"],
                        help="资产类型: etf / stock")
    parser.add_argument("--adjust", default="both", choices=["both", "1", "3"],
                        help="复权: both=后复权+不复权(默认) / 1=仅后复权 / 3=仅不复权")

    args = parser.parse_args()
    symbols = [s.strip() for s in args.symbols.split(",") if s.strip()]
    asset_label = "ETF" if args.asset_type == "etf" else "Stock"

    print("=" * 60)
    print(f"{asset_label} 历史数据下载 (BaoStock)")
    print("=" * 60)
    print(f"标的: {', '.join(symbols)}")
    print(f"频率: {args.freq}")
    print(f"目录: {args.data_dir}")
    if args.start: print(f"开始: {args.start}")
    if args.end:   print(f"结束: {args.end}")
    print("=" * 60)

    # 登录
    print("\n登录 BaoStock...")
    try:
        lg = bs.login()
    except (BsTimeout, BsProtocolError) as e:
        print(f"登录失败: {e}")
        sys.exit(2)
    if lg.error_code != '0':
        print(f"登录失败: {lg.error_msg}")
        sys.exit(2)
    print("登录成功")

    try:
        succeeded = []
        for sym in symbols:
            if download_single_data(
                sym, args.data_dir, args.freq, args.start, args.end, args.asset_type,
                adjust=args.adjust,
            ):
                succeeded.append(sym)
            if len(symbols) > 1:
                time.sleep(1)

        ok_count = len(succeeded)
        print(f"\n完成: {ok_count}/{len(symbols)} 成功")
        if args.freq != "daily" and not args.start:
            print(f"[INFO] 分钟数据默认回溯 {MINUTE_LOOKBACK_YEARS} 年（可用 --start 指定更早）")

        # 失败必须以非零退出码告诉调用方：C++ 侧据此判定"下载失败"，
        # 否则残留 CSV / 半份数据会被当成正常结果继续走导入与复权重算。
        if ok_count < len(symbols):
            failed = [s for s in symbols if s not in succeeded]
            print(f"[ERROR] {len(failed)} 个标的下载失败: {', '.join(failed)}")
            sys.exit(2)

    finally:
        # 登出走的是同一套收发，断连时不该盖掉真正的错误
        try:
            bs.logout()
        except Exception:
            pass


if __name__ == "__main__":
    main()
