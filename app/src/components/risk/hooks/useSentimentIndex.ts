/**
 * 市场情绪指数：GET /v0/market/sentiment
 *
 * 口径见服务端：上证综指成分股日频面板（换手率 / 成交额 / 两融 + 宏观）→
 * 宏观回归剔除 → NIPALS PLS → expanding 百分位（0-100）。
 * 服务端面板尚未构建时（404 PANEL_NOT_BUILT）先触发一次构建再取数。
 */

import { ref, computed, onMounted, onBeforeUnmount, onActivated } from 'vue'
import axios from 'axios'
import type { SentimentPoint, SentimentSnapshot, SentimentStatus } from '../types/risk'
import { sentimentLabel } from '../utils/sentimentLabel'

/** 面板构建要读全市场成分股日线，耗时以分钟计，超时放宽 */
const BUILD_TIMEOUT = 600_000
/** 取数超时 */
const REQUEST_TIMEOUT = 60_000

function describeError(err: any): string {
  const status = err?.response?.status
  const body = err?.response?.data
  const detail = String(body?.message || body?.why || '')

  if (status === 401) return '未登录，无法读取情绪指数'
  if (status === 404) return '服务端情绪面板尚未构建'
  if (status === 500) return `服务端构建失败：${detail || '未知错误'}`
  if (err?.code === 'ECONNABORTED') return '请求超时：情绪面板构建耗时较长'
  return detail || err?.message || '未知错误'
}

export function useSentimentIndex() {
  const series = ref<SentimentPoint[]>([])
  const status = ref<SentimentStatus>('idle')
  const error = ref('')
  const updatedAt = ref('')

  let inflight = false
  let initialized = false

  /** 最新一个交易日 */
  const latest = computed<SentimentPoint | null>(() => {
    const rows = series.value
    return rows.length ? rows[rows.length - 1] : null
  })

  /** 最新读数 + 标签 */
  const snapshot = computed<SentimentSnapshot | null>(() => {
    const last = latest.value
    if (!last) return null
    return {
      latest: last,
      label: last.label || sentimentLabel(last.index),
      updatedAt: updatedAt.value,
    }
  })

  async function fetchIndex(): Promise<void> {
    if (inflight) return
    inflight = true
    // 已有数据时保持 ready，刷新失败不冲掉上一份好数据
    if (!series.value.length) status.value = 'loading'
    error.value = ''
    try {
      let body: any
      try {
        const resp = await axios.get('/v0/market/sentiment', {
          params: { action: 'index' },
          timeout: REQUEST_TIMEOUT,
        })
        body = resp.data
      } catch (err: any) {
        const code = err?.response?.data?.code
        if (err?.response?.status !== 404 || code !== 'PANEL_NOT_BUILT') throw err
        // 面板未构建：先构建再取数
        status.value = 'loading'
        await axios.post('/v0/market/sentiment', null, {
          params: { action: 'build' },
          timeout: BUILD_TIMEOUT,
        })
        const resp = await axios.get('/v0/market/sentiment', {
          params: { action: 'index' },
          timeout: REQUEST_TIMEOUT,
        })
        body = resp.data
      }

      const rows = Array.isArray(body?.data) ? body.data : []
      const parsed: SentimentPoint[] = rows
        .filter((r: any) => r && typeof r.date === 'string' && Number.isFinite(Number(r.index)))
        .map((r: any) => ({
          date: r.date,
          index: Number(r.index),
          score: Number(r.score),
          label: String(r.label || sentimentLabel(Number(r.index))),
        }))
        .sort((a: SentimentPoint, b: SentimentPoint) => a.date.localeCompare(b.date))

      series.value = parsed
      updatedAt.value = new Date().toISOString()
      if (parsed.length) {
        status.value = 'ready'
      } else {
        status.value = 'error'
        error.value = '服务端未返回情绪指数序列'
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
    void fetchIndex()
  })

  // KeepAlive 下 onActivated 首次挂载和后续激活时都会触发
  onActivated(() => {
    if (!initialized) return
    void fetchIndex()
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
    refresh: fetchIndex,
  }
}
