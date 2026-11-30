/**
 * 随机矩阵理论（Marchenko-Pastur）相关计算
 *
 * 特征值谱的上下界、理论密度、信号维度，以及谱指标 m⁻/n 比率。
 * 波动率面板与 Agent 的分析工具共用这一份计算。
 */

/** MP 上下界（由样本比 Q = T/N 决定） */
export function mpBounds(q: number): { lambdaPlus: number; lambdaMinus: number } {
  if (!(q > 0)) return { lambdaPlus: 0, lambdaMinus: 0 }
  const s = Math.sqrt(q)
  return {
    lambdaPlus: Math.pow(1 + 1 / s, 2),
    lambdaMinus: Math.pow(1 - 1 / s, 2),
  }
}

/** MP 理论密度（区间外为 0） */
export function mpPdf(x: number, q: number): number {
  const { lambdaPlus, lambdaMinus } = mpBounds(q)
  if (x < lambdaMinus || x > lambdaPlus) return 0
  return Math.sqrt((lambdaPlus - x) * (x - lambdaMinus)) / ((2 * Math.PI * x) / q)
}

/** MP 统计量 */
export interface MpStats {
  /** 样本比 T/N */
  q: number
  lambdaPlus: number
  lambdaMinus: number
  /** 超出 λ₊ 的特征值个数（信号维度） */
  nSignal: number
  /** 信号方差占比 */
  signalVarRatio: number
  /** λ_max / λ₊ */
  lambdaRatio: number
  /** 标的数 */
  n: number
  /** 观测数 */
  t: number
  /** Q > 3 时 MP 近似才可信 */
  reliable: boolean
}

/** 由特征值与观测数算 MP 统计量 */
export function mpStats(eigenvalues: number[], numObservations: number): MpStats {
  const evals = eigenvalues.filter((v) => v > 0)
  const n = evals.length
  const t = numObservations
  const q = n > 0 && t > 0 ? t / n : 0
  const { lambdaPlus, lambdaMinus } = mpBounds(q)
  const total = evals.reduce((s, v) => s + v, 0)
  const signalSum = evals.filter((v) => v > lambdaPlus).reduce((s, v) => s + v, 0)
  return {
    q,
    lambdaPlus,
    lambdaMinus,
    nSignal: evals.filter((v) => v > lambdaPlus).length,
    signalVarRatio: total > 0 ? signalSum / total : 0,
    lambdaRatio: evals.length > 0 && lambdaPlus > 0 ? evals[0] / lambdaPlus : 0,
    n,
    t,
    reliable: q >= 3,
  }
}

/** 谱指标 m⁻/n 比率（分散化失效指标） */
export function spectrumRatio(mMinus: number[], nEffective: number[]): number[] {
  return mMinus.map((v, i) => v / (nEffective[i] || 1))
}

/** 累积方差占比（%） */
export function cumulativeVarianceRatio(values: number[]): number[] {
  const total = values.reduce((s, v) => s + v, 0)
  let cum = 0
  return values.map((v) => {
    cum += v
    return total > 0 ? (cum / total) * 100 : 0
  })
}
