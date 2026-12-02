/**
 * 行情 Tool
 *
 * 个股走本地日线库 stock_1d（/v0/quote）：指定日期或最近一个交易日。
 */

import { tool } from "@langchain/core/tools"
import { z } from "zod"
import { apiUrl, authedClient, errorMessage, NOT_LOGGED_IN } from "@/lib/api/serviceClient"
import { checkDateArg, normalizeSymbolArg } from "./common/args"

const DAILY_TABLE = "stock_1d"

/** 秒级时间戳 → YYYY-MM-DD（本地时区） */
function toDateString(ts: number): string {
  const d = new Date(ts * 1000)
  const pad = (n: number) => String(n).padStart(2, "0")
  return `${d.getFullYear()}-${pad(d.getMonth() + 1)}-${pad(d.getDate())}`
}

/** 服务端日线的 datetime 可能是字符串（日线）或秒级时间戳 */
function barDate(bar: any): string {
  return typeof bar.datetime === "number"
    ? toDateString(bar.datetime)
    : String(bar.datetime ?? "").slice(0, 10)
}

function formatBar(bar: any): string {
  return `O:${bar.open}  H:${bar.high}  L:${bar.low}  C:${bar.close}  V:${bar.volume ?? "-"}`
}

/** 查 stock_1d：date 给了就取当天，否则取最近一个有数据的交易日 */
async function fetchDailyBars(symbol: string, date?: string): Promise<any[]> {
  const client = authedClient()
  if (!client) throw new Error(NOT_LOGGED_IN)

  const get = async (params: Record<string, unknown>): Promise<any[]> => {
    const res = await client.get(apiUrl("/v0/quote"), { params })
    return Array.isArray(res.data?.data) ? res.data.data : []
  }

  if (date) {
    return get({ table: DAILY_TABLE, symbol, start: date, end: date, limit: 5 })
  }

  // 近 30 天覆盖长假；长期停牌/退市取不到时退回全量，从尾部取最后一根
  const recent = await get({
    table: DAILY_TABLE,
    symbol,
    start: toDateString(Math.floor(Date.now() / 1000) - 30 * 86400),
    limit: 100,
  })
  if (recent.length > 0) return recent
  return get({ table: DAILY_TABLE, symbol, limit: 10000 })
}

export const quoteTool = tool(
  async ({ symbol, date }) => {
    if (!symbol) {
      return "错误：quote 需要 symbol 参数（如 sh.600549）。指数行情用 data_manager.query_index，多根 K 线用 data_manager.query_quote。"
    }

    const sym = normalizeSymbolArg(symbol)
    if (!sym.ok) return sym.error
    const dateErr = checkDateArg(date, "date")
    if (dateErr) return dateErr

    const target = sym.value
    try {
      const bars = await fetchDailyBars(target, date)
      if (bars.length === 0) {
        return date
          ? `${target} 在 ${DAILY_TABLE} 中没有 ${date} 的日线数据（非交易日或尚未下载）。指数行情用 data_manager.query_index。`
          : `${target} 在 ${DAILY_TABLE} 中没有日线数据（未下载，或不是股票标的）。指数行情用 data_manager.query_index。`
      }
      const latest = bars[bars.length - 1]
      const header = date
        ? `【日线】${target}  ${date}`
        : `【日线】${target}  最近交易日 ${barDate(latest)}`
      return `${header}\n  ${formatBar(latest)}`
    } catch (e: any) {
      return `获取 ${target} 日线失败：${errorMessage(e, "未知错误")}`
    }
  },
  {
    name: "quote",
    description: [
      "获取股票日线行情（本地行情库 stock_1d）：指定日期，或最近一个交易日的开高低收与成交量。",
      "必须传 symbol：指数行情用 data_manager.query_index，一段历史上的多根 K 线用 data_manager.query_quote。",
    ].join(""),
    schema: z.object({
      symbol: z.string().optional().describe("股票代码，如 sh.600549 / 600549.SH"),
      date: z.string().optional().describe("日期 YYYY-MM-DD；不传则返回最近一个交易日"),
    }),
  }
)
