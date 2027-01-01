/**
 * 系统性相关因子：POST /v0/risk/factor
 *
 * 口径见 Hansen & Zheng (2026)《Systemic Correlation by Simple Counting》：
 * 用成分股每日涨跌家数算系统一致性 ρ(τ•)，映射到相关尺度，值越大越同步。
 */

import { ref, computed, onMounted, onBeforeUnmount, onActivated } from 'vue'
import axios from 'axios'
import type {
  SystemicFactorSnapshot,
  SystemicFactorStatus,
  SystemicFreshness,
  SystemicPoint,
} from '../types/risk'

/** 服务端每日定时算好后取值，这里留足超时 */
const REQUEST_TIMEOUT = 180_000
/** 分位参照窗口：近一年 ≈ 250 个交易日 */
const PERCENTILE_WINDOW = 250

/** 成分股名单，进程内缓存一次（名单很少变） */
let constituentsCache: string[] | null = null

/** 取计算 universe：默认上证综指成分股 */
async function fetchConstituents(): Promise<string[]> {
  if (constituentsCache) return constituentsCache
  const { data } = await axios.get('/v0/index', { params: { action: 'constituents' } })
  const rows = Array.isArray(data) ? data : []
  const symbols = rows
    .filter((row: any) => Array.isArray(row) && typeof row[0] === 'string' && row[0])
    .map((row: any) => String(row[0]))
  if (!symbols.length) throw new Error('成分股名单为空')
  constituentsCache = symbols
  return symbols
}

function describeError(err: any): string {
  const status = err?.response?.status
  const body = err?.response?.data
  const detail = String(body?.why || body?.error || '')

  if (status === 401) return '未登录，无法读取系统性相关因子'
  if (status === 400) return `请求参数不合法：${detail || body?.fix || '未知错误'}`
  if (status === 503) {
    if (detail.includes('quote.db')) return '服务端行情库不可用（data/quote/quote.db）'
    return `服务端数据未就绪：${detail || '行情库缺失'}`
  }
  if (status === 500) return `服务端计算失败：${detail || '未知错误'}`
  if (err?.code === 'ECONNABORTED') return '请求超时：全市场成分股首次计算约需 1 分钟'
  return detail || err?.message || '未知错误'
}

/** 校验服务端返回的滞后信息 */
function parseFreshness(raw: any): SystemicFreshness | null {
  if (!raw || typeof raw !== 'object') return null
  const lastDate = typeof raw.last_date === 'string' ? raw.last_date : ''
  if (!lastDate) return null
  const lag = Number(raw.lag_days)
  return {
    last_date: lastDate,
    target_date: typeof raw.target_date === 'string' ? raw.target_date : '',
    stale: Boolean(raw.stale),
    lag_days: Number.isFinite(lag) ? lag : 0,
  }
}

export function useSystemicFactor() {
  const series = ref<SystemicPoint[]>([])
  const status = ref<SystemicFactorStatus>('idle')
  const error = ref('')
  const updatedAt = ref('')
  const freshness = ref<SystemicFreshness | null>(null)

  let inflight = false
  let initialized = false

  /** 最新一个交易日 */
  const latest = computed<SystemicPoint | null>(() => {
    const rows = series.value
    return rows.length ? rows[rows.length - 1] : null
  })

  /** 最新点 + 在近一年窗口中的分位 */
  const snapshot = computed<SystemicFactorSnapshot | null>(() => {
    const last = latest.value
    if (!last) return null
    const window = series.value.slice(-PERCENTILE_WINDOW)
    const notAbove = window.filter((p) => p.rho <= last.rho).length
    return {
      latest: last,
      percentile1y: window.length ? Math.round((notAbove / window.length) * 100) : 0,
      sampleSize: window.length,
      updatedAt: updatedAt.value,
      freshness: freshness.value,
    }
  })

  async function fetchFactor(): Promise<void> {
    if (inflight) return
    inflight = true
    // 已有数据时保持 ready，刷新失败不冲掉上一份好数据
    if (!series.value.length) status.value = 'loading'
    error.value = ''
    try {
      const symbols = await fetchConstituents()
      const { data } = await axios.post(
        '/v0/risk/factor',
        { action: 'systemic', symbols, interval: '1d' },
        { timeout: REQUEST_TIMEOUT },
      )
      const rows = Array.isArray(data?.systemic) ? data.systemic : []
      const parsed: SystemicPoint[] = rows
        .filter((r: any) => r && typeof r.date === 'string' && Number.isFinite(Number(r.rho)))
        .map((r: any) => ({
          date: r.date,
          rho: Number(r.rho),
          tau: Number(r.tau),
          tau_raw: Number(r.tau_raw),
          eta: Number(r.eta),
          q: Number(r.q),
          breadth: Number(r.breadth),
          up: Number(r.up),
          down: Number(r.down),
          n_stocks: Number(r.n_stocks),
        }))
        .sort((a: SystemicPoint, b: SystemicPoint) => a.date.localeCompare(b.date))

      series.value = parsed
      freshness.value = parseFreshness(data?.freshness)
      updatedAt.value = new Date().toISOString()
      if (parsed.length) {
        status.value = 'ready'
      } else {
        status.value = 'error'
        error.value = '服务端未返回系统性相关序列'
      }
    } catch (err) {
      status.value = 'error'
      error.value = describeError(err)
    } finally {
      inflight = false
    }
  }

  onMounted(() => {
    initialized = true
    void fetchFactor()
  })

  // KeepAlive 下 onActivated 首次挂载后也会触发，靠 initialized 防重复请求
  onActivated(() => {
    if (!initialized) return
    void fetchFactor()
  })

  onBeforeUnmount(() => {
    initialized = false
  })

  return {
    series,
    latest,
    snapshot,
    status,
    error,
    updatedAt,
    refresh: fetchFactor,
  }
}
