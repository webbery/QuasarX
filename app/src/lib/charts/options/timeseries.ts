/**
 * 列式时序 → ECharts option
 *
 * 纯函数：输入列式数据 + 呈现参数，输出 option。不碰 DOM、不管生命周期，
 * 所以可视化分析面板、report 壳与 Agent 视图共用同一套渲染。
 *
 * 支持的能力：
 *   - 图例、单列图形（line/area/bar/scatter）
 *   - 值轴 X（列可自带 x）、散点第三维着色
 *   - 包络带（列上的 fill_to，指向另一列）
 *   - 参考线（thresholds → markLine）
 *   - 双 Y 轴（列指定 axis: 'right'）、对数轴（y_scale: 'log'）
 *   - 多面板（data.panels：上下分屏共享 X）
 *   - dataZoom（滚轮 / 滑块）
 *
 * 两种数据形态：
 *   单面板 —— { x, cols: [...] }
 *   多面板 —— { x, panels: [{ cols: [...] }, ...] }
 */

import { createBaseChartOption } from '@/components/report/composables/useECharts'

/** 主题调色板（与 report 模块一致） */
const PALETTE = ['#2962ff', '#ff9800', '#00c853', '#ff6d00', '#a0aec0', '#9a67d1']

/** 包络带辅助序列命名前缀 —— tooltip 与 legend 要滤掉 */
const BAND_PREFIX = '__band__'

/** 包络带默认填色 */
const BAND_COLOR = 'rgba(41, 98, 255, 0.16)'

export interface TimeSeriesColumn {
  /** 列名（图例文字） */
  n: string
  /** 值数组；null 表示该点缺数据 */
  v: Array<number | string | null>
  /** 单位后缀 */
  u?: string
  /** 语义色；不给则按调色板 */
  tone?: 'good' | 'bad' | 'neutral'
  /** 图形类型；不给则用全局 chartType */
  type?: 'line' | 'area' | 'bar' | 'scatter'
  /** 自带 X（值轴场景：分布直方图、散点图） */
  x?: number[]
  /** 第三维（散点按它着色，如时间先后） */
  z?: number[]
  /** 自定义颜色 */
  color?: string
  /** 虚线（预测段、参考线用） */
  dash?: boolean
  /** 用右轴 */
  axis?: 'left' | 'right'
  /** 与另一列之间填色（包络带）；填的是另一列的名字 */
  fill_to?: string
  /** 堆叠组名 */
  stack?: string
}

export interface TimeSeriesThreshold {
  /** 线的位置（Y 值；axis='x' 时是 X 值或类目下标） */
  value: number
  label?: string
  color?: string
  /** 竖线还是横线；默认横线 */
  axis?: 'x' | 'y'
}

export interface TimeSeriesPanel {
  /** 面板标题（渲染在面板上方） */
  title?: string
  /** 覆盖共享 X */
  x?: Array<number | string>
  /** X 轴类型；value 用于分布图 / 散点图 */
  x_type?: 'category' | 'value'
  cols: TimeSeriesColumn[]
  /** 参考线 / 阈值线 */
  thresholds?: TimeSeriesThreshold[]
  y_label?: string
  y_scale?: 'linear' | 'log'
  y_min?: number
  y_max?: number
  /** 右轴标题（面板里有 axis='right' 的列才需要） */
  right_y_label?: string
}

export interface TimeSeriesMarker {
  x: number
  series?: string
  kind?: 'buy' | 'sell' | 'point'
  label?: string
}

export interface TimeSeriesData {
  /** 共享 X（时间戳 / 序号 / 日期串） */
  x: Array<number | string>
  /** 单面板形态的列 */
  cols?: TimeSeriesColumn[]
  /** 多面板形态（与 cols 二选一） */
  panels?: TimeSeriesPanel[]
  x_label?: string
  y_label?: string
  y_format?: 'number' | 'percent' | 'currency'
  /** X 轴类型；value 用于分布图 / 散点图 */
  x_type?: 'category' | 'value'
  /** 左 Y 轴刻度 */
  y_scale?: 'linear' | 'log'
  y_min?: number
  y_max?: number
  /** 右 Y 轴标题 */
  right_y_label?: string
  markers?: TimeSeriesMarker[]
  /** 单面板形态的参考线（多面板形态写在各自的 panel 里） */
  thresholds?: TimeSeriesThreshold[]
}

export interface TimeSeriesOptions {
  /** 图形类型（列没指定 type 时的默认值） */
  chartType?: 'line' | 'area' | 'bar' | 'scatter'
  /** 是否平滑 */
  smooth?: boolean
  /** 第二条 Y 轴的列下标（老参数；列上的 axis='right' 优先） */
  secondaryAxisIndex?: number
  /** 第二条 Y 轴的标题 */
  secondaryAxisLabel?: string
  /** 显示图例 */
  legend?: boolean
  /** 只画这些列的下标（为空表示全画） */
  visibleColumns?: number[]
  /** Y 轴取对数（面板里的 y_scale 优先） */
  logY?: boolean
  /** 显示参考线 */
  showThresholds?: boolean
  /** 包络带填色 */
  bandColor?: string
  /** 缩放方式 */
  zoom?: 'none' | 'inside' | 'slider' | 'both'
}

/* ============================================================================
 * 格式化
 * ========================================================================== */

/** 百分比类数据 ×100 */
function scale(values: Array<number | string | null>, format?: string): Array<number | null> {
  if (format !== 'percent') {
    return values.map((v) => (typeof v === 'number' && Number.isFinite(v) ? v : null))
  }
  return values.map((v) => (typeof v === 'number' && Number.isFinite(v) ? v * 100 : null))
}

/** 判断 x 是否像时间戳（10 位秒级或 13 位毫秒级） */
function looksLikeTimestamp(x: number[]): boolean {
  if (!x.length) return false
  const first = x[0]
  return first > 1e9 && first < 4e12
}

/** 时间戳 → 'MM-DD' */
function formatTimestamp(ts: number): string {
  const d = new Date(ts > 1e11 ? ts : ts * 1000)
  const mm = String(d.getMonth() + 1).padStart(2, '0')
  const dd = String(d.getDate()).padStart(2, '0')
  return `${mm}-${dd}`
}

/** 日期串 'YYYY-MM-DD' → 'MM-DD' */
function formatDateString(value: string): string {
  const m = value.match(/^(\d{4})-(\d{2})-(\d{2})/)
  if (m) return `${m[2]}-${m[3]}`
  return value
}

/** X 轴类目：时间戳 / 日期串 / 序号 */
function formatCategories(x: Array<number | string>): string[] {
  const numeric = x.filter((v) => typeof v === 'number') as number[]
  const asDate = looksLikeTimestamp(numeric)
  return x.map((v) => {
    if (typeof v === 'string') return formatDateString(v)
    if (asDate) return formatTimestamp(v)
    return String(v)
  })
}

/** 语义色 → 实际颜色 */
function toneColor(tone?: string): string | undefined {
  if (tone === 'good') return '#00c853'
  if (tone === 'bad') return '#ef5350'
  return undefined
}

/** 数值格式化（y_format 已在 scale 里换算过单位） */
function formatValue(value: unknown, format?: string): string {
  if (typeof value !== 'number') return String(value ?? '')
  if (format === 'percent') return `${value.toFixed(2)}%`
  if (format === 'currency') return `¥${value.toFixed(2)}`
  return Number.isInteger(value) ? String(value) : value.toFixed(2)
}

/* ============================================================================
 * 序列构建
 * ========================================================================== */

/** 列的显示名（带单位后缀） */
function displayName(col: TimeSeriesColumn): string {
  if (col.u && col.u !== '%') return `${col.n}(${col.u})`
  return col.n
}

/** 值轴下的数据点：[x, y] */
function pairData(
  col: TimeSeriesColumn,
  values: Array<number | null>,
  xs: Array<number | string>,
): Array<[number, number | null]> {
  const out: Array<[number, number | null]> = []
  for (let i = 0; i < values.length; i++) {
    const xv = xs[i]
    if (typeof xv !== 'number') continue
    out.push([xv, values[i]])
  }
  return out
}

/** 差值序列（包络带用）：top - bottom */
function diffData(
  bottom: Array<number | null>,
  top: Array<number | null>,
  xs: Array<number | string>,
): Array<[number, number | null]> {
  const out: Array<[number, number | null]> = []
  for (let i = 0; i < bottom.length; i++) {
    const xv = xs[i]
    if (typeof xv !== 'number') continue
    const b = bottom[i]
    const t = top[i] ?? null
    out.push([xv, b === null || t === null ? null : t - b])
  }
  return out
}

/** 判断哪条是带子的下沿（按首个有效值比较） */
function orderBand(
  col: TimeSeriesColumn,
  target: TimeSeriesColumn,
): { bottom: TimeSeriesColumn; top: TimeSeriesColumn } {
  const firstOf = (c: TimeSeriesColumn) => {
    for (const v of c.v) {
      if (typeof v === 'number' && Number.isFinite(v)) return v
    }
    return null
  }
  const a = firstOf(col)
  const b = firstOf(target)
  if (a !== null && b !== null && a > b) {
    return { bottom: target, top: col }
  }
  return { bottom: col, top: target }
}

/** 建序列时的上下文 */
interface SeriesContext {
  /** 共享 X */
  xRaw: Array<number | string>
  /** 类目 X（值轴时为空） */
  categories?: string[]
  /** 是否值轴 */
  valueAxis: boolean
  xAxisIndex: number
  leftAxisIndex: number
  rightAxisIndex: number | null
  opts: TimeSeriesOptions
  yFormat?: string
}

/**
 * 构建一个面板里的全部序列。
 *
 * 顺序：包络带辅助序列（压在下面）→ 可见列 → 参考线挂在第一条可见序列上。
 */
function buildPanelSeries(
  cols: TimeSeriesColumn[],
  ctx: SeriesContext,
  thresholds: TimeSeriesThreshold[],
): { series: any[]; legendNames: string[] } {
  const series: any[] = []
  const legendNames: string[] = []
  const visible: any[] = []
  const valuesOf = new Map<TimeSeriesColumn, Array<number | null>>()
  const scaled = (col: TimeSeriesColumn) => {
    let v = valuesOf.get(col)
    if (!v) {
      v = scale(col.v, ctx.yFormat)
      valuesOf.set(col, v)
    }
    return v
  }
  const xsOf = (col: TimeSeriesColumn) => col.x ?? ctx.xRaw

  /* ---------- 包络带辅助序列 ---------- */
  cols.forEach((col, i) => {
    if (!col.fill_to) return
    const target = cols.find((c) => c.n === col.fill_to)
    if (!target) return

    const { bottom, top } = orderBand(col, target)
    const stackKey = `band-${ctx.xAxisIndex}-${i}`
    const yAxisIndex =
      ctx.rightAxisIndex !== null && bottom.axis === 'right' ? ctx.rightAxisIndex : ctx.leftAxisIndex
    const bottomXs = xsOf(bottom)
    const bottomValues = scaled(bottom)
    const topValues = scaled(top)

    // 底层：撑住堆叠基线，不填色
    series.push({
      name: `${BAND_PREFIX}${col.n}`,
      type: 'line',
      stack: stackKey,
      xAxisIndex: ctx.xAxisIndex,
      yAxisIndex,
      data: ctx.valueAxis ? pairData(bottom, bottomValues, bottomXs) : bottomValues,
      lineStyle: { opacity: 0 },
      symbol: 'none',
      areaStyle: { opacity: 0 },
      silent: true,
      tooltip: { show: false },
      z: 1,
    })

    // 差值层：填出来的就是「下沿到上沿」这一段
    series.push({
      name: `${BAND_PREFIX}${col.n}#top`,
      type: 'line',
      stack: stackKey,
      xAxisIndex: ctx.xAxisIndex,
      yAxisIndex,
      data: ctx.valueAxis
        ? diffData(bottomValues, topValues, bottomXs)
        : diffData(bottomValues, topValues, bottomXs).map((p) => p[1]),
      lineStyle: { opacity: 0 },
      symbol: 'none',
      areaStyle: { color: ctx.opts.bandColor ?? BAND_COLOR },
      silent: true,
      tooltip: { show: false },
      z: 1,
    })
  })

  /* ---------- 可见列 ---------- */
  cols.forEach((col, i) => {
    const type = col.type ?? ctx.opts.chartType ?? 'line'
    const color = col.color ?? toneColor(col.tone) ?? PALETTE[i % PALETTE.length]
    const name = displayName(col)
    const isRight = col.axis === 'right' && ctx.rightAxisIndex !== null
    const values = scaled(col)
    const xs = xsOf(col)

    const base: any = {
      name,
      type: type === 'area' ? 'line' : type,
      xAxisIndex: ctx.xAxisIndex,
      yAxisIndex: isRight ? ctx.rightAxisIndex : ctx.leftAxisIndex,
      data: ctx.valueAxis ? pairData(col, values, xs) : values,
      showSymbol: type === 'scatter',
      lineStyle: { color, width: 2, ...(col.dash ? { type: 'dashed' } : {}) },
      itemStyle: { color },
      emphasis: { focus: 'series' },
      smooth: type === 'line' || type === 'area' ? (ctx.opts.smooth ?? false) : false,
      z: 2,
    }

    if (type === 'bar') {
      base.barMaxWidth = 24
      base.itemStyle = { color, borderRadius: [2, 2, 0, 0] }
      base.smooth = false
    }
    if (type === 'area') {
      base.areaStyle = { color, opacity: 0.18 }
    }
    if (type === 'scatter') {
      base.symbolSize = 6
      base.itemStyle = { color, opacity: 0.75 }
      base.lineStyle = { opacity: 0 }
      base.smooth = false
      // 第三维 → 点坐标带 z，供 visualMap 着色
      if (col.z?.length) {
        base.data = []
        for (let k = 0; k < values.length; k++) {
          const xv = xs[k]
          const yv = values[k]
          const zv = col.z[k]
          if (typeof xv !== 'number') continue
          if (yv === null) continue
          base.data.push([xv, yv, typeof zv === 'number' ? zv : 0])
        }
      }
    }
    if (col.stack) {
      base.stack = col.stack
      base.areaStyle = { color, opacity: 0.35 }
    }

    legendNames.push(name)
    visible.push(base)
    series.push(base)
  })

  /* ---------- 参考线 ---------- */
  if (thresholds.length && visible.length && ctx.opts.showThresholds !== false) {
    visible[0].markLine = {
      silent: true,
      symbol: 'none',
      data: thresholds.map((t) => ({
        ...(t.axis === 'x' ? { xAxis: t.value } : { yAxis: t.value }),
        lineStyle: { color: t.color ?? '#ef232a', type: 'dashed', width: 1 },
        label: {
          formatter: t.label ?? String(t.value),
          color: t.color ?? '#ef232a',
          fontSize: 10,
          position: 'insideEndTop',
        },
      })),
    }
  }

  return { series, legendNames }
}

/* ============================================================================
 * 坐标轴
 * ========================================================================== */

/** 该面板要不要右轴 */
function usesRightAxis(cols: TimeSeriesColumn[], opts: TimeSeriesOptions): boolean {
  if (cols.some((c) => c.axis === 'right')) return true
  if (opts.secondaryAxisIndex !== undefined) {
    return cols.some((_, i) => i === opts.secondaryAxisIndex)
  }
  return false
}

/** 左轴（Y）配置 */
function buildLeftAxis(panel: TimeSeriesPanel, opts: TimeSeriesOptions, yFormat?: string): any {
  const axisType = panel.y_scale ?? (opts.logY ? 'log' : 'linear')
  const axis: any = {
    type: axisType,
    name: panel.y_label,
    nameTextStyle: { color: '#6f7b8a', fontSize: 11 },
    axisLabel: {
      color: '#a0aec0',
      fontSize: 11,
      formatter: (v: number) => (yFormat === 'percent' ? `${v.toFixed(0)}%` : `${v}`),
    },
    splitLine: { lineStyle: { color: '#2a3449', type: 'dashed' } },
    min: panel.y_min,
    max: panel.y_max,
  }
  if (axisType !== 'log') {
    axis.scale = yFormat !== 'percent'
  }
  return axis
}

/** 右轴配置 */
function buildRightAxis(label?: string, yFormat?: string): any {
  return {
    type: 'value',
    name: label,
    nameTextStyle: { color: '#6f7b8a', fontSize: 11 },
    axisLabel: {
      color: '#a0aec0',
      fontSize: 11,
      formatter: (v: number) => (yFormat === 'percent' ? `${v.toFixed(0)}%` : `${v}`),
    },
    splitLine: { show: false },
  }
}

/** X 轴配置 */
function buildXAxis(
  valueAxis: boolean,
  categories: string[] | undefined,
  xLabel: string | undefined,
  hasBar: boolean,
  yFormat?: string,
): any {
  if (valueAxis) {
    return {
      type: 'value',
      name: xLabel,
      nameTextStyle: { color: '#6f7b8a', fontSize: 11 },
      axisLabel: {
        color: '#a0aec0',
        fontSize: 11,
        formatter: (v: number) => (yFormat === 'percent' ? `${(v * 100).toFixed(1)}%` : `${v}`),
      },
      splitLine: { show: false },
    }
  }
  return {
    type: 'category',
    data: categories,
    boundaryGap: hasBar,
    name: xLabel,
    nameTextStyle: { color: '#6f7b8a', fontSize: 11 },
    axisLabel: { color: '#6f7b8a', fontSize: 10, hideOverlap: true },
    axisLine: { lineStyle: { color: '#2a3449' } },
    axisTick: { show: false },
  }
}

/* ============================================================================
 * tooltip / dataZoom
 * ========================================================================== */

/** 轴触发 tooltip：滤掉包络带辅助序列 */
function buildTooltip(yFormat?: string): any {
  return {
    trigger: 'axis',
    axisPointer: { type: 'cross' },
    backgroundColor: 'rgba(26, 34, 54, 0.94)',
    borderColor: '#2a3449',
    textStyle: { color: '#e0e0e0', fontSize: 11 },
    formatter: (params: any) => {
      const list = (Array.isArray(params) ? params : [params]).filter(
        (p: any) => p && !String(p.seriesName ?? '').startsWith(BAND_PREFIX),
      )
      if (!list.length) return ''
      const head = list[0].axisValue ?? list[0].name ?? ''
      const body = list
        .map((p: any) => {
          const raw = Array.isArray(p.value) ? p.value[p.value.length - 1] : p.value
          return `${p.marker ?? ''}${p.seriesName}: ${formatValue(raw, yFormat)}`
        })
        .join('<br/>')
      return `${head}<br/>${body}`
    },
  }
}

/** 缩放配置 */
function buildDataZoom(zoom: TimeSeriesOptions['zoom'], xAxisIndex: number | 'all'): any[] | null {
  if (!zoom || zoom === 'none') return null
  const inside =
    zoom === 'inside' || zoom === 'both'
      ? [
          {
            type: 'inside',
            xAxisIndex,
            zoomOnMouseWheel: true,
            moveOnMouseWheel: false,
            moveOnMouseMove: true,
          },
        ]
      : []
  const slider =
    zoom === 'slider' || zoom === 'both'
      ? [
          {
            type: 'slider',
            xAxisIndex,
            bottom: 8,
            height: 18,
            handleSize: '80%',
            textStyle: { color: '#6f7b8a', fontSize: 10 },
            borderColor: '#2a3449',
            fillerColor: 'rgba(41, 98, 255, 0.1)',
            handleStyle: { color: '#2962ff' },
          },
        ]
      : []
  const out = [...inside, ...slider]
  return out.length ? out : null
}

/* ============================================================================
 * 主入口
 * ========================================================================== */

/** 把两种形态归一成面板数组 */
function normalizePanels(data: TimeSeriesData): TimeSeriesPanel[] {
  if (data.panels?.length) {
    return data.panels.map((p) => ({
      ...p,
      cols: p.cols ?? [],
      thresholds: p.thresholds ?? [],
    }))
  }
  return [
    {
      cols: data.cols ?? [],
      thresholds: data.thresholds ?? [],
      x_type: data.x_type,
      y_label: data.y_label,
      y_scale: data.y_scale,
      y_min: data.y_min,
      y_max: data.y_max,
      right_y_label: data.right_y_label,
    },
  ]
}

/** 面板是否用值轴 */
function isValueAxis(panel: TimeSeriesPanel): boolean {
  if (panel.x_type === 'value') return true
  return panel.cols.some((c) => c.x?.length)
}

/**
 * 构建时序图的 ECharts option。
 *
 * 单面板走单 grid；多面板（data.panels）走上下分屏，共享 X。
 */
export function buildTimeseriesOption(
  data: TimeSeriesData,
  opts: TimeSeriesOptions = {},
): any {
  const panels = normalizePanels(data)
  if (!panels.length || !panels.some((p) => p.cols.length)) {
    return createBaseChartOption({ animation: false, series: [] })
  }
  if (panels.length === 1) {
    return buildSinglePanel(panels[0], data, opts)
  }
  return buildMultiPanel(panels, data, opts)
}

/* ---------- 单面板 ---------- */

function buildSinglePanel(
  panel: TimeSeriesPanel,
  data: TimeSeriesData,
  opts: TimeSeriesOptions,
): any {
  const xRaw = panel.x ?? data.x ?? []
  const valueAxis = isValueAxis(panel)
  const categories = valueAxis ? undefined : formatCategories(xRaw)
  const cols = panel.cols
  const hasRight = usesRightAxis(cols, opts)
  const hasBar = cols.some((c) => (c.type ?? opts.chartType ?? 'line') === 'bar')

  const ctx: SeriesContext = {
    xRaw,
    categories,
    valueAxis,
    xAxisIndex: 0,
    leftAxisIndex: 0,
    rightAxisIndex: hasRight ? 1 : null,
    opts,
    yFormat: data.y_format,
  }

  const { series, legendNames } = buildPanelSeries(cols, ctx, panel.thresholds ?? [])

  const yAxis: any[] = [buildLeftAxis(panel, opts, data.y_format)]
  if (hasRight) {
    yAxis.push(buildRightAxis(panel.right_y_label ?? opts.secondaryAxisLabel, data.y_format))
  }

  // 买卖点标记（挂在第一条可见序列上）
  const visible = series.filter((s) => !String(s.name).startsWith(BAND_PREFIX))
  if (data.markers?.length && visible.length) {
    const markPoints: any[] = []
    for (const m of data.markers) {
      const col = cols.find((c) => c.n === m.series) ?? cols[0]
      if (!col) continue
      const value = scale(col.v, data.y_format)[m.x]
      if (value === null || value === undefined) continue
      const xv = (col.x ?? xRaw)[m.x]
      markPoints.push({
        coord: valueAxis && typeof xv === 'number' ? [xv, value] : [m.x, value],
        name: m.label ?? m.kind ?? '',
        symbol: 'triangle',
        symbolRotate: m.kind === 'sell' ? 180 : 0,
        symbolSize: 9,
        itemStyle: { color: m.kind === 'sell' ? '#ff6d00' : '#00c853' },
        label: { show: false },
      })
    }
    if (markPoints.length) {
      visible[0].markPoint = { silent: true, data: markPoints }
    }
  }

  const option: any = createBaseChartOption({
    animation: false,
    tooltip: buildTooltip(data.y_format),
    legend: {
      show: opts.legend ?? true,
      // 显式列出图例项 —— 包络带辅助序列不进图例
      data: legendNames,
      textStyle: { color: '#e0e0e0', fontSize: 11 },
      top: 0,
    },
    grid: {
      left: 52,
      right: hasRight ? 56 : 20,
      top: opts.legend ?? true ? 30 : 18,
      bottom: opts.zoom === 'slider' || opts.zoom === 'both' ? 40 : 34,
      containLabel: false,
    },
    xAxis: buildXAxis(valueAxis, categories, data.x_label, hasBar, data.y_format),
    yAxis,
    series,
  })

  const zoom = buildDataZoom(opts.zoom, 0)
  if (zoom) option.dataZoom = zoom

  const vm = buildVisualMap(cols)
  if (vm) option.visualMap = vm

  return option
}

/* ---------- 多面板 ---------- */

function buildMultiPanel(
  panels: TimeSeriesPanel[],
  data: TimeSeriesData,
  opts: TimeSeriesOptions,
): any {
  const n = panels.length
  const TOP = 12
  const BOTTOM = 7
  const GAP = 4
  const usable = 100 - TOP - BOTTOM - GAP * (n - 1)
  const panelHeight = usable / n

  const grid: any[] = []
  const xAxis: any[] = []
  const yAxis: any[] = []
  const series: any[] = []
  const titles: any[] = []
  const legendNames: string[] = []
  let axisCounter = 0
  let allCategory = true

  panels.forEach((panel, i) => {
    const xRaw = panel.x ?? data.x ?? []
    const valueAxis = isValueAxis(panel)
    if (valueAxis) allCategory = false
    const categories = valueAxis ? undefined : formatCategories(xRaw)
    const cols = panel.cols
    const hasRight = usesRightAxis(cols, opts)
    const hasBar = cols.some((c) => (c.type ?? opts.chartType ?? 'line') === 'bar')

    const xAxisIndex = i
    const leftAxisIndex = axisCounter++
    const rightAxisIndex = hasRight ? axisCounter++ : null

    const top = TOP + i * (panelHeight + GAP)
    grid.push({
      left: 56,
      right: hasRight ? 56 : 20,
      top: `${top}%`,
      height: `${panelHeight}%`,
      containLabel: false,
    })

    const xAxisItem = buildXAxis(valueAxis, categories, data.x_label, hasBar, data.y_format)
    xAxisItem.gridIndex = i
    if (i < n - 1) {
      // 上面的面板不画 X 标签，避免和下一格挤在一起
      xAxisItem.axisLabel = { ...(xAxisItem.axisLabel ?? {}), show: false }
      xAxisItem.name = undefined
    }
    xAxis.push(xAxisItem)

    const leftAxis = buildLeftAxis(panel, opts, data.y_format)
    leftAxis.gridIndex = i
    yAxis.push(leftAxis)
    if (hasRight) {
      const rightAxis = buildRightAxis(panel.right_y_label ?? opts.secondaryAxisLabel, data.y_format)
      rightAxis.gridIndex = i
      yAxis.push(rightAxis)
    }

    if (panel.title) {
      titles.push({
        text: panel.title,
        left: 56,
        top: `${Math.max(0, top - 2.4)}%`,
        textStyle: { color: '#a0aec0', fontSize: 11 },
      })
    }

    const ctx: SeriesContext = {
      xRaw,
      categories,
      valueAxis,
      xAxisIndex,
      leftAxisIndex,
      rightAxisIndex,
      opts,
      yFormat: data.y_format,
    }

    const built = buildPanelSeries(cols, ctx, panel.thresholds ?? [])
    series.push(...built.series)
    legendNames.push(...built.legendNames)
  })

  const option: any = createBaseChartOption({
    animation: false,
    tooltip: buildTooltip(data.y_format),
    legend: {
      show: opts.legend ?? true,
      data: legendNames,
      textStyle: { color: '#e0e0e0', fontSize: 11 },
      top: 0,
    },
    grid,
    xAxis,
    yAxis,
    series,
  })

  // 面板之间共享 X：鼠标联动
  if (allCategory) {
    option.tooltip = {
      ...option.tooltip,
      axisPointer: { type: 'cross', link: [{ xAxisIndex: 'all' }] },
    }
  }

  if (titles.length) option.title = titles

  const zoom = buildDataZoom(opts.zoom, 'all')
  if (zoom) option.dataZoom = zoom

  const vm = buildVisualMap(panels.flatMap((p) => p.cols))
  if (vm) option.visualMap = vm

  return option
}

/* ============================================================================
 * visualMap（散点第三维着色）
 * ========================================================================== */

/** 散点带第三维时，出一条连续色带 */
function buildVisualMap(cols: TimeSeriesColumn[]): any | null {
  const withZ = cols.find((c) => c.z?.length && c.type === 'scatter')
  if (!withZ || !withZ.z) return null

  const zs = withZ.z.filter((v) => typeof v === 'number' && Number.isFinite(v))
  if (!zs.length) return null

  return {
    dimension: 2,
    min: Math.min(...zs),
    max: Math.max(...zs),
    calculable: true,
    orient: 'vertical',
    right: 8,
    top: 'middle',
    itemWidth: 10,
    itemHeight: 90,
    textStyle: { color: '#6f7b8a', fontSize: 10 },
    inRange: { color: ['#2962ff', '#ff9800', '#ef232a'] },
  }
}
