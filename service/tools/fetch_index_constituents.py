#!/usr/bin/env python3
"""
指数成份股标的抓取脚本（akshare）

用途:
  把指数成份股名单落成一份「标的代码表」，标的统一用 CODE.EXCHANGE 格式
  （如 600000.SH），与本项目外部符号约定一致（见 service/src/Util/data.cpp
  的 600000.SH -> sh.600000 归一化、以及 SystemicCorrelation 的
  data/stock_hfq/daily/{symbol}.csv 载入契约）。

数据来源（akshare，文档见 https://akshare.akfamily.xyz/data/index/index.html）:
  - index_stock_cons_csindex(symbol)        中证指数官网快照：成分券代码/名称/交易所/快照日期
  - index_stock_cons(symbol)                乐咕/同花顺快照：品种代码/品种名称/纳入日期
  - index_stock_cons_weight_csindex(symbol) 中证指数官网权重（含权重与权重日期）

  三个接口相互独立，所以用前两个交叉校验代码集合；不一致时只告警、不改数据，
  以免把上游某次接口抖动静默写进名单。

输出:
  1) <out-dir>/index_cons_{index}_constituents.csv
       symbol,code,exchange,name,board,in_date,weight
       symbol  = 600000.SH（外部符号格式，标的代码表主键）
       code    = 600000
       exchange= SH
       name    = 浦发银行
       board   = 沪主板 / 科创板 / B股
       in_date = 纳入日期（接口给得到时）
       weight  = 权重百分比（接口给得到时）
  2) <out-dir>/index_cons_{index}_symbols.txt
       单行逗号分隔的 symbol 列表，纯文本。
       格式对齐 download_quote_bs.py 的 symbols 位置参数（逗号分隔），
       可直接 cat 进命令行喂给下载器。

stdout 最后打印一行 JSON manifest，服务端或调度据此判断成败:
  {"ok": true, "index": "000001", "rows": 2239, "files": {...}, "sources": [...]}

退出码:
  0 = 成功
  2 = 参数错误
  3 = 全部数据源抓取失败
  4 = 部分数据源抓取失败（主源成功，交叉校验用的副源失败）
  5 = 运行环境缺失（akshare / pandas 未安装）
"""
import argparse
import json
import os
import sys

EXIT_OK = 0
EXIT_ARG = 2
EXIT_ALL_FAILED = 3
EXIT_PARTIAL = 4
EXIT_NO_ENV = 5


def log(msg):
    print(msg, flush=True)


# ── 板块归类 ───────────────────────────────────────────────────────────
def classify_board(code):
    """按代码前缀归类板块。上证指数里 900xxx 是 B 股，其余都是 A 股。"""
    if code.startswith("900"):
        return "B股"
    if code.startswith(("688", "689")):
        return "科创板"
    return "沪主板"


def to_symbol(code, exchange="SH"):
    """600000 -> 600000.SH。code 统一补齐到 6 位，避免上游返回 int 时丢前导零。"""
    code = str(code).strip().zfill(6)
    return f"{code}.{exchange.upper()}"


def dedup_by_code(df, source):
    """按 code 去重（保留首次出现）。

    必须做: index_stock_cons 会把少数代码重复返回（实测 2239 行里只有 2228 个
    不重复代码），后续 merge(on="code") 会按重复行扇出，把 2239 变成 2250 行，
    输出表里同一个 symbol 出现两次。
    """
    n = len(df)
    df = df.drop_duplicates(subset=["code"], keep="first").reset_index(drop=True)
    if n != len(df):
        log(f"[warn] {source} 内部有重复代码，已去重: {n} 行 -> {len(df)} 行")
    return df


# ── 各数据源 ───────────────────────────────────────────────────────────
def fetch_csindex(ak, index):
    """中证指数官网快照：代码/名称/交易所/快照日期。"""
    df = ak.index_stock_cons_csindex(symbol=index)
    if df is None or df.empty:
        raise RuntimeError("index_stock_cons_csindex 返回空")
    df = df.copy()
    df["code"] = df["成分券代码"].astype(str).str.zfill(6)
    df["name"] = df["成分券名称"].astype(str).str.strip()
    # 交易所列是中文全称；上证指数全是沪市，缺列或出现别的交易所时兜底标注
    df["exchange"] = "SH"
    if "交易所" in df.columns:
        ex = df["交易所"].astype(str)
        df.loc[ex.str.contains("深圳"), "exchange"] = "SZ"
        df.loc[ex.str.contains("北京"), "exchange"] = "BJ"
    df["snapshot_date"] = str(df["日期"].iloc[0]) if "日期" in df.columns else ""
    return df[["code", "name", "exchange", "snapshot_date"]]


def fetch_cons(ak, index):
    """乐咕/同花顺快照：代码/名称/纳入日期。"""
    df = ak.index_stock_cons(symbol=index)
    if df is None or df.empty:
        raise RuntimeError("index_stock_cons 返回空")
    df = df.copy()
    df["code"] = df["品种代码"].astype(str).str.zfill(6)
    df["name"] = df["品种名称"].astype(str).str.strip()
    df["in_date"] = df["纳入日期"].astype(str) if "纳入日期" in df.columns else ""
    return df[["code", "name", "in_date"]]


def fetch_weight(ak, index):
    """中证指数官网权重：权重 + 权重日期。权重是可选信息，失败不影响主流程。"""
    df = ak.index_stock_cons_weight_csindex(symbol=index)
    if df is None or df.empty:
        raise RuntimeError("index_stock_cons_weight_csindex 返回空")
    df = df.copy()
    df["code"] = df["成分券代码"].astype(str).str.zfill(6)
    df["weight"] = pd_numeric(df["权重"])
    df["weight_date"] = str(df["日期"].iloc[0]) if "日期" in df.columns else ""
    return df[["code", "weight", "weight_date"]]


def pd_numeric(series):
    """权重列可能混空串，容错转 float。"""
    try:
        return series.astype(float)
    except (TypeError, ValueError):
        return series.apply(lambda v: float(v) if str(v).replace(".", "", 1).isdigit() else None)


def import_deps():
    try:
        import warnings
        warnings.filterwarnings("ignore")
        import akshare as ak
        import pandas as pd
        return ak, pd
    except ImportError as e:
        log(f"错误: 缺少依赖 ({e})，请先安装 akshare / pandas")
        sys.exit(EXIT_NO_ENV)


def main():
    ap = argparse.ArgumentParser(
        description="用 akshare 抓取指数成份股，输出 CODE.EXCHANGE 格式标的代码表",
    )
    ap.add_argument("--index", default="000001", help="指数代码，000001=上证指数")
    ap.add_argument("--out-dir", default="service/lab/simulation/data/meta",
                    help="输出目录")
    ap.add_argument("--no-weight", action="store_true", help="跳过权重接口")
    args = ap.parse_args()

    ak, pd = import_deps()
    out_dir = os.path.abspath(args.out_dir)
    os.makedirs(out_dir, exist_ok=True)

    sources = []
    failed = []

    # ── 主源 ────────────────────────────────────────────────────────
    try:
        main_df = dedup_by_code(fetch_csindex(ak, args.index), "index_stock_cons_csindex")
        sources.append("index_stock_cons_csindex")
    except Exception as e:
        log(f"[ERROR] 主源 index_stock_cons_csindex 失败: {type(e).__name__}: {e}")
        log("[ERROR] 全部数据源抓取失败")
        sys.exit(EXIT_ALL_FAILED)

    # ── 副源（交叉校验 + 补纳入日期）──────────────────────────────
    try:
        alt_df = dedup_by_code(fetch_cons(ak, args.index), "index_stock_cons")
        sources.append("index_stock_cons")
    except Exception as e:
        alt_df = None
        failed.append("index_stock_cons")
        log(f"[warn] 副源 index_stock_cons 失败，跳过交叉校验: {type(e).__name__}: {e}")

    # ── 权重（可选）─────────────────────────────────────────────────
    weight_df = None
    if not args.no_weight:
        try:
            weight_df = dedup_by_code(fetch_weight(ak, args.index), "index_stock_cons_weight_csindex")
            sources.append("index_stock_cons_weight_csindex")
        except Exception as e:
            failed.append("index_stock_cons_weight_csindex")
            log(f"[warn] 权重接口失败，weight 列留空: {type(e).__name__}: {e}")

    df = main_df.copy()

    # ── 交叉校验：主源 vs 副源的代码集合 ───────────────────────────
    if alt_df is not None:
        a = set(df["code"])
        b = set(alt_df["code"])
        only_main = sorted(a - b)
        only_alt = sorted(b - a)
        if only_main or only_alt:
            log(f"[warn] 两源代码集合不一致: 仅主源 {len(only_main)} 只 {only_main[:10]}, "
                f"仅副源 {len(only_alt)} 只 {only_alt[:10]}")
            log(f"       （以主源 index_stock_cons_csindex 为准，副源只用来补字段）")
        else:
            log(f"[OK] 两源代码集合一致（{len(a)} 只）")

        # 纳入日期：以副源为准（主源没有这一列）。副源缺的代码 in_date 留空。
        df = df.merge(alt_df[["code", "in_date"]], on="code", how="left")
        no_date = df["in_date"].isna() | (df["in_date"].astype(str).str.strip() == "")
        if no_date.any():
            log(f"[warn] {int(no_date.sum())} 只成份股没有纳入日期（副源未收录）: "
                f"{df.loc[no_date, 'code'].tolist()[:15]}")
    else:
        df["in_date"] = ""

    # ── 权重合并 ────────────────────────────────────────────────────
    if weight_df is not None:
        df = df.merge(weight_df[["code", "weight"]], on="code", how="left")
    else:
        df["weight"] = None

    # ── 组装输出表 ──────────────────────────────────────────────────
    df["symbol"] = df.apply(lambda r: to_symbol(r["code"], r["exchange"]), axis=1)
    df["board"] = df["code"].map(classify_board)

    # 兜底：symbol 是名单主键，出现重复就必须挡住（否则下游按 symbol 建索引会静默取错）
    n_before = len(df)
    df = df.drop_duplicates(subset=["symbol"], keep="first").reset_index(drop=True)
    if n_before != len(df):
        log(f"[warn] 输出表有重复 symbol，已去重: {n_before} -> {len(df)}")

    df = df.sort_values("code").reset_index(drop=True)
    df = df[["symbol", "code", "exchange", "name", "board", "in_date", "weight"]]

    csv_path = os.path.join(out_dir, f"index_cons_{args.index}_constituents.csv")
    txt_path = os.path.join(out_dir, f"index_cons_{args.index}_symbols.txt")
    df.to_csv(csv_path, index=False, encoding="utf-8-sig")
    with open(txt_path, "w", encoding="utf-8") as f:
        f.write(",".join(df["symbol"].tolist()) + "\n")

    log(f"[OK] 写入 {csv_path}  n={len(df)}")
    log(f"[OK] 写入 {txt_path}  n={len(df)}")
    log(f"     板块分布: {df['board'].value_counts().to_dict()}")
    log(f"     首尾: {df['symbol'].iloc[0]} .. {df['symbol'].iloc[-1]}")
    if "snapshot_date" in df.columns and df["snapshot_date"].iloc[0]:
        log(f"     快照日期: {df['snapshot_date'].iloc[0]}")

    manifest = {
        "ok": True,
        "index": args.index,
        "rows": int(len(df)),
        "files": {"csv": csv_path, "symbols": txt_path},
        "sources": sources,
    }
    if failed:
        manifest["failed_sources"] = failed
    print(json.dumps(manifest, ensure_ascii=False), flush=True)
    return EXIT_PARTIAL if failed else EXIT_OK


if __name__ == "__main__":
    sys.exit(main())
