/**
 * 情绪指数的分档标签与配色
 *
 * 指数口径：上证综指成分股日频面板 → 宏观剔除 → PLS → expanding 百分位（0-100）。
 * 分档与研究口径的五分位一致：Q1 最低情绪 … Q5 最高情绪。
 */

/** 分档边界：<20 极度恐惧，20-40 恐惧，40-60 中性，60-80 贪婪，≥80 极度贪婪 */
interface Band {
  max: number
  label: string
  color: string
}

const BANDS: Band[] = [
  { max: 20, label: '极度恐惧', color: '#26a69a' },
  { max: 40, label: '恐惧', color: '#66bb6a' },
  { max: 60, label: '中性', color: '#ffb300' },
  { max: 80, label: '贪婪', color: '#ff7043' },
  { max: Infinity, label: '极度贪婪', color: '#ff5252' },
]

/** 指数 → 分档标签 */
export function sentimentLabel(index: number): string {
  if (!Number.isFinite(index)) return ''
  const band = BANDS.find(b => index < b.max)
  return band ? band.label : BANDS[BANDS.length - 1].label
}

/** 指数 → 分档配色（与卡片渐变条同一把尺子：绿 → 琥珀 → 红） */
export function sentimentColor(index: number): string {
  if (!Number.isFinite(index)) return ''
  const band = BANDS.find(b => index < b.max)
  return band ? band.color : BANDS[BANDS.length - 1].color
}
