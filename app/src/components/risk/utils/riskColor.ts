/**
 * 系统性相关 ρ 的风险色阶：白 → 黄 → 红，越红越危险。
 *
 * ρ 是"系统性相关"在相关尺度上的度量：0 = 成分股互不相关，1 = 完全同步。
 * 经验量级是日常 0.1~0.4、压力期 0.5~0.6，满刻度 1 到不了，
 * 所以把满刻度锚在 0.6：0.0 纯白 / 0.3 纯黄 / 0.6 纯红，超出按纯红。
 */

/** 满刻度对应的 ρ */
export const RHO_FULL_SCALE = 0.6

/** 风险等级分档（按 ρ） */
export const RHO_LOW_MAX = 0.25
export const RHO_HIGH_MIN = 0.45

const WHITE: [number, number, number] = [255, 255, 255]
const YELLOW: [number, number, number] = [255, 235, 59] // #ffeb3b
const RED: [number, number, number] = [229, 57, 53] // #e53935

function clamp01(v: number): number {
  return v < 0 ? 0 : v > 1 ? 1 : v
}

function lerp(a: [number, number, number], b: [number, number, number], t: number): [number, number, number] {
  return [a[0] + (b[0] - a[0]) * t, a[1] + (b[1] - a[1]) * t, a[2] + (b[2] - a[2]) * t]
}

function toHex(rgb: [number, number, number]): string {
  const part = (v: number) => Math.round(v).toString(16).padStart(2, '0')
  return `#${part(rgb[0])}${part(rgb[1])}${part(rgb[2])}`
}

/** ρ → 色阶位置 0~1（0 = 白，0.5 = 黄，1 = 红） */
export function rhoToLevel(rho: number): number {
  if (!Number.isFinite(rho)) return 0
  return clamp01(rho / RHO_FULL_SCALE)
}

/** 色阶位置 → 颜色 */
export function levelToColor(level: number): string {
  const t = clamp01(level)
  if (t <= 0.5) return toHex(lerp(WHITE, YELLOW, t * 2))
  return toHex(lerp(YELLOW, RED, (t - 0.5) * 2))
}

/** 色阶位置 → 风险档位文案 */
export function levelToLabel(level: number): string {
  if (level < 0.42) return '低'
  if (level < 0.75) return '中'
  return '高'
}

/** 颜色上的文字色：底色亮用深字，底色暗用白字 */
export function contrastText(hex: string): string {
  const r = parseInt(hex.slice(1, 3), 16)
  const g = parseInt(hex.slice(3, 5), 16)
  const b = parseInt(hex.slice(5, 7), 16)
  const luminance = 0.299 * r + 0.587 * g + 0.114 * b
  return luminance > 150 ? '#1a2236' : '#ffffff'
}

/** 刻度条渐变，与 levelToColor 分段一致，位置和颜色读数同一把尺子 */
export const RISK_SCALE_GRADIENT = `linear-gradient(90deg, ${toHex(WHITE)} 0%, ${toHex(YELLOW)} 50%, ${toHex(RED)} 100%)`
