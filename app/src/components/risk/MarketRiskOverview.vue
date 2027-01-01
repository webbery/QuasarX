<template>
  <div class="market-risk-overview">
    <div class="header">
      <h3><i class="fas fa-globe"></i> 市场风险概览</h3>
      <el-select v-model="model" placeholder="选择市场" class="market-select" size="default">
        <el-option label="A股" value="astock" />
        <el-option label="期货" value="future" />
        <el-option label="期权" value="option" />
        <el-option label="美股" value="usstock" />
      </el-select>
    </div>
    <div class="cards">
      <!-- 市场指数卡片 -->
      <div class="risk-card">
        <div class="card-icon"><i class="fas fa-chart-line"></i></div>
        <div class="card-label">{{ props.data.indexName }}</div>
        <div class="card-value">{{ (props.data.indexValue ?? 0).toFixed(2) }}</div>
        <div class="card-change" :class="(props.data.changePercent ?? 0) >= 0 ? 'up' : 'down'">
          <i :class="(props.data.changePercent ?? 0) >= 0 ? 'fas fa-caret-up' : 'fas fa-caret-down'"></i>
          {{ (props.data.changePercent ?? 0) >= 0 ? '+' : '' }}{{ (props.data.changePercent ?? 0).toFixed(2) }}%
        </div>
      </div>
      <!-- 波动率卡片 -->
      <div class="risk-card">
        <div class="card-icon"><i class="fas fa-wave-square"></i></div>
        <div class="card-label">波动率</div>
        <div class="card-value">{{ (props.data.volatility ?? 0).toFixed(2) }}</div>
        <div class="card-sub">IV Index</div>
      </div>
      <!-- 涨跌统计卡片 -->
      <div class="risk-card">
        <div class="card-icon"><i class="fas fa-balance-scale"></i></div>
        <div class="card-label">上证涨跌统计</div>
        <div class="card-value">
          <span class="up">{{ props.data.advanceCount > 0 ? props.data.advanceCount : '--' }}</span>
          /
          <span class="down">{{ props.data.declineCount > 0 ? props.data.declineCount : '--' }}</span>
        </div>
        <div class="card-sub">
          上涨 / 下跌
          <span v-if="latestDate" class="sub-date">· {{ latestDate }}</span>
          <span v-if="staleLag > 0" class="sub-stale">滞后 {{ staleLag }} 天</span>
        </div>

        <!-- 系统性相关 ρ -->
        <div v-if="!isAstock" class="systemic-note">该口径仅覆盖上证综指成分股</div>
        <div v-else class="systemic">
          <template v-if="systemic">
            <div class="systemic-head">
              <span class="systemic-label">
                系统性相关 ρ
                <i class="fas fa-circle-info info-icon" :title="RHO_TOOLTIP"></i>
              </span>
              <span class="rho-chip" :style="{ background: rhoColor, color: rhoTextColor }">
                {{ rhoValue.toFixed(3) }}
              </span>
            </div>
            <!-- 刻度条：白→黄→红，标记当前水平 -->
            <div class="risk-scale">
              <div class="risk-scale-track"></div>
              <div class="risk-scale-marker" :style="{ left: rhoLevelPct }"></div>
            </div>
            <div class="systemic-foot">
              <span class="risk-level" :style="{ color: rhoColor }">{{ rhoLabel }}风险</span>
              <span class="systemic-meta">
                近1年 {{ percentile1y }}% 分位
                <template v-if="systemicError">· 刷新失败</template>
              </span>
            </div>
          </template>
          <div v-else-if="status === 'error'" class="systemic-note error">{{ systemicError }}</div>
          <div v-else class="systemic-note">
            <i class="fas fa-spinner fa-spin"></i> 计算中…
          </div>
        </div>
      </div>
      <!-- 市场情绪卡片 -->
      <div class="risk-card">
        <div class="card-icon"><i class="fas fa-brain"></i></div>
        <div class="card-label">市场情绪</div>
        <template v-if="sentiment">
          <div class="card-value">{{ sentiment.latest.index.toFixed(1) }}</div>
          <div class="card-sub" :style="{ color: sentimentTone }">
            {{ sentiment.label }}
            <span v-if="sentiment.latest.date" class="sub-date">· {{ sentiment.latest.date }}</span>
          </div>
          <div class="sentiment-bar">
            <div class="sentiment-fill" :style="{ width: sentiment.latest.index + '%' }"></div>
          </div>
        </template>
        <div v-else-if="sentimentStatus === 'error'" class="sentiment-note error">{{ sentimentError }}</div>
        <div v-else class="sentiment-note">
          <i class="fas fa-spinner fa-spin"></i> {{ sentimentStatus === 'loading' ? '构建情绪面板…' : '计算中…' }}
        </div>
        <div v-if="!isAstock" class="systemic-note">该口径仅覆盖上证综指成分股</div>
      </div>
    </div>
  </div>
</template>

<script setup lang="ts">
import { computed, onMounted, onBeforeUnmount } from 'vue'
import { useQuoteStore } from '@/stores/quoteStore'
import type { MarketType, MarketRiskData } from './types/risk'
import { rhoToLevel, levelToColor, levelToLabel, contrastText, RISK_SCALE_GRADIENT } from './utils/riskColor'
import { sentimentColor } from './utils/sentimentLabel'

const props = defineProps<{
  marketType: MarketType
  data: MarketRiskData
}>()

const emit = defineEmits<{
  'update:marketType': [value: MarketType]
}>()

const model = computed({
  get: () => props.marketType,
  set: (v: MarketType) => emit('update:marketType', v),
})

// 系统性相关 ρ 的口径说明
const RHO_TOOLTIP =
  '系统性相关 ρ(τ•)：按 Hansen & Zheng (2026)《Systemic Correlation by Simple Counting》，' +
  '只统计成分股当日涨跌家数即可算，无需波动率模型。值越高说明个股越同步、分散化越失效，系统性风险越高。'

const isAstock = computed(() => props.marketType === 'astock')
const systemic = computed(() => props.data.systemic ?? null)
const status = computed(() => props.data.systemicStatus ?? 'idle')
const systemicError = computed(() => props.data.systemicError || '')

const rhoValue = computed(() => systemic.value?.latest.rho ?? 0)
const rhoLevel = computed(() => rhoToLevel(rhoValue.value))
const rhoColor = computed(() => levelToColor(rhoLevel.value))
const rhoTextColor = computed(() => contrastText(rhoColor.value))
const rhoLabel = computed(() => levelToLabel(rhoLevel.value))
const rhoLevelPct = computed(() => `${(rhoLevel.value * 100).toFixed(1)}%`)
const percentile1y = computed(() => systemic.value?.percentile1y ?? 0)
const latestDate = computed(() => systemic.value?.latest.date ?? '')
const staleLag = computed(() => {
  const freshness = systemic.value?.freshness
  return freshness?.stale ? freshness.lag_days : 0
})

// 市场情绪指数
const sentiment = computed(() => props.data.sentiment ?? null)
const sentimentStatus = computed(() => props.data.sentimentStatus ?? 'idle')
const sentimentError = computed(() => props.data.sentimentError || '')
const sentimentTone = computed(() =>
  sentiment.value ? sentimentColor(sentiment.value.latest.index) : '',
)

// 沪深300指数实时价格 — 从 quoteStore 订阅，用于 IV Index 计算
const quoteStore = useQuoteStore()
const hs300Quote = computed(() => quoteStore.getQuote('SH000300'))
/** 沪深300当前价格，供外部组件或后续IV计算使用 */
const hs300Price = computed(() => hs300Quote.value.lastPrice)

onMounted(() => {
  quoteStore.subscribe('SH000300')
})

onBeforeUnmount(() => {
  quoteStore.unsubscribe('SH000300')
})
</script>

<style scoped lang="scss">
.market-risk-overview {
  background: var(--panel-bg);
  border: 1px solid var(--border);
  border-radius: 10px;
  padding: 20px;
  box-shadow: 0 4px 12px rgba(0, 0, 0, 0.15);

  .header {
    display: flex;
    justify-content: space-between;
    align-items: center;
    margin-bottom: 16px;

    h3 {
      margin: 0;
      font-size: 18px;
      color: var(--text);
      font-weight: 600;

      i {
        margin-right: 8px;
        color: var(--primary);
      }
    }

    .market-select {
      width: 140px;
    }
  }

  .cards {
    display: grid;
    grid-template-columns: repeat(4, 1fr);
    gap: 16px;
  }
}

.risk-card {
  background: var(--darker-bg);
  border: 1px solid var(--border);
  border-radius: 10px;
  padding: 20px;
  text-align: center;
  transition: all 0.2s;

  &:hover {
    box-shadow: 0 4px 12px rgba(0, 0, 0, 0.2);
    border-color: var(--primary);
  }

  .card-icon {
    font-size: 24px;
    color: var(--primary);
    margin-bottom: 8px;
  }

  .card-label {
    font-size: 13px;
    color: var(--text-secondary);
    margin-bottom: 6px;
    text-transform: uppercase;
    letter-spacing: 0.5px;
  }

  .card-value {
    font-size: 28px;
    font-weight: 700;
    margin: 8px 0;
    color: var(--text);
  }

  .card-change {
    font-size: 15px;
    font-weight: 600;

    &.up {
      color: var(--secondary); // A股涨=绿
    }

    &.down {
      color: #ff5252; // A股跌=红
    }
  }

  .card-sub {
    font-size: 12px;
    color: var(--text-secondary);
    margin-top: 6px;
  }

  .sub-date {
    opacity: 0.75;
  }

  .sub-stale {
    margin-left: 6px;
    color: #ff8a80;
  }

  .up {
    color: var(--secondary);
  }

  .down {
    color: #ff5252;
  }

  .sentiment-bar {
    height: 6px;
    background: var(--border);
    border-radius: 3px;
    margin-top: 12px;
    overflow: hidden;

    .sentiment-fill {
      height: 100%;
      border-radius: 3px;
      background: linear-gradient(90deg, var(--secondary) 0%, var(--accent) 50%, #ff5252 100%);
      transition: width 0.5s ease;
    }
  }

  .sentiment-note {
    margin-top: 12px;
    font-size: 12px;
    color: var(--text-secondary);
  }

  .sentiment-note.error {
    color: #ff8a80;
    word-break: break-all;
  }

  /* 系统性相关 ρ */
  .systemic {
    margin-top: 14px;
    padding-top: 12px;
    border-top: 1px solid var(--border);
  }

  .systemic-head {
    display: flex;
    align-items: center;
    justify-content: space-between;
    gap: 8px;
  }

  .systemic-label {
    font-size: 12px;
    color: var(--text-secondary);
    display: flex;
    align-items: center;
    gap: 4px;
  }

  .info-icon {
    font-size: 11px;
    cursor: help;
    opacity: 0.7;
  }

  .rho-chip {
    font-size: 15px;
    font-weight: 700;
    padding: 2px 10px;
    border-radius: 999px;
    font-variant-numeric: tabular-nums;
  }

  /* 刻度条：白→黄→红，标记当前水平 */
  .risk-scale {
    position: relative;
    height: 16px;
    margin: 10px 0 6px;
  }

  .risk-scale-track {
    position: absolute;
    top: 5px;
    left: 0;
    right: 0;
    height: 6px;
    border-radius: 3px;
    background: v-bind(RISK_SCALE_GRADIENT);
    box-shadow: inset 0 0 0 1px rgba(255, 255, 255, 0.18);
  }

  .risk-scale-marker {
    position: absolute;
    top: 0;
    width: 3px;
    height: 16px;
    margin-left: -1.5px;
    border-radius: 2px;
    background: var(--darker-bg);
    box-shadow: 0 0 0 1px rgba(255, 255, 255, 0.75);
  }

  .systemic-foot {
    display: flex;
    align-items: baseline;
    justify-content: space-between;
    gap: 8px;
  }

  .risk-level {
    font-size: 12px;
    font-weight: 600;
  }

  .systemic-meta {
    font-size: 11px;
    color: var(--text-secondary);
  }

  .systemic-note {
    margin-top: 12px;
    font-size: 12px;
    color: var(--text-secondary);
  }

  .systemic-note.error {
    color: #ff8a80;
    word-break: break-all;
  }
}

@media (max-width: 900px) {
  .market-risk-overview .cards {
    grid-template-columns: repeat(2, 1fr);
  }
}
</style>
