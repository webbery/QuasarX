/**
 * 收益率分布拟合
 *
 * 正态 / t / Laplace 三种分布的估计 + KS 统计量 + AIC/BIC。
 * 波动率面板的分布图与 Agent 的 volatility builder 共用这一份计算。
 */

export type DistributionType = 'normal' | 't' | 'laplace'

export interface DistributionFit {
  name: DistributionType
  label: string
  /** 拟合参数（已格式化成可读文本） */
  params: Record<string, string>
  paramStr: string
  /** 概率密度 */
  pdf: (x: number) => number
  /** 参数个数 */
  k: number
  logLik: number
  aic: number
  bic: number
  /** KS 统计量，越小拟合越好 */
  ks: number
  /** AIC 是否最优 */
  isBest?: boolean
}

/* ============================================================================
 * 特殊函数
 * ========================================================================== */

/** log Γ(x) —— Lanczos 近似 */
export function logGamma(x: number): number {
  const cof = [
    76.18009172947146, -86.50532032941677, 24.01409824083091,
    -1.231739572450155, 0.1208650973866179e-2, -0.5395239384953e-5,
  ]
  let y = x
  let tmp = x + 5.5
  tmp -= (x + 0.5) * Math.log(tmp)
  let ser = 1.000000000190015
  for (let j = 0; j < 6; j++) ser += cof[j] / ++y
  return -tmp + Math.log(2.5066282746310005 * ser / x)
}

/** 误差函数 —— Abramowitz & Stegun 近似 */
export function erf(x: number): number {
  const a1 = 0.254829592
  const a2 = -0.284496736
  const a3 = 1.421413741
  const a4 = -1.453152027
  const a5 = 1.061405429
  const p = 0.3275911
  const sign = x >= 0 ? 1 : -1
  const ax = Math.abs(x)
  const t = 1.0 / (1.0 + p * ax)
  const y = 1.0 - (((((a5 * t + a4) * t + a3) * t + a2) * t + a1) * t) * Math.exp(-ax * ax)
  return sign * y
}

/** 正则化不完全 Beta 函数 —— 连分数近似（Lentz） */
export function regIncBeta(a: number, b: number, x: number): number {
  if (x <= 0) return 0
  if (x >= 1) return 1
  const logBeta = logGamma(a) + logGamma(b) - logGamma(a + b)
  const front = Math.exp(a * Math.log(x) + b * Math.log(1 - x) - logBeta) / a

  let f = 1
  let c = 1
  let d = 1 - ((a + b) * x) / (a + 1)
  if (Math.abs(d) < 1e-30) d = 1e-30
  d = 1 / d
  f = d
  for (let m = 1; m <= 200; m++) {
    // 偶数步
    let num = (m * (b - m) * x) / ((a + 2 * m - 1) * (a + 2 * m))
    d = 1 + num * d
    if (Math.abs(d) < 1e-30) d = 1e-30
    d = 1 / d
    c = 1 + num / c
    if (Math.abs(c) < 1e-30) c = 1e-30
    f *= d * c
    // 奇数步
    num = (-(a + m) * (a + b + m) * x) / ((a + 2 * m) * (a + 2 * m + 1))
    d = 1 + num * d
    if (Math.abs(d) < 1e-30) d = 1e-30
    d = 1 / d
    c = 1 + num / c
    if (Math.abs(c) < 1e-30) c = 1e-30
    const delta = d * c
    f *= delta
    if (Math.abs(delta - 1) < 1e-10) break
  }
  return front * f
}

/* ============================================================================
 * 密度函数
 * ========================================================================== */

export function normalPDF(x: number, mu: number, sigma: number): number {
  const z = (x - mu) / sigma
  return Math.exp(-0.5 * z * z) / (sigma * Math.sqrt(2 * Math.PI))
}

export function normalCDF(x: number, mu: number, sigma: number): number {
  return 0.5 * (1 + erf((x - mu) / Math.SQRT2))
}

export function tPDF(x: number, nu: number, mu: number, sigma: number): number {
  const z = (x - mu) / sigma
  const logCoeff =
    logGamma((nu + 1) / 2) - logGamma(nu / 2) - 0.5 * Math.log(nu * Math.PI) - Math.log(sigma)
  const logBody = -((nu + 1) / 2) * Math.log(1 + (z * z) / nu)
  return Math.exp(logCoeff + logBody)
}

export function tCDF(x: number, nu: number, mu: number, sigma: number): number {
  const z = (x - mu) / sigma
  const t = 1 / (1 + (z * z) / nu)
  if (z >= 0) return 1 - 0.5 * regIncBeta(nu / 2, 0.5, t)
  return 0.5 * regIncBeta(nu / 2, 0.5, t)
}

export function laplacePDF(x: number, mu: number, b: number): number {
  return Math.exp(-Math.abs(x - mu) / b) / (2 * b)
}

export function laplaceCDF(x: number, mu: number, b: number): number {
  return x < mu ? 0.5 * Math.exp((x - mu) / b) : 1 - 0.5 * Math.exp(-(x - mu) / b)
}

/* ============================================================================
 * 拟合
 * ========================================================================== */

/** 拟合一种分布 */
export function fitDistribution(returns: number[], type: DistributionType): DistributionFit {
  const n = returns.length
  const mean = returns.reduce((a, b) => a + b, 0) / n
  const variance = returns.reduce((a, b) => a + (b - mean) ** 2, 0) / (n - 1)
  const std = Math.sqrt(variance)
  const excessKurtosis = returns.reduce((a, b) => a + ((b - mean) / std) ** 4, 0) / n - 3

  let pdf: (x: number) => number
  let cdf: (x: number) => number
  let k: number
  let params: Record<string, string>
  let label: string

  switch (type) {
    case 'normal': {
      pdf = (x) => normalPDF(x, mean, std)
      cdf = (x) => normalCDF(x, mean, std)
      k = 2
      params = { 'μ': (mean * 100).toFixed(4) + '%', 'σ': (std * 100).toFixed(4) + '%' }
      label = '正态'
      break
    }
    case 't': {
      // 矩估计：ν = 4 + 6/κ（超额峰度为正时）
      const nu = Math.max(excessKurtosis > 0.1 ? 4 + 6 / excessKurtosis : 30, 2.5)
      // t 分布方差 = σ² · ν/(ν-2) → σ = std · √((ν-2)/ν)
      const sigmaT = std * Math.sqrt((nu - 2) / nu)
      pdf = (x) => tPDF(x, nu, mean, sigmaT)
      cdf = (x) => tCDF(x, nu, mean, sigmaT)
      k = 3
      params = {
        'μ': (mean * 100).toFixed(4) + '%',
        'σ': (sigmaT * 100).toFixed(4) + '%',
        'ν': nu.toFixed(2),
      }
      label = 't'
      break
    }
    case 'laplace': {
      // MLE：b = mean(|x - μ|)
      const b = returns.reduce((a, r) => a + Math.abs(r - mean), 0) / n
      pdf = (x) => laplacePDF(x, mean, b)
      cdf = (x) => laplaceCDF(x, mean, b)
      k = 2
      params = { 'μ': (mean * 100).toFixed(4) + '%', 'b': (b * 100).toFixed(4) + '%' }
      label = 'Laplace'
      break
    }
  }

  // 对数似然
  let logLik = 0
  for (const r of returns) {
    const p = pdf(r)
    if (p > 0) logLik += Math.log(p)
  }

  const aic = 2 * k - 2 * logLik
  const bic = k * Math.log(n) - 2 * logLik

  // KS 统计量：经验分布与理论分布的最大偏差
  const sorted = [...returns].sort((a, b) => a - b)
  let ks = 0
  for (let i = 0; i < sorted.length; i++) {
    const empLow = i / n
    const empHigh = (i + 1) / n
    const theo = cdf(sorted[i])
    ks = Math.max(ks, Math.abs(empLow - theo), Math.abs(empHigh - theo))
  }

  return {
    name: type,
    label,
    params,
    paramStr: Object.entries(params).map(([k, v]) => `${k}=${v}`).join(', '),
    pdf,
    k,
    logLik,
    aic,
    bic,
    ks,
  }
}

/** 三种分布一起拟合，AIC 最小的标为最优 */
export function fitAllDistributions(returns: number[]): DistributionFit[] {
  const fits = (['normal', 't', 'laplace'] as DistributionType[]).map((t) =>
    fitDistribution(returns, t),
  )
  const bestAic = Math.min(...fits.map((f) => f.aic))
  return fits.map((f) => ({ ...f, isBest: f.aic === bestAic }))
}

/** KS 统计量的语义色 */
export function ksTone(ks: number): 'good' | 'warning' | 'bad' {
  if (ks < 0.02) return 'good'
  if (ks < 0.05) return 'warning'
  return 'bad'
}
