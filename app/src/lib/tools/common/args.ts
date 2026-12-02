/**
 * Tool 入参格式校验
 *
 * 符号统一归一成 `sh.600549`（service 的 to_symbol 直接认的写法）。
 */

import { splitSymbol } from '@/lib/symbol'

/** 校验结果：ok 时给归一后的值，失败时给回给模型的错误文案 */
export type ArgResult<T> = { ok: true; value: T } | { ok: false; error: string }

/** 行情表名：stock_1d / etf_5m … */
const QUOTE_TABLE_RE = /^(stock|etf)_(1m|5m|15m|30m|1h|2h|4h|1d|1w|1M)$/

/** 日期：YYYY-MM-DD */
const DATE_RE = /^(\d{4})-(\d{2})-(\d{2})$/

/** 单个标的代码 → `sh.600549` */
export function normalizeSymbolArg(raw: unknown, field = 'symbol'): ArgResult<string> {
  const text = String(raw ?? '').trim()
  if (!text) return { ok: false, error: `错误：${field} 不能为空` }
  if (text.includes(',')) {
    return {
      ok: false,
      error: `错误：${field} 只支持单个标的（收到 "${text}"）。多个标的用 symbols（逗号分隔）`,
    }
  }

  const { exchange, code } = splitSymbol(text)
  if (!exchange || !code) {
    return {
      ok: false,
      error: `错误：${field} 格式不对（收到 "${text}"）。可用写法：sh.600549 / 600549 / 600549.SH`,
    }
  }
  return { ok: true, value: `${exchange}.${code}` }
}

/** 逗号分隔的多标的 → 归一后的数组；有任一无法识别即整体拒绝 */
export function normalizeSymbolListArg(
  raw: unknown,
  field = 'symbols',
): ArgResult<{ values: string[]; text: string }> {
  const text = String(raw ?? '').trim()
  if (!text) return { ok: false, error: `错误：${field} 不能为空` }

  const parts = text
    .split(/[,，\s]+/)
    .map((s) => s.trim())
    .filter(Boolean)
  if (!parts.length) return { ok: false, error: `错误：${field} 不能为空` }

  const values: string[] = []
  const bad: string[] = []
  for (const part of parts) {
    const one = normalizeSymbolArg(part, field)
    if (!one.ok) {
      bad.push(part)
      continue
    }
    if (!values.includes(one.value)) values.push(one.value)
  }

  if (bad.length) {
    return {
      ok: false,
      error:
        `错误：${field} 里有无法识别的标的：${bad.join(', ')}。` +
        `可用写法：sh.600549 / 600549 / 600549.SH（多个用逗号分隔）`,
    }
  }
  return { ok: true, value: { values, text: values.join(',') } }
}

/** 日期参数：空值放行，非 YYYY-MM-DD 或日历上不存在则报错 */
export function checkDateArg(raw: unknown, field: string): string | null {
  const text = String(raw ?? '').trim()
  if (!text) return null
  const m = text.match(DATE_RE)
  if (!m) {
    return `错误：${field} 需为 YYYY-MM-DD 格式（收到 "${text}"）`
  }
  const [, y, mo, d] = m
  const dt = new Date(Number(y), Number(mo) - 1, Number(d))
  if (
    dt.getFullYear() !== Number(y) ||
    dt.getMonth() !== Number(mo) - 1 ||
    dt.getDate() !== Number(d)
  ) {
    return `错误：${field} 不是有效日期（收到 "${text}"）`
  }
  return null
}

/** 日期区间：两个格式都要对，且 start <= end */
export function checkDateRangeArg(
  start: unknown,
  end: unknown,
  startField = 'start',
  endField = 'end',
): string | null {
  const startErr = checkDateArg(start, startField)
  if (startErr) return startErr
  const endErr = checkDateArg(end, endField)
  if (endErr) return endErr

  const s = String(start ?? '').trim()
  const e = String(end ?? '').trim()
  if (s && e && s > e) {
    return `错误：${startField} 不能晚于 ${endField}（${s} > ${e}）`
  }
  return null
}

/** 行情表名：只认 stock_* / etf_* + 已知频率 */
export function checkQuoteTableArg(raw: unknown, field = 'table'): string | null {
  const text = String(raw ?? '').trim()
  if (!text) return `错误：${field} 不能为空`
  if (!QUOTE_TABLE_RE.test(text)) {
    return (
      `错误：${field}「${text}」不是有效行情表。` +
      `可用：stock_1d / stock_5m / etf_1d / etf_5m 等（资产_频率）`
    )
  }
  return null
}
