/**
 * 数据管理 Tool
 *
 * Agent 可通过此工具：
 * - 查询/下载/删除行情数据（股票/ETF）
 * - 查询/下载/删除财务数据
 * - 查询股票列表、实时信息、基本面
 * - 查询指数行情、期货列表
 * - 导入/导出行情数据
 *
 * 写操作（download_* / import_* / delete_*）不在工具层直接执行：
 * 只做参数校验并返回待确认提示，副作用在同文件的 `executeXxx` 里。
 */

import { tool } from "@langchain/core/tools"
import { z } from "zod"
import { applyAuthHeader, getAuthToken } from "./common/auth"
import {
  checkDateRangeArg,
  checkQuoteTableArg,
  normalizeSymbolArg,
  normalizeSymbolListArg,
} from "./common/args"
import { execError, writeOpNotice } from "./common/writeOps"
import {
  makeArtifact,
  type ActionExecContext,
  type ActionExecResult,
} from "@/lib/agent/artifacts"
import { UI_SPEC_VERSION, type UiSpec } from "@/lib/ui/protocol"

const BASE_URL = "/v0"

async function getAxios() {
  const mod = await import("axios")
  const axios = mod.default
  applyAuthHeader(axios)
  return axios
}

function formatQuoteBar(bar: any): string {
  const dt = typeof bar.datetime === "number"
    ? new Date(bar.datetime * 1000).toLocaleDateString("zh-CN")
    : bar.datetime
  return `  ${dt}  O:${bar.open}  H:${bar.high}  L:${bar.low}  C:${bar.close}  V:${bar.volume}${bar.suspended ? " [停牌]" : ""}`
}

function truncateRows(rows: any[], limit: number, formatter: (r: any) => string): string {
  if (!rows || rows.length === 0) return "  (无数据)"
  const lines = rows.slice(0, limit).map(formatter)
  if (rows.length > limit) {
    lines.push(`  ... 共 ${rows.length} 条，仅显示前 ${limit} 条`)
  }
  return lines.join("\n")
}

/** 等待下载任务到达终态，返回最后一次拿到的状态快照 */
async function waitJob(
  axios: any,
  jobId: number,
  waitMs: number,
): Promise<Record<string, unknown>> {
  const deadline = Date.now() + waitMs
  let last: Record<string, unknown> = {}
  while (Date.now() < deadline) {
    try {
      const res = await axios.get(`${BASE_URL}/quote`, { params: { job_id: jobId } })
      last = (res.data ?? {}) as Record<string, unknown>
    } catch {
      /* 网络抖动：下一轮再问 */
    }
    const status = String(last.status ?? "")
    if (status === "done" || status === "error" || status === "failed") return last
    await new Promise((r) => setTimeout(r, 1500))
  }
  return last
}

/** 把任务状态快照转成给模型看的文本 */
function formatJobStatus(jobId: number, data: Record<string, unknown>): string {
  const status = String(data.status ?? "unknown")
  const lines = [`**下载任务 #${jobId}** — ${status}`]

  const progress = data.progress
  if (progress && typeof progress === "object") {
    const p = progress as Record<string, unknown>
    const stage = Number(p.stage)
    if (Number.isInteger(stage)) lines.push(`  - 阶段: ${stage}`)
    if (p.symbol) lines.push(`  - 当前标的: ${p.symbol}`)
    if (p.done !== undefined && p.total !== undefined) {
      lines.push(`  - 进度: ${p.done}/${p.total}`)
    }
    if (p.freq) lines.push(`  - 频率: ${p.freq}`)
  }

  if (status === "done") {
    lines.push(`  - 导入行数: ${data.total_rows ?? "未知"}`)
    if (data.error) lines.push(`  - 提示: ${data.error}`)
    lines.push("任务已结束，现在可以查表了。")
  } else if (status === "error" || status === "failed") {
    lines.push(`  - 错误: ${data.error ?? "未知原因"}`)
  } else {
    lines.push("任务仍在进行，稍后再查一次。")
  }
  return lines.join("\n")
}

/**
 * 删除行情数据（由「待确认动作」调用）
 *
 * 删除不可逆 —— 工具层不直接调它，只产出动作卡，用户点确认后才执行。
 */
export async function deleteQuoteData(params: { table?: string; symbol?: string }): Promise<string> {
  const axios = await getAxios()
  const { table, symbol } = params
  const res = await axios.delete(`${BASE_URL}/quote`, {
    params: { ...(table ? { table } : {}), ...(symbol ? { symbol } : {}) },
  })
  const target = table ? (symbol ? `${table}/${symbol}` : table) : "所有行情数据"
  return `已删除：${target}。${res.data?.message ?? ""}`
}

/**
 * 删除财务数据（由「待确认动作」调用）
 */
export async function deleteFinanceData(params: { code: string; category?: string }): Promise<string> {
  const axios = await getAxios()
  const { code, category } = params
  const res = await axios.delete(`${BASE_URL}/finance`, {
    params: { code, ...(category ? { category } : {}) },
  })
  return `已删除财务数据：${code}${category ? `/${category}` : ""}。${res.data?.success ? "成功" : ""}`
}

/* ============================================================================
 * 写操作执行函数（副作用代码所在）
 * ========================================================================== */

/**
 * 执行行情下载（写操作）
 *
 * 触发服务端异步下载，并立刻推一张进度卡出去（轮询任务状态）。
 */
export async function executeDownloadQuote(
  params: any,
  ctx?: ActionExecContext,
): Promise<ActionExecResult> {
  const { symbols, freq, start, end, wait_ms } = params ?? {}
  if (!symbols) throw new Error("download_quote 需要 symbols 参数（逗号分隔的标的代码）")

  const list = normalizeSymbolListArg(symbols)
  if (!list.ok) throw execError(list.error)
  const dateErr = checkDateRangeArg(start, end)
  if (dateErr) throw execError(dateErr)

  const axios = await getAxios()
  const symbolText = list.value.text
  const res = await axios.post(`${BASE_URL}/quote`, {
    symbols: symbolText,
    freq: freq ?? "daily",
    ...(start ? { start } : {}),
    ...(end ? { end } : {}),
  })
  const data = res.data ?? {}
  const freqLabel = freq ?? "daily"
  const rawJobId = data.job_id
  const jobId = typeof rawJobId === "number" ? rawJobId : Number(rawJobId)
  const total = (data.stock_count ?? 0) + (data.etf_count ?? 0)
  const skipped: string[] = Array.isArray(data.skipped_symbols) ? data.skipped_symbols : []

  const lines = [`**行情下载已触发** — 标的: ${symbolText}，频率: ${freqLabel}`]
  lines.push(`  - 股票 → ${data.table_stock}: ${data.stock_count ?? 0} 个标的`)
  lines.push(`  - ETF → ${data.table_etf}: ${data.etf_count ?? 0} 个标的`)
  if (skipped.length > 0) {
    // 服务端说这些标的已经在下载了：复用进行中的任务，不再重复下
    lines.push(
      `  - 已在下载中（复用任务 #${jobId}，本次跳过）: ${skipped.join(", ")}`,
    )
  }
  lines.push(
    Number.isFinite(jobId) && jobId > 0
      ? "\n进度在对话里的进度卡上轮询更新（每 3 秒一次）；也可以事后用 list_tables 核对结果。"
      : "\n数据在后台异步下载（服务端未返回 job_id，无法跟踪进度），可用 list_tables 查看。",
  )

  // 没有 job_id 就没法关联事件 —— 退化成纯文本，不要造一张永远转圈的卡
  if (Number.isFinite(jobId) && jobId > 0) {
    const spec: UiSpec = {
      version: UI_SPEC_VERSION,
      type: "progress",
      title: `行情下载 · ${symbolText}`,
      subtitle: `${freqLabel} · ${total} 个标的`,
      params: {},
      data: {
        status: "running",
        label: "已提交，等待服务端开始…",
        // 与 service 的 DataStage 同序；reducer 按下标点亮
        steps: ["下载数据", "数据体检", "入库", "补数据重试"],
        step: 0,
      },
      binding: {
        kind: "poll",
        // 定时轮询服务端的任务状态
        url: `${BASE_URL}/quote?job_id=${jobId}`,
        intervalMs: 3000,
        // 超时没拿到终态就判失败 —— 卡片不能一直转圈
        timeoutMs: 300_000,
      },
    }

    // 先把进度卡推出去
    ctx?.emitArtifact?.(
      makeArtifact("ui", spec.title, spec, {
        subtitle: spec.subtitle,
        source: `quote · #${jobId}`,
        ui: { height: 150, collapsible: false },
      }),
    )
  }

  // 等待下载完成：给了 wait_ms 就阻塞到终态，模型不用自己去轮询
  let waitNote = ""
  const waitMs = Math.min(Math.max(Number(wait_ms) || 0, 0), 180_000)
  if (waitMs > 0 && Number.isFinite(jobId) && jobId > 0) {
    const final = await waitJob(axios, jobId, waitMs)
    const st = String(final.status ?? "")
    if (st === "done") {
      waitNote = `\n下载任务已完成：导入 ${final.total_rows ?? "?"} 行` +
        (final.error ? `（${final.error}）` : "") + "。现在可以查表。"
    } else if (st === "error" || st === "failed") {
      waitNote = `\n下载任务失败：${final.error ?? "未知原因"}`
    } else {
      waitNote = `\n等待 ${Math.round(waitMs / 1000)} 秒后任务仍在进行，` +
        `可用 job_status(action="job_status", job_id=${jobId}) 再查。`
    }
  }

  lines.push(
    "\n下载是异步的：数据落库前 query_quote 会查不到，这是正常现象。" +
      "不要因为查不到就重复提交下载，也不用报能力缺口 —— " +
      "要等它完成就用 job_status 查任务状态，或给 download_quote 传 wait_ms。",
  )
  if (waitNote) lines.push(waitNote)

  return { text: lines.join("\n") }
}

/** 执行财务数据下载（写操作） */
export async function executeDownloadFinance(
  params: any,
  ctx?: ActionExecContext,
): Promise<ActionExecResult> {
  const { code, category, start, end } = params ?? {}
  if (!code) throw new Error("download_finance 需要 code 参数")

  const sym = normalizeSymbolArg(code, "code")
  if (!sym.ok) throw execError(sym.error)
  const dateErr = checkDateRangeArg(start, end)
  if (dateErr) throw execError(dateErr)

  const axios = await getAxios()
  const res = await axios.post(`${BASE_URL}/finance`, {
    code: sym.value,
    category: category ?? "all",
    ...(start ? { start } : {}),
    ...(end ? { end } : {}),
  })
  return {
    text: `**财务数据下载已触发** — 标的: ${sym.value}，类别: ${category ?? "all"}。\n${res.data?.status ?? ""}`,
  }
}

/** 执行行情数据导入（写操作） */
export async function executeImportQuote(
  params: any,
  ctx?: ActionExecContext,
): Promise<ActionExecResult> {
  const { table, symbol, data: rows, adj } = params ?? {}
  if (!table || !symbol || !rows) throw new Error("import_quote 需要 table、symbol、data 参数")

  const tableErr = checkQuoteTableArg(table)
  if (tableErr) throw execError(tableErr)
  const sym = normalizeSymbolArg(symbol)
  if (!sym.ok) throw execError(sym.error)

  const axios = await getAxios()
  const res = await axios.post(`${BASE_URL}/quote/data`, {
    action: "import", table, symbol: sym.value, data: rows, adj: adj ?? "hfq",
  })
  return {
    text: `导入完成：${table}/${sym.value}，${res.data?.imported_rows ?? rows.length} 行。`,
  }
}

/** 执行行情数据删除（写操作，不可逆） */
export async function executeDeleteQuote(
  params: any,
  ctx?: ActionExecContext,
): Promise<ActionExecResult> {
  const { table, symbol } = params ?? {}

  let normalizedSymbol = symbol
  if (table) {
    const tableErr = checkQuoteTableArg(table)
    if (tableErr) throw execError(tableErr)
  }
  if (symbol) {
    const sym = normalizeSymbolArg(symbol)
    if (!sym.ok) throw execError(sym.error)
    normalizedSymbol = sym.value
  }

  const text = await deleteQuoteData({ table, symbol: normalizedSymbol })
  return { text }
}

/** 执行财务数据删除（写操作，不可逆） */
export async function executeDeleteFinance(
  params: any,
  ctx?: ActionExecContext,
): Promise<ActionExecResult> {
  const { code, category } = params ?? {}
  if (!code) throw new Error("delete_finance 需要 code 参数")

  const sym = normalizeSymbolArg(code, "code")
  if (!sym.ok) throw execError(sym.error)

  const text = await deleteFinanceData({ code: sym.value, category })
  return { text }
}

export const dataTool = tool(
  async (params) => {
    if (!getAuthToken()) {
      return "错误：未登录或 token 已过期。请先在登录界面完成登录。"
    }
    const { action } = params
    const axios = await getAxios()

    try {
      switch (action) {

        // ========== 行情数据 ==========

        case "list_tables": {
          const res = await axios.get(`${BASE_URL}/quote`)
          // 服务端返回数组：[{ table, symbol_count, symbols: [{ symbol, start_time, end_time, count }] }]
          const tables: any[] = Array.isArray(res.data) ? res.data : (res.data?.tables ?? [])
          if (tables.length === 0) return "当前无行情数据表。使用 download_quote 下载数据。"

          const lines = ["**行情数据表**："]
          for (const t of tables) {
            const name = t.table ?? t.name ?? "未知"
            const symbols: any[] = Array.isArray(t.symbols) ? t.symbols : []
            const count = typeof t.symbol_count === "number" ? t.symbol_count : symbols.length
            const start = symbols[0]?.start_time
            const end = symbols[symbols.length - 1]?.end_time
            const range = start && end ? ` (${start} ~ ${end})` : ""
            lines.push(`  - **${name}**: ${count} 个标的${range}`)
          }
          return lines.join("\n")
        }

        case "query_quote": {
          const { table, symbol, start, end, limit } = params
          if (!table || !symbol) return "错误：query_quote 需要 table 和 symbol 参数"

          const tableErr = checkQuoteTableArg(table)
          if (tableErr) return tableErr
          const sym = normalizeSymbolArg(symbol)
          if (!sym.ok) return sym.error
          const dateErr = checkDateRangeArg(start, end)
          if (dateErr) return dateErr

          const res = await axios.get(`${BASE_URL}/quote`, {
            params: { table, symbol: sym.value, start, end, limit: limit ?? 20 },
          })
          const data = res.data
          if (!data?.data || data.data.length === 0) {
            return `标的 ${sym.value} 在 ${table} 中无数据。`
          }

          const header = `**${sym.value}** (${table}) — ${data.count ?? data.data.length} 条记录`
          const rows = truncateRows(data.data, 15, formatQuoteBar)
          return `${header}\n${rows}`
        }

        case "download_quote": {
          const { symbols, start, end } = params
          if (!symbols) return "错误：download_quote 需要 symbols 参数（逗号分隔的标的代码）"

          const list = normalizeSymbolListArg(symbols)
          if (!list.ok) return list.error
          const dateErr = checkDateRangeArg(start, end)
          if (dateErr) return dateErr

          // 写操作：交给门禁生成待确认动作卡
          return writeOpNotice("download_quote")
        }

        case "job_status": {
          const { job_id } = params
          const jobId = Number(job_id)
          if (!Number.isFinite(jobId) || jobId <= 0) {
            return "错误：job_status 需要 job_id 参数（download_quote 返回的任务号）"
          }
          const res = await axios.get(`${BASE_URL}/quote`, { params: { job_id: jobId } })
          return formatJobStatus(jobId, (res.data ?? {}) as Record<string, unknown>)
        }

        case "delete_quote": {
          const { table, symbol } = params
          if (table) {
            const tableErr = checkQuoteTableArg(table)
            if (tableErr) return tableErr
          }
          if (symbol) {
            const sym = normalizeSymbolArg(symbol)
            if (!sym.ok) return sym.error
          }

          // 写操作：交给门禁生成待确认动作卡
          return writeOpNotice("delete_quote")
        }

        case "import_quote": {
          const { table, symbol, data: rows } = params
          if (!table || !symbol || !rows) return "错误：import_quote 需要 table、symbol、data 参数"

          const tableErr = checkQuoteTableArg(table)
          if (tableErr) return tableErr
          const sym = normalizeSymbolArg(symbol)
          if (!sym.ok) return sym.error

          // 写操作：交给门禁生成待确认动作卡
          return writeOpNotice("import_quote")
        }

        case "export_quote": {
          const { table, symbol, start, end, format: fmt } = params
          if (!table || !symbol) return "错误：export_quote 需要 table 和 symbol 参数"

          const tableErr = checkQuoteTableArg(table)
          if (tableErr) return tableErr
          const sym = normalizeSymbolArg(symbol)
          if (!sym.ok) return sym.error
          const dateErr = checkDateRangeArg(start, end)
          if (dateErr) return dateErr

          const res = await axios.post(`${BASE_URL}/quote/data`, {
            action: "export", table, symbol: sym.value,
            ...(start ? { start_time: start } : {}),
            ...(end ? { end_time: end } : {}),
            format: fmt ?? "csv",
          })
          if (fmt === "json") {
            const data = res.data?.data
            return `**导出 ${table}/${sym.value}**（JSON）\n${JSON.stringify(data, null, 2).slice(0, 3000)}`
          }
          return `**导出 ${table}/${sym.value}**（CSV）\n${String(res.data?.data ?? res.data?.message ?? "").slice(0, 3000)}`
        }

        // ========== 财务数据 ==========

        case "list_finance": {
          const res = await axios.get(`${BASE_URL}/finance`)
          const tables = res.data?.tables
          if (!tables || tables.length === 0) return "当前无财务数据。使用 download_finance 下载数据。"

          const lines = ["**财务数据表**："]
          for (const t of tables) {
            lines.push(`  - **${t.name}** (${t.category}): ${t.symbols?.length ?? 0} 个标的`)
          }
          return lines.join("\n")
        }

        case "query_finance": {
          const { category, code, start, end, limit } = params
          if (!category) return "错误：query_finance 需要 category 参数"

          let financeCode = code
          if (code) {
            const sym = normalizeSymbolArg(code, "code")
            if (!sym.ok) return sym.error
            financeCode = sym.value
          }
          const dateErr = checkDateRangeArg(start, end)
          if (dateErr) return dateErr

          const res = await axios.get(`${BASE_URL}/finance`, {
            params: {
              category,
              ...(financeCode ? { code: financeCode } : {}),
              ...(start ? { start } : {}),
              ...(end ? { end } : {}),
              limit: limit ?? 20,
            },
          })
          const data = res.data
          if (!data?.data || data.data.length === 0) {
            return `类别 ${category}${financeCode ? `/${financeCode}` : ""} 无数据。`
          }

          const header = `**财务数据** — ${category}${financeCode ? `/${financeCode}` : ""}，${data.count ?? data.data.length} 条`
          const rows = data.data.slice(0, 10).map((row: any) => {
            const entries = Object.entries(row).slice(0, 8)
              .map(([k, v]) => `${k}: ${typeof v === "number" ? v.toFixed(4) : v}`)
              .join(", ")
            return `  ${entries}`
          })
          if (data.data.length > 10) rows.push(`  ... 共 ${data.data.length} 条，仅显示前 10 条`)
          return `${header}\n${rows.join("\n")}`
        }

        case "download_finance": {
          const { code, category, start, end } = params
          if (!code) return "错误：download_finance 需要 code 参数"

          const sym = normalizeSymbolArg(code, "code")
          if (!sym.ok) return sym.error
          const dateErr = checkDateRangeArg(start, end)
          if (dateErr) return dateErr

          // 写操作：交给门禁生成待确认动作卡
          return writeOpNotice("download_finance")
        }

        case "delete_finance": {
          const { code } = params
          if (!code) return "错误：delete_finance 需要 code 参数"
          const sym = normalizeSymbolArg(code, "code")
          if (!sym.ok) return sym.error

          // 写操作：交给门禁生成待确认动作卡
          return writeOpNotice("delete_finance")
        }


        // ========== 股票/指数/期货基础信息 ==========

        case "query_stock_info": {
          const res = await axios.get(`${BASE_URL}/stocks/simple`)
          const stocks = res.data?.stocks ?? []
          if (stocks.length === 0) return "无股票数据"

          const lines = [`**股票列表** — 共 ${stocks.length} 只`]
          const show = stocks.slice(0, 30)
          for (const s of show) {
            lines.push(`  ${s.symbol} ${s.name}`)
          }
          if (stocks.length > 30) lines.push(`  ... 共 ${stocks.length} 只，仅显示前 30 只`)
          return lines.join("\n")
        }

        case "query_stock_detail": {
          const { symbol } = params
          if (!symbol) return "错误：query_stock_detail 需要 symbol 参数"

          const sym = normalizeSymbolArg(symbol)
          if (!sym.ok) return sym.error

          const res = await axios.get(`${BASE_URL}/stocks/detail`, { params: { id: sym.value } })
          const d = res.data
          return `**${sym.value} 实时信息**\n  价格: ${d.price ?? "N/A"}  成交量: ${d.volume ?? "N/A"}`
        }

        case "query_index": {
          const { symbol } = params
          if (!symbol) return "错误：query_index 需要 symbol 参数（如 SH000001,SH000300）"

          const sym = normalizeSymbolArg(symbol)
          if (!sym.ok) return sym.error

          const res = await axios.get(`${BASE_URL}/index`, { params: { action: 'quote', id: sym.value } })
          const d = res.data
          if (Array.isArray(d)) {
            return d.map((item: any) =>
              `**${item.name ?? item.code ?? sym.value}**  价格: ${item.price}  涨跌: ${item.change ?? "N/A"}`
            ).join("\n")
          }
          return `**指数 ${sym.value}**\n  价格: ${d.price ?? "N/A"}  涨跌: ${d.change ?? "N/A"}`
        }

        case "query_future": {
          const res = await axios.get(`${BASE_URL}/future/simple`)
          const items = res.data ?? []
          if (items.length === 0) return "无期货数据"

          const lines = [`**期货列表** — 共 ${items.length} 个合约`]
          const show = items.slice(0, 30)
          for (const f of show) {
            lines.push(`  ${f.symbol} ${f.name} (${f.exchange ?? ""})`)
          }
          if (items.length > 30) lines.push(`  ... 共 ${items.length} 个，仅显示前 30 个`)
          return lines.join("\n")
        }

        // ========== 期权合约 ==========

        case "query_option_simple": {
          const res = await axios.get(`${BASE_URL}/option/simple`)
          const items = res.data?.items ?? res.data ?? []
          if (items.length === 0) return "无期权合约数据"

          const lines = [`**期权合约列表** — 共 ${items.length} 个`]
          const show = items.slice(0, 30)
          for (const o of show) {
            lines.push(`  ${o.symbol} ${o.name} (${o.exchange ?? ""})`)
          }
          if (items.length > 30) lines.push(`  ... 共 ${items.length} 个，仅显示前 30 个`)
          return lines.join("\n")
        }

        case "query_option_history": {
          const { code, start, end } = params
          if (!code) return "错误：query_option_history 需要 code 参数（期权合约代码）"

          const dateErr = checkDateRangeArg(start, end)
          if (dateErr) return dateErr

          const res = await axios.get(`${BASE_URL}/option/history`, {
            params: {
              id: code,
              ...(start ? { start_date: start } : {}),
              ...(end ? { end_date: end } : {}),
            },
          })
          const d = res.data
          const rows = d?.data ?? d?.bars ?? []
          if (rows.length === 0) return `期权合约 ${code} 无历史行情`

          const header = `**${code} 期权历史行情** — ${rows.length} 条`
          const show = rows.slice(0, 15).map((bar: any) => {
            const dt = typeof bar.datetime === "number"
              ? new Date(bar.datetime * 1000).toLocaleDateString("zh-CN")
              : bar.datetime ?? bar.date ?? ""
            return `  ${dt}  O:${bar.open}  H:${bar.high}  L:${bar.low}  C:${bar.close}  V:${bar.volume ?? "-"}`
          })
          let out = `${header}\n${show.join("\n")}`
          if (rows.length > 15) out += `\n  ... 共 ${rows.length} 条，仅显示前 15 条`
          return out
        }

        case "query_option_data": {
          const { code } = params
          if (!code) return "错误：query_option_data 需要 code 参数（期权合约代码）"

          const res = await axios.get(`${BASE_URL}/option/data`, {
            params: { symbol: code },
          })
          const d = res.data
          if (!d) return `期权 ${code} 无数据`

          const lines = [`**${code} 期权数据**`]
          if (d.underlying ?? d.underlying_symbol) {
            lines.push(`  标的: ${d.underlying ?? d.underlying_symbol}`)
          }
          if (d.strike !== undefined) lines.push(`  行权价: ${d.strike}`)
          if (d.expiry ?? d.maturity_date) lines.push(`  到期日: ${d.expiry ?? d.maturity_date}`)
          if (d.is_call !== undefined) lines.push(`  类型: ${d.is_call ? "Call" : "Put"}`)
          if (d.implied_volatility !== undefined) lines.push(`  隐含波动率: ${(d.implied_volatility * 100).toFixed(2)}%`)
          return lines.join("\n")
        }

        default:
          return `未知 action: ${action}`
      }
    } catch (error: any) {
      console.warn("[Data Tool] 执行失败:", error)
      const msg = error.response?.data?.error || error.message || "未知错误"
      return `数据操作失败: ${msg}`
    }
  },
  {
    name: "data_manager",
    description: [
      '数据管理工具：行情/财务数据的查询、下载、删除、导出，以及股票/指数/期货/期权基础信息查询。',
      '本工具只负责“取数与管理数”，不做任何统计检验。',
      '',
      '## WHEN TO USE',
      '- 取数、查数、下载、导入、导出、删除数据',
      '- 列数据表、查标的列表/快照/详情',
      '- 为下游分析工具准备本地数据',
      '',
      '## WHEN NOT TO USE',
      '- 用户要求 ADF/KPSS/协整/Granger 等统计检验 → 用“时间序列计量分析工具”',
      '- 用户只问概念、不涉及具体数据 → 不调用',
      '- 无法确定 action 或关键槽位（table/symbol/category）→ 先向用户澄清，禁止猜测',
      '',
      '## 写操作前置规则（delete_* / import_*）',
      '必须同时满足：(1) 用户明确下达删除/导入指令；(2) 已通过 list_* 确认目标表存在。',
      '缺一即先澄清。执行前回显目标表名与影响范围。',
      '',
      '## ACTION 分组与互斥边界',
      '',
      '### A. 元数据/列表（只读，无前置）',
      '- list_tables：列行情表。query_quote 前 table 未知时先调此 action',
      '- list_finance：列财务表',
      '- query_stock_info：股票列表',
      '- query_future：期货合约列表',
      '- query_option_simple：期权合约列表',
      '',
      '### B. 行情查询（只读，同一请求只选一个）',
      '- query_quote：历史K线，需 table+symbol（频率由 table 名决定，如 stock_1d）。用户说“走势/历史K线”用这个',
      '- query_stock_detail：单只股票实时快照（价格/成交量）。用户说“现在多少钱/实时”用这个，不要用 query_quote',
      '- query_index：指数行情',
      '- query_option_history：期权历史行情（code=合约代码）',
      '- query_option_data：期权合约详情（非行情）',
      '判据：“实时”→detail；“历史K线/走势”→quote；“指数”→index；“期权历史”→option_history；“期权合约信息”→option_data',
      '',
      '### C. 财务查询（只读）',
      '- query_finance：需 category+code。category 不确定时先澄清，不要默认 profit',
      '',
      '### D. 下载/导入（写，异步触发）',
      '- download_quote：触发下载（symbols 逗号分隔多标的 + freq）。下载≠查询，不要用它代替 query_quote',
      '- job_status：查下载任务状态（job_id）',
      '- download_finance：触发财务下载（code）',
      '- import_quote：CSV 导入行情表',
      '',
      '## 等待异步下载',
      '下载是后台任务，数据落库前查不到是正常状态。',
      '- 要等它完成：给 download_quote 传 wait_ms（毫秒，上限 180000），或用 job_status 查 job_id',
      '- 不要用脚本 sleep 充当等待 —— 脚本执行超时上限 15 秒，等不到下载完成',
      '- 不要因为查不到就重复提交下载 —— 服务端会复用进行中的任务',
      '',
      '### E. 导出/删除（写）',
      '- export_quote：导出 CSV/JSON',
      '- delete_quote / delete_finance：删除。必须走写操作前置规则',
      '',
      '## 参数一致性',
      '- 标的写法：sh.600549 / 600549 / 600549.SH 均可（内部会归一成 sh.600549）',
      '- 单标的用 symbol（query_quote / export_quote 等）；多标的用 symbols（download_quote）；不可混用',
      '- export_quote 一次只导一个标的；要多个就分多次调用',
      '- 日期一律 YYYY-MM-DD；start 不可晚于 end',
      '- freq 仅对 download_quote 有效，取值 daily/5m/15m/30m/60m',
      '- query_quote 的频率由 table 名决定（stock_1d / etf_5m），不要传 freq',
      '- table 只认 stock_* / etf_* + 频率，如 stock_1d、etf_5m',
      '',
      '## EXAMPLES',
      '- “查茅台最近K线” → list_tables（table 未知时）→ query_quote(table=stock_1d, symbol=sh.600519)',
      '- “茅台现在多少钱” → query_stock_detail(symbol=sh.600519)',
      '- “下载 600549 和 000657 的日线” → download_quote(symbols="600549,000657", freq=daily)',
      '- “把 600549 的日线导出成 CSV” → export_quote(table=stock_1d, symbol=sh.600549, format=csv)',
      '- “检验茅台收益率平稳性” → NOT this tool → 时间序列计量分析工具',
    ].join('\n'),
    schema: z.object({
      action: z.enum([
        "list_tables","query_quote","download_quote","job_status","delete_quote","import_quote","export_quote",
        "list_finance","query_finance","download_finance","delete_finance",
        "query_stock_info","query_stock_detail",
        "query_index","query_future","query_option_simple","query_option_history","query_option_data",
      ]).describe("操作类型"),
      table: z.string().optional().describe("行情表名，如 stock_1d / etf_5m；未知时先调 list_tables"),
      symbol: z.string().optional().describe("单标的代码，如 sh.600549 / 600549 / 600549.SH"),
      symbols: z.string().optional().describe("多标的代码，逗号分隔（仅 download_quote 使用）"),
      job_id: z.union([z.number(), z.string()]).optional()
        .describe("任务号（download_quote 返回；job_status 用）"),
      wait_ms: z.number().optional()
        .describe("等待下载任务完成的毫秒数（仅 download_quote，上限 180000；不传则不等）"),
      start: z.string().optional().describe("起始日期 YYYY-MM-DD"),
      end: z.string().optional().describe("结束日期 YYYY-MM-DD"),
      freq: z.enum(["daily","5m","15m","30m","60m"]).optional()
        .describe("数据频率（仅 download_quote 有效；query_quote 的频率由 table 名决定，不传 freq）"),
      category: z.enum(["all","profit","operation","growth","balance","cashflow","dupont"]).optional()
        .describe("财务类别：query_finance 需明确指定；download_finance 缺省为 all"),
      code: z.string().optional()
        .describe("代码：财务标的代码（如 600519.SH / sh.600519）或期权合约代码（如 10004487.SH）"),
      format: z.enum(["csv","json"]).optional().describe("导出格式（仅 export_quote，默认 csv）"),
      adj: z.enum(["hfq","none"]).optional().describe("复权类型（仅 import_quote，默认 hfq）"),
      data: z.array(z.string()).optional().describe("CSV 行数据（仅 import_quote 使用）"),
      limit: z.number().optional().describe("返回条数上限（query_quote / query_finance）"),
    }),
  }
)
