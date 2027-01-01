/**
 * 风控面板类型定义
 */

export type MarketType = 'astock' | 'future' | 'option' | 'usstock'
export type RiskLevel = 'low' | 'medium' | 'high' | 'critical'
export type StrategyType = 'option' | 'stock' | 'future' | 'mixed'

/** /risk/factor 系统性相关序列的单点 */
export interface SystemicPoint {
  date: string
  rho: number         // ρ(τ•)：系统性相关（相关尺度），0~1，越大越同步、越危险
  tau: number         // τ•：过滤后的符号一致性
  tau_raw: number     // τ̂•：未滤波的原始截面一致性 (M·B²-1)/(M-1)
  eta: number         // 一致概率的 log-odds
  q: number           // 一致概率
  breadth: number     // 当日广度 |B|
  up: number          // 上涨家数
  down: number        // 下跌家数
  n_stocks: number    // 当日有效样本数
}

/** 序列末日期相对最近已收盘交易日的滞后情况 */
export interface SystemicFreshness {
  last_date: string     // 序列末日期
  target_date: string   // 最近一个已收盘交易日
  stale: boolean        // 末日期落后于目标交易日
  lag_days: number      // 落后天数
}

/** 涨跌统计卡片使用的系统性相关快照 */
export interface SystemicFactorSnapshot {
  latest: SystemicPoint
  percentile1y: number  // 最新 ρ 在近一年窗口中的分位 0~100
  sampleSize: number    // 分位参照的样本数
  updatedAt: string
  freshness?: SystemicFreshness | null
}

/** 系统性相关因子的加载状态 */
export type SystemicFactorStatus = 'idle' | 'loading' | 'ready' | 'error'

/** 情绪指数序列的单点（/market/sentiment?action=index） */
export interface SentimentPoint {
  date: string
  index: number      // 0-100，expanding 百分位（主口径）
  score: number      // PLS 第一成分分数的 5 日滚动均值
  label: string      // '极度恐惧' | '恐惧' | '中性' | '贪婪' | '极度贪婪'
}

/** 情绪指数加载状态 */
export type SentimentStatus = 'idle' | 'loading' | 'ready' | 'error'

/** 情绪指数快照：最新读数 + 标签 */
export interface SentimentSnapshot {
  latest: SentimentPoint
  label: string
  updatedAt: string
}

/** 市场风险概览数据 */
export interface MarketRiskData {
  marketType: MarketType
  indexName: string
  indexValue: number
  changePercent: number
  volatility: number
  advanceCount: number
  declineCount: number
  sentimentIndex: number     // 0-100
  sentimentLabel: string     // '极度恐惧' | '恐惧' | '中性' | '贪婪' | '极度贪婪'
  sentiment?: SentimentSnapshot | null   // /market/sentiment 给出的情绪指数
  sentimentStatus?: SentimentStatus
  sentimentError?: string
  systemic?: SystemicFactorSnapshot | null   // /risk/factor 给出的系统性相关
  systemicStatus?: SystemicFactorStatus
  systemicError?: string
}

/** 策略风险列表项 */
export interface StrategyRiskItem {
  id: string
  name: string
  description: string
  strategyType: StrategyType
  riskLevel: RiskLevel
  riskScore: number          // 0-100，用于排序
  var_95: number            // 95% VaR
  var_convexity_portfolio: number // 凸性调整后 VaR（组合口径：基于策略日收益）
  maxDrawdown: number       // 最大回撤
  sharpeRatio: number       // 夏普比率
  informationRatio: number  // 信息比率 IR
  cusumSignal: number       // CUSUM 信号值：-1/0/1
  cusumTriggered: boolean   // CUSUM 是否刚触发变点
  cusum_drift_ratio: number // CUSUM 归一化漂移 0~1
  excess_kurtosis: number   // 超额峰度
  avg_win_loss_ratio: number // 平均盈亏比
  winRate: number           // 胜率
  healthLevel: 'excellent' | 'good' | 'warning' | 'critical'
  healthSuggestion: string
  healthScore: number        // 0~100 综合评分
  inferredType: string       // 推断的策略类型
  updatedAt: string
}

/** 风险指标配置 */
export interface RiskMetricConfig {
  key: string
  label: string
  enabled: boolean
  warningThreshold: number
  criticalThreshold: number
  unit: string
}

/** 策略风险配置 */
export interface StrategyRiskConfig {
  strategyId: string
  metrics: RiskMetricConfig[]
  enabled: boolean
}

/** 期权 Greeks */
export interface OptionGreeks {
  delta: number
  gamma: number
  vega: number
  theta: number
}

/** 期权流动性风险 */
export interface OptionLiquidityRisk {
  bidAskSpread: number
  orderBookDepth: 'low' | 'medium' | 'high'
  volumeConcentration: '分散' | '集中'
  impliedVolatility: number
}

/** 期权到期日风险 */
export interface OptionExpiryRisk {
  daysToExpiry: number
  timeDecayAccelerating: boolean
}

/** 期权特有风险数据 */
export interface OptionRiskData {
  greeks: OptionGreeks
  liquidity: OptionLiquidityRisk
  expiryRisk: OptionExpiryRisk
}

/** 股票特有风险数据 */
export interface StockRiskData {
  sectorConcentration: number    // 行业集中度
  betaWeighted: number           // Beta 加权
  turnoverRate: number           // 换手率
  avgHoldingDays: number         // 平均持仓天数
}

/** 期货特有风险数据 */
export interface FutureRiskData {
  marginRatio: number            // 保证金比例
  leverageExposure: number       // 杠杆暴露
  contangoBackwardation: 'contango' | 'backwardation' | 'flat'
  openInterestChange: number     // 持仓量变化
}
