<template>
  <div class="volatility-tab">
    <!-- 顶部控制栏 -->
    <AnalysisControlBar
      v-model:mode="mode"
      v-model:selectedStrategyId="selectedStrategyId"
      v-model:selectedMacroCountry="selectedMacroCountry"
      v-model:selectedMacroIndicator="selectedMacroIndicator"
      v-model:quickRange="state.quickRange"
      v-model:frequency="state.frequency"
      :strategy-options="strategyOptions"
      :available-securities="availableSecurities"
      :checked-symbols="checkedSymbols"
      :filtered-macro-options="filteredMacroOptions"
      :quick-ranges="QUICK_RANGES"
      :loading="loading"
      :can-analyze="canAnalyze"
      show-frequency
      @update:quickRange="setQuickRange(state.quickRange)"
      @update-date-range="updateDateRange"
      @toggle-symbol="toggleSymbol"
      @run-analysis="runAnalysis"
    >
      <template #extra-controls>
        <!-- 分析字段 (宏观模式隐藏) -->
        <div v-if="mode === 'strategy'" class="field-selector">
          <label>字段:</label>
          <select v-model="state.field" class="select-small">
            <option value="close">C 收盘价</option>
            <option value="open">O 开盘价</option>
            <option value="high">H 最高价</option>
            <option value="low">L 最低价</option>
            <option value="volume">V 成交量</option>
          </select>
        </div>

        <!-- 包络带窗口 -->
        <div class="band-window-selector">
          <label>包络窗口:</label>
          <select v-model.number="state.bandWindow" class="select-small">
            <option :value="10">10天</option>
            <option :value="20">20天</option>
            <option :value="30">30天</option>
            <option :value="60">60天</option>
          </select>
        </div>
      </template>
    </AnalysisControlBar>

    <!-- 分析结果 -->
    <div v-if="state.result" class="results">
      <!-- 单标的分析 -->
      <section v-if="state.symbols.length >= 1" class="section">
        <div class="section-header">
          <h3 class="section-title">单标的分析</h3>
          <div v-if="state.symbols.length > 1" class="symbol-selector-inline">
            <label>当前标的:</label>
            <select v-model="currentSymbolIndex" class="select-small">
              <option v-for="(sym, idx) in state.symbols" :key="sym.symbol" :value="idx">
                {{ sym.symbol }}
              </option>
            </select>
          </div>
        </div>

        <div class="chart-grid">
          <div class="chart-card half">
            <div class="chart-title">滚动波动率</div>
            <div class="chart-body">
              <TimeseriesView :data="rollingVolData" :params="{ smooth: true }" />
            </div>
          </div>
          <div class="chart-card half">
            <div class="chart-title">
              收益率分布
              <select v-model="selectedDist" class="select-small">
                <option value="normal">正态</option>
                <option value="t">t 分布</option>
                <option value="laplace">Laplace</option>
                <option value="all">全部对比</option>
              </select>
            </div>
            <div class="chart-body">
              <TimeseriesView :data="distributionData" />
            </div>
          </div>
        </div>

        <div class="chart-grid">
          <div class="chart-card full">
            <div class="chart-title">
              价格与波动率包络带
              <!-- 预测源选择（仅当任一预测可用时显示） -->
              <select
                v-if="currentSingleResult?.forecast_returns?.has_autocorrelation ||
                     currentSingleResult?.forecast_vol?.has_autocorrelation"
                v-model="forecastSourceMap[currentSymbolKey]"
                class="select-small"
              >
                <option value="returns" v-if="currentSingleResult?.forecast_returns?.has_autocorrelation">
                  预测: 收益率 AR({{ currentSingleResult.forecast_returns.order_p }})
                </option>
                <option value="vol" v-if="currentSingleResult?.forecast_vol?.has_autocorrelation">
                  预测: 波动率 AR({{ currentSingleResult.forecast_vol.order_p }})
                </option>
              </select>
            </div>
            <div class="chart-body tall">
              <TimeseriesView :data="priceBandData" :params="priceBandParams" />
            </div>
          </div>
        </div>

        <div class="chart-grid">
          <div class="chart-card half">
            <div class="chart-title">波动率聚集</div>
            <div class="chart-body">
              <TimeseriesView :data="clusteringData" />
            </div>
          </div>
          <div class="chart-card half">
            <div class="chart-title">|收益率| ACF</div>
            <div class="chart-body">
              <TimeseriesView :data="acfData" />
            </div>
          </div>
        </div>

        <div class="chart-grid">
          <div class="chart-card full">
            <MetricsCard :data="currentSingleResult" />
          </div>
        </div>
      </section>

      <!-- 多标的关联分析 -->
      <section v-if="state.symbols.length >= 2" class="section">
        <h3 class="section-title">多标的关联分析</h3>

        <div class="chart-grid">
          <div class="chart-card full" :style="correlationCardStyle">
            <div class="chart-title">相关性热力图</div>
            <div class="chart-body">
              <MatrixView :data="correlationData" :show-filter="true" />
            </div>
          </div>
        </div>

        <div class="chart-grid">
          <div class="chart-card half">
            <div class="chart-title">各标的年化波动率</div>
            <div class="chart-body">
              <TimeseriesView :data="comparisonData" />
            </div>
          </div>
          <div class="chart-card half">
            <CovarianceEigenChart :data="state.result.multi" />
          </div>
        </div>

        <!-- Marchenko-Pastur 信号/噪声分解 -->
        <div class="chart-grid">
          <div class="chart-card half">
            <div class="chart-title">经验谱 vs MP 理论分布</div>
            <div class="chart-body">
              <TimeseriesView :data="mpDensityData" />
            </div>
          </div>
          <div class="chart-card half">
            <div class="chart-title">Scree Plot（特征值降序）</div>
            <div class="chart-body">
              <TimeseriesView :data="mpScreeData" />
            </div>
          </div>
        </div>

        <!-- 谱指标 m+/m- 时间序列 -->
        <div v-if="spectrumIndicators" class="chart-grid">
          <div class="chart-card full">
            <div class="chart-title">谱指标 m⁺/m⁻ 时间序列</div>
            <div class="chart-body tall">
              <TimeseriesView :data="spectrumData" />
            </div>
          </div>
        </div>

        <!-- 滚动 RMT 分析 -->
        <div v-if="spectrumIndicators" class="chart-grid">
          <div class="chart-card full">
            <div class="chart-title">滚动 RMT 分析</div>
            <div class="chart-body tall">
              <TimeseriesView :data="rollingRmtData" />
            </div>
          </div>
        </div>

        <!-- 多资产预测外推 -->
        <div v-if="state.result?.multi?.multi_forecast?.horizon" class="chart-grid">
          <div class="chart-card half">
            <div class="chart-title">预测相关矩阵</div>
            <div class="chart-body">
              <MatrixView :data="forecastCorrelationData" :show-filter="false" />
            </div>
          </div>
          <div class="chart-card half">
            <div class="chart-title">预测波动率对比</div>
            <div class="chart-body">
              <TimeseriesView :data="forecastComparisonData" />
            </div>
          </div>
        </div>
      </section>
    </div>

    <!-- 空状态 -->
    <div v-else class="empty-state">
      <div class="empty-content">
        <div class="empty-icon">📊</div>
        <div class="empty-text">请添加标的并点击「开始分析」</div>
      </div>
    </div>
  </div>
</template>

<script setup lang="ts">
import { ref, computed, watch } from 'vue'
import { useVolatilityState, useVolatilityData } from './index'
import { useStrategySecurities } from '../shared/composables/useStrategySecurities'
import { useMacroIndicators } from '../shared/composables/useMacroIndicators'
import AnalysisControlBar from '../shared/AnalysisControlBar.vue'
import TimeseriesView from '../charts/TimeseriesView.vue'
import MatrixView from '../charts/MatrixView.vue'
import MetricsCard from './charts/MetricsCard.vue'
import CovarianceEigenChart from './charts/CovarianceEigenChart.vue'
import {
  fitDistribution,
  type DistributionType,
} from '@/lib/math/distribution'
import { histogramCounts } from '@/lib/math/statistics'
import {
  cumulativeVarianceRatio,
  mpPdf,
  mpStats,
  spectrumRatio,
} from '@/lib/math/matrix'
import type { TimeSeriesColumn, TimeSeriesData } from '@/lib/charts/options/timeseries'

const { state, QUICK_RANGES, removeSymbol, setQuickRange } = useVolatilityState()
const { fetchVolatility } = useVolatilityData()
const {
  strategyOptions,
  selectedStrategyId,
  availableSecurities,
  checkedSymbols,
  loading: securitiesLoading,
  loadSecuritiesForStrategy,
  toggleSymbol,
} = useStrategySecurities()
const { macroOptionsByCountry } = useMacroIndicators()

// === 模式切换 ===
type AnalysisMode = 'strategy' | 'macro'
const mode = ref<AnalysisMode>('strategy')
const selectedMacroCountry = ref('china')
const selectedMacroIndicator = ref('')
const selectedSymbolForAdd = ref('')

const filteredMacroOptions = computed(() =>
  macroOptionsByCountry.value[selectedMacroCountry.value] || []
)

const analysisLoading = ref(false)
const loading = computed(() => securitiesLoading.value || analysisLoading.value)

// 是否可以执行分析
const canAnalyze = computed(() => {
  if (loading.value) return false
  if (mode.value === 'macro') {
    return !!selectedMacroIndicator.value
  }
  return state.symbols.length > 0
})

function switchMode(newMode: AnalysisMode) {
  mode.value = newMode
  // 清空旧模式的状态
  if (newMode === 'strategy') {
    selectedMacroIndicator.value = ''
    state.symbols = []
    selectedSymbolForAdd.value = ''
  } else {
    selectedStrategyId.value = ''
    availableSecurities.value = []
    checkedSymbols.value = new Set()
    state.symbols = []
    selectedSymbolForAdd.value = ''
    // 默认选中第一个指标
    const opts = filteredMacroOptions.value
    if (opts.length > 0) {
      selectedMacroIndicator.value = opts[0].indicator
    }
  }
}

function onMacroCountryChange() {
  selectedMacroIndicator.value = ''
  const opts = filteredMacroOptions.value
  if (opts.length > 0) {
    selectedMacroIndicator.value = opts[0].indicator
  }
}

function onStrategyChange() {
  if (selectedStrategyId.value) {
    loadSecuritiesForStrategy(selectedStrategyId.value)
  } else {
    availableSecurities.value = []
    checkedSymbols.value = new Set()
    state.symbols = []
    selectedSymbolForAdd.value = ''
  }
}

function onSymbolSelect() {
  if (selectedSymbolForAdd.value && !state.symbols.some(s => s.symbol === selectedSymbolForAdd.value)) {
    state.symbols.push({ symbol: selectedSymbolForAdd.value })
    selectedSymbolForAdd.value = '' // 清空选择
  }
}

// 监听勾选变化，同步到 state.symbols
watch(checkedSymbols, (next) => {
  if (mode.value !== 'strategy') return
  const current = new Set(state.symbols.map(s => s.symbol))
  const toAdd = Array.from(next).filter(c => !current.has(c))
  const toRemove = Array.from(current).filter(c => !next.has(c))

  for (const code of toAdd) {
    state.symbols.push({ symbol: code })
  }
  state.symbols = state.symbols.filter(s => next.has(s.symbol))
}, { deep: false })

// 监听宏观指标选择变化
watch([selectedMacroCountry, selectedMacroIndicator], ([country, indicator]) => {
  if (mode.value !== 'macro' || !indicator) {
    return
  }
  const macroSymbol = `${country}/${indicator}`
  state.symbols = [{ symbol: macroSymbol }]
})

// 监听策略 ID 变化，自动加载标的
watch(selectedStrategyId, (newId) => {
  if (newId) {
    loadSecuritiesForStrategy(newId)
  } else {
    availableSecurities.value = []
    checkedSymbols.value = new Set()
    state.symbols = []
  }
})

function updateDateRange(value: string, type: 'start' | 'end') {
  if (state.dateRange) {
    state.dateRange = type === 'start'
      ? [value, state.dateRange[1]]
      : [state.dateRange[0], value]
  }
}

// === 当前选中的单标的结果 ===
const currentSymbolIndex = ref(0)

const currentSymbolKey = computed(() => {
  return state.symbols[currentSymbolIndex.value]?.symbol || ''
})

const currentSingleResult = computed(() => {
  if (!state.result?.single) return null
  return state.result.single[currentSymbolKey.value] ?? null
})

const dates = computed(() => state.result?.dates ?? [])

/* ---------- 各图数据 ---------- */

const rollingVolData = computed<TimeSeriesData>(() => {
  const s = currentSingleResult.value
  if (!s) return { x: [], cols: [] }
  const rolling = s.rolling_vol ?? {}
  const minLen = Math.min(...state.windows.map((w) => rolling[w]?.length ?? 0))
  return {
    x: dates.value.slice(-minLen),
    cols: state.windows.map((w) => ({
      n: `${w}日滚动`,
      v: (rolling[w] ?? []).slice(-minLen),
    })),
    y_label: '年化波动率',
    y_format: 'percent',
  }
})

const selectedDist = ref<DistributionType | 'all'>('normal')

const distributionData = computed<TimeSeriesData>(() => {
  const s = currentSingleResult.value
  const returns = s?.returns ?? []
  if (!returns.length) return { x: [], cols: [] }

  const n = returns.length
  const bins = Math.min(50, Math.max(20, Math.ceil(Math.sqrt(n))))
  const min = Math.min(...returns)
  const max = Math.max(...returns)
  const binWidth = (max - min || 1) / bins

  // 直方图（X 用百分数展示）
  const centers: number[] = []
  const counts: number[] = []
  for (let i = 0; i < bins; i++) {
    const low = min + i * binWidth
    centers.push((low + binWidth / 2) * 100)
    const count = returns.filter((r) =>
      i === bins - 1 ? r >= low && r <= low + binWidth : r >= low && r < low + binWidth,
    ).length
    counts.push(count)
  }

  const cols: TimeSeriesColumn[] = [{ n: '频数', type: 'bar', x: centers, v: counts }]
  const types: DistributionType[] =
    selectedDist.value === 'all' ? ['normal', 't', 'laplace'] : [selectedDist.value]
  const colors: Record<DistributionType, string> = {
    normal: '#ff9800',
    t: '#e91e63',
    laplace: '#00c853',
  }
  for (const t of types) {
    const fit = fitDistribution(returns, t)
    cols.push({
      n: `${fit.label}拟合`,
      type: 'line',
      x: centers,
      v: centers.map((c) => fit.pdf(c / 100) * n * binWidth),
      color: colors[t],
    })
  }

  return { x: centers, cols, x_label: '收益率 (%)', y_label: '频数' }
})

/** 每标的独立的预测源选择 */
const forecastSourceMap = ref<Record<string, string>>({})

const currentForecast = computed(() => {
  const sr = currentSingleResult.value
  if (!sr) return null
  const source = forecastSourceMap.value[currentSymbolKey.value] || 'returns'
  return source === 'returns' ? sr.forecast_returns : sr.forecast_vol
})

// 当切换标的时，初始化默认预测源
watch(currentSymbolKey, (key) => {
  if (key && !forecastSourceMap.value[key]) {
    const sr = state.result?.single?.[key]
    forecastSourceMap.value[key] = sr?.forecast_returns?.has_autocorrelation ? 'returns' : 'vol'
  }
})

const priceBandData = computed<TimeSeriesData>(() => {
  const s = currentSingleResult.value
  if (!s?.prices) return { x: [], cols: [] }

  const skip = Math.max(0, state.bandWindow - 1)
  const prices = s.prices.slice(skip)
  const upper = (s.upper_2sigma ?? []).slice(skip)
  const lower = (s.lower_2sigma ?? []).slice(skip)
  const x = dates.value.slice(skip)

  const cols: TimeSeriesColumn[] = [
    { n: '±2σ 上沿', v: upper, color: '#ef232a', dash: true },
    { n: '±2σ 下沿', v: lower, color: '#ef232a', dash: true, fill_to: '±2σ 上沿' },
    { n: '价格', v: prices, color: '#2962ff' },
  ]

  const fc = currentForecast.value
  const last = prices[prices.length - 1]
  if (fc?.has_autocorrelation && fc.forecast_values?.length && last) {
    const fcPrices = fc.forecast_values.map((v) => last * (1 + v))
    cols.push({ n: '预测价格', v: [...prices, ...fcPrices], color: '#2962ff', dash: true })
    return {
      x: [...x, ...fcPrices.map((_, i) => `预测+${i + 1}`)],
      cols,
      thresholds: [{ value: prices.length - 1, axis: 'x', label: '预测起点', color: '#999' }],
      y_label: '价格',
    }
  }

  return { x, cols, y_label: '价格' }
})

/** 包络带用红色淡填充，并支持缩放 */
const priceBandParams = computed(() => ({
  zoom: 'both' as const,
  band_color: 'rgba(239, 35, 42, 0.08)',
}))

const clusteringData = computed<TimeSeriesData>(() => {
  const s = currentSingleResult.value
  if (!s) return { x: [], cols: [] }
  const abs = s.abs_returns ?? []
  return {
    x: [],
    cols: [
      {
        n: '波动率聚集',
        type: 'scatter',
        x: (s.volumes ?? []).map((v) => v ?? 0),
        v: abs,
        z: abs.map((_, i) => i),
      },
    ],
    x_label: '成交量',
    y_label: '|收益率|',
  }
})

const acfData = computed<TimeSeriesData>(() => {
  const s = currentSingleResult.value
  if (!s) return { x: [], cols: [] }
  const acf = s.abs_returns_acf ?? []
  const n = s.returns?.length ?? 0
  const ci = n > 0 ? 1.96 / Math.sqrt(n) : 0
  return {
    x: acf.map((_, i) => i),
    cols: [{ n: '|收益率| ACF', type: 'bar', v: acf }],
    thresholds: [
      { value: ci, label: `+${ci.toFixed(3)}`, color: '#ef232a' },
      { value: -ci, label: `-${ci.toFixed(3)}`, color: '#ef232a' },
    ],
    y_label: 'ACF',
    y_min: -1,
    y_max: 1,
  }
})

/* ---------- 多标的 ---------- */

const multiSymbols = computed(() => state.result?.symbols ?? [])

const correlationData = computed(() => ({
  rows: multiSymbols.value,
  cols: multiSymbols.value,
  values: state.result?.multi?.correlation_matrix ?? [],
  diverging: true,
}))

/** 标的多时热力图卡片需要更高 */
const correlationCardStyle = computed<Record<string, string>>(() => {
  const style: Record<string, string> = {}
  const n = multiSymbols.value.length
  if (n > 10) {
    style.height = `${Math.max(350, n * 16 + 100)}px`
  }
  return style
})

const comparisonData = computed<TimeSeriesData>(() => ({
  x: multiSymbols.value,
  cols: [
    {
      n: '年化波动率',
      type: 'bar',
      v: (state.result?.multi?.annual_volatility ?? []).map((v) => v * 100),
      u: '%',
    },
  ],
  y_label: '年化波动率 (%)',
}))

const mpDensityData = computed<TimeSeriesData>(() => {
  const multi = state.result?.multi
  if (!multi) return { x: [], cols: [] }
  const evals = (multi.eigenvalues ?? []).filter((v) => v > 0)
  const stats = mpStats(evals, multi.num_observations ?? 0)
  if (stats.n < 3 || stats.q <= 1) return { x: [], cols: [] }

  // 经验谱直方图
  const maxVal = Math.max(...evals) * 1.1
  const minVal = Math.max(0, Math.min(...evals) * 0.9)
  const nBins = Math.min(30, Math.max(10, Math.ceil(Math.sqrt(evals.length))))
  const binWidth = (maxVal - minVal) / nBins
  const counts = new Array(nBins).fill(0)
  const centers: number[] = []
  for (let i = 0; i < nBins; i++) centers.push(minVal + (i + 0.5) * binWidth)
  for (const v of evals) {
    const idx = Math.min(Math.floor((v - minVal) / binWidth), nBins - 1)
    if (idx >= 0) counts[idx]++
  }
  const density = counts.map((b) => b / (evals.length * binWidth))

  // 理论 PDF
  const pdfX: number[] = []
  const pdfY: number[] = []
  for (let i = 0; i <= 200; i++) {
    const x = stats.lambdaMinus + ((stats.lambdaPlus - stats.lambdaMinus) * i) / 200
    pdfX.push(x)
    pdfY.push(mpPdf(x, stats.q))
  }

  return {
    x: centers,
    cols: [
      { n: '经验密度', type: 'bar', x: centers, v: density },
      { n: 'MP 理论 PDF', type: 'line', x: pdfX, v: pdfY, color: '#ff9800' },
    ],
    thresholds: [
      { value: stats.lambdaPlus, axis: 'x', label: `λ₊=${stats.lambdaPlus.toFixed(4)}`, color: '#ef232a' },
      { value: stats.lambdaMinus, axis: 'x', label: `λ₋=${stats.lambdaMinus.toFixed(4)}`, color: '#ff9800' },
    ],
    x_label: '特征值',
    y_label: '密度',
  }
})

const mpScreeData = computed<TimeSeriesData>(() => {
  const multi = state.result?.multi
  if (!multi) return { x: [], cols: [] }
  const evals = (multi.eigenvalues ?? []).filter((v) => v > 0)
  if (!evals.length) return { x: [], cols: [] }
  const stats = mpStats(evals, multi.num_observations ?? 0)

  return {
    x: evals.map((_, i) => `${i + 1}`),
    cols: [
      { n: '特征值', type: 'bar', v: evals },
      {
        n: '累积方差占比',
        type: 'line',
        v: cumulativeVarianceRatio(evals),
        axis: 'right',
        color: '#00c853',
      },
    ],
    thresholds: [
      { value: stats.lambdaPlus, label: `λ₊=${stats.lambdaPlus.toFixed(4)}`, color: '#ef232a' },
      { value: stats.lambdaMinus, label: `λ₋=${stats.lambdaMinus.toFixed(4)}`, color: '#ff9800' },
    ],
    y_label: 'λ (log)',
    y_scale: 'log',
    right_y_label: '累积方差 (%)',
  }
})

const spectrumIndicators = computed(() => state.result?.multi?.spectrum_indicators ?? null)

const spectrumData = computed<TimeSeriesData>(() => {
  const spec = spectrumIndicators.value
  if (!spec) return { x: [], panels: [] }
  return {
    x: spec.dates ?? [],
    panels: [
      {
        title: 'm⁺ / m⁻（界外特征值个数）',
        cols: [
          { n: 'm⁻ (下界外)', v: spec.m_minus ?? [], color: '#ef232a' },
          { n: 'm⁺ (上界外)', v: spec.m_plus ?? [], color: '#2962ff' },
        ],
        y_label: 'm⁺ / m⁻',
        y_min: 0,
      },
      {
        title: 'm⁻/n 比率',
        cols: [
          {
            n: 'm⁻/n 比率',
            v: spectrumRatio(spec.m_minus ?? [], spec.n_effective ?? []),
            color: '#ff9800',
          },
        ],
        thresholds: [{ value: 0.5, label: '预警 0.5', color: '#ef232a' }],
        y_label: 'm⁻/n',
        y_min: 0,
        y_max: 1,
      },
    ],
  }
})

const rollingRmtData = computed<TimeSeriesData>(() => {
  const spec = spectrumIndicators.value
  if (!spec) return { x: [], panels: [] }
  return {
    x: spec.dates ?? [],
    panels: [
      {
        title: 'm⁻/n 比率',
        cols: [
          {
            n: 'm⁻/n 比率',
            v: spectrumRatio(spec.m_minus ?? [], spec.n_effective ?? []),
            color: '#ef232a',
          },
        ],
        thresholds: [{ value: 0.5, label: '预警 0.5', color: '#ef232a' }],
        y_label: 'm⁻/n',
        y_min: 0,
        y_max: 1,
      },
      {
        title: '信号方差占比',
        cols: [
          {
            n: '信号方差占比',
            v: (spec.signal_var_ratio ?? []).map((v) => v * 100),
            u: '%',
            color: '#2962ff',
          },
        ],
        y_label: '信号方差 (%)',
        y_min: 0,
        y_max: 100,
      },
      {
        title: 'λ_max/λ₊ 倍数',
        cols: [{ n: 'λ_max/λ₊', v: spec.lambda_max_ratio ?? [], color: '#00c853' }],
        thresholds: [{ value: 1, label: '基准 1.0', color: '#999' }],
        y_label: 'λ_max/λ₊',
        y_min: 0,
      },
    ],
  }
})

const multiForecast = computed(() => state.result?.multi?.multi_forecast ?? null)

const forecastComparisonData = computed<TimeSeriesData>(() => ({
  x: multiForecast.value?.symbols ?? [],
  cols: [
    {
      n: '年化波动率',
      type: 'bar',
      v: (multiForecast.value?.forecast_volatilities ?? []).map((v) => v * 100),
      u: '%',
    },
  ],
  y_label: '年化波动率 (%)',
}))

const forecastCorrelationData = computed(() => {
  const fc = multiForecast.value
  if (!fc) return { rows: [], cols: [], values: [] }
  const symbols = fc.symbols ?? []
  return {
    rows: symbols,
    cols: symbols,
    values: fc.forecast_corr ?? [],
    diverging: true,
  }
})

async function runAnalysis() {
  if (!state.dateRange || state.symbols.length === 0) return

  analysisLoading.value = true
  try {
    const symbols = state.symbols.map(s => s.symbol)
    const [start_date, end_date] = state.dateRange
    const field = mode.value === 'macro' ? 'value' : (state.field || 'close')

    const result = await fetchVolatility(symbols, start_date, end_date, state.windows, field, 'none', state.bandWindow, state.frequency)
    if (result) {
      state.result = result
    }
  } finally {
    analysisLoading.value = false
  }
}
</script>

<style scoped>
.volatility-tab {
  display: flex;
  flex-direction: column;
  height: 100%;
  background: #1a2236;
  color: #e0e0e0;
}

/* 包络带窗口选择器（VolatilityTab 独有） */
.band-window-selector {
  display: flex;
  align-items: center;
  gap: 6px;
}

.band-window-selector label {
  font-size: 12px;
  color: #999;
  white-space: nowrap;
}

/* 字段选择器（VolatilityTab 独有） */
.field-selector {
  display: flex;
  align-items: center;
  gap: 6px;
}

.field-selector label {
  font-size: 12px;
  color: #999;
  white-space: nowrap;
}

/* 通用 select-small 和按钮样式（被 extra-controls 插槽使用） */
.select-small {
  padding: 4px 8px;
  background: rgba(26, 34, 54, 0.8);
  border: 1px solid rgba(74, 85, 104, 0.3);
  border-radius: 4px;
  color: #e0e0e0;
  font-size: 12px;
  outline: none;
  cursor: pointer;
}

.select-small:focus {
  border-color: rgba(41, 98, 255, 0.5);
}

.select-small option {
  background: #1a2236;
  color: #e0e0e0;
}

.results {
  flex: 1;
  overflow: auto;
  padding: 16px;
  min-height: 0;
}

.section {
  margin-bottom: 24px;
}

.section-header {
  display: flex;
  align-items: center;
  justify-content: space-between;
  margin-bottom: 12px;
}

.symbol-selector-inline {
  display: flex;
  align-items: center;
  gap: 6px;
}

.symbol-selector-inline label {
  font-size: 12px;
  color: #999;
  white-space: nowrap;
}

.section-title {
  margin: 0;
  font-size: 16px;
  color: #e0e0e0;
  font-weight: 600;
  padding-left: 12px;
  border-left: 3px solid #2962ff;
}

.chart-grid {
  display: flex;
  gap: 16px;
  margin-bottom: 16px;
}

.chart-card {
  display: flex;
  flex-direction: column;
  background: rgba(26, 34, 54, 0.5);
  border: 1px solid rgba(74, 85, 104, 0.2);
  border-radius: 8px;
  padding: 12px;
  height: 350px;
  overflow: hidden;
}

.chart-card.half {
  flex: 1;
  min-width: 0;
}

.chart-card.full {
  flex: 1 1 100%;
  min-width: 0;
  height: 420px;
}

.chart-title {
  display: flex;
  align-items: center;
  gap: 8px;
  font-size: 13px;
  color: #e0e0e0;
  font-weight: 600;
  margin-bottom: 8px;
  flex-shrink: 0;
}

.chart-body {
  flex: 1;
  min-height: 0;
}

.empty-state {
  flex: 1;
  display: flex;
  align-items: center;
  justify-content: center;
}

.empty-content {
  text-align: center;
  color: #999;
}

.empty-icon {
  font-size: 48px;
  margin-bottom: 12px;
}

.empty-text {
  font-size: 14px;
}

@media (max-width: 1200px) {
  .chart-grid {
    flex-direction: column;
  }
  .chart-card.half {
    min-height: 250px;
  }
}
</style>
