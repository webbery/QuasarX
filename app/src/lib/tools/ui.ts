/**
 * UI 工具（常驻）
 *
 * Agent 只决定「要不要展示界面」，具体画什么交给 builder：
 *   ui(action="builders")                       → 可用构建器清单（id + 一句话 + 输入形状 + 手势）
 *   ui(action="build", builder="timeseries")    → 校验 input → 产物 → 前端渲染
 *
 * 为什么常驻而不是走 search → enable：
 *   「要不要展示界面」是每一轮都可能出现的判断，不该多一次检索。
 *   常驻 schema 只有 action/builder/input 三个字段，builder 的输入形状按需取。
 *
 * 两类 builder 的 input 语义不同（builders 的输出里会写明）：
 *   - 你给数据（timeseries / histogram / matrix / table / metric）：input 就是数据
 *   - 内部流式（progress）：hidden，只能由工具/动作产生，模型不能构建
 */

import { tool } from '@langchain/core/tools'
import { z } from 'zod'
import { getUiType, listBuildableUiTypes, mergeParams, registerUiType } from '@/lib/charts/registry'
import { UI_TYPE_DEFS } from '@/lib/charts/uiTypes'
import { UI_SPEC_VERSION, type UiControlDef, type UiSpec } from '@/lib/ui/protocol'
import { makeArtifact, type ToolArtifactResult } from '@/lib/agent/artifacts'

// 先登记契约，builder 列表与校验都从注册表来
for (const def of UI_TYPE_DEFS) {
  registerUiType(def)
}

/* ============================================================================
 * 时刻标注
 * ========================================================================== */

const momentSchema = z.object({
  date: z.string().describe('时刻，YYYY-MM-DD'),
  title: z.string().describe('该时刻的标题，如「变点检测触发」'),
  detail: z.string().optional().describe('详细说明'),
  severity: z.enum(['info', 'positive', 'warning', 'critical']).optional(),
})

type MomentInput = z.infer<typeof momentSchema>

/** 把 YYYY-MM-DD 解析成当日 15:00 的 Unix 秒 */
function parseMomentTimestamp(date: string): number | null {
  const m = date.match(/^(\d{4})-(\d{2})-(\d{2})/)
  if (!m) return null
  const ts = new Date(Number(m[1]), Number(m[2]) - 1, Number(m[3]), 15, 0, 0).getTime()
  return Number.isNaN(ts) ? null : Math.floor(ts / 1000)
}

/** 在时间序列中就近匹配某个时刻的下标 */
function nearestIndex(timestamps: number[], ts: number): number {
  if (!timestamps.length) return 0
  let best = 0
  let bestDiff = Infinity
  for (let i = 0; i < timestamps.length; i++) {
    const diff = Math.abs(timestamps[i] - ts)
    if (diff < bestDiff) {
      bestDiff = diff
      best = i
    }
  }
  return best
}

/** 把 moments 标注写进产物数据（只对带 x 时间轴的数据生效） */
function applyMoments(data: Record<string, unknown>, moments?: MomentInput[]): void {
  if (!moments?.length) return
  const x = data.x
  if (!Array.isArray(x) || x.length === 0) return

  const markers: Array<{ x: number; kind: string; label: string }> = []
  const momentList: Array<Record<string, unknown>> = []

  moments.forEach((input, i) => {
    const ts = parseMomentTimestamp(input.date)
    if (ts === null) return
    const idx = nearestIndex(x as number[], ts)
    markers.push({ x: idx, kind: 'point', label: input.title })
    momentList.push({
      id: `moment-${i}`,
      timestamp: (x as number[])[idx],
      title: input.title,
      detail: input.detail,
      severity: input.severity,
    })
  })

  if (momentList.length) {
    data.markers = markers
    data.moments = momentList
  }
}

/* ============================================================================
 * builder 清单
 * ========================================================================== */

/**
 * 各构建器的示例 input。
 *
 * 拼进 builders 清单和校验失败的回复里，让模型照着改。
 */
const BUILDER_EXAMPLES: Record<string, string> = {
  timeseries:
    '{"x":[1767225600,1767312000],"cols":[{"n":"收盘价","v":[42.0,43.32],"u":"元"}],"x_label":"日期","y_label":"价格"}',
  histogram: '{"bins":[-0.05,-0.02,0,0.02,0.05],"counts":[12,88,140,95,21]}',
  matrix:
    '{"rows":["sh.600549","sz.000657"],"cols":["sh.600549","sz.000657"],"values":[[1,0.62],[0.62,1]],"diverging":true}',
  table:
    '{"columns":[{"k":"date","label":"日期"},{"k":"close","label":"收盘","precision":2}],"rows":[{"date":"2026-12-01","close":40.66}]}',
  metric:
    '{"items":[{"key":"sharpe","label":"Sharpe","value":0.42,"precision":2},{"key":"mdd","label":"最大回撤","value":-0.83,"format":"percent"}]}',
}

/** 某构建器的示例 input（progress 这类内部类型没有示例） */
function exampleOf(id: string): string {
  return BUILDER_EXAMPLES[id] ?? '（该类型不能直接构建）'
}

/** 控件的可读描述：类型 + 取值范围 + 默认值 */
function describeControl(c: UiControlDef): string {
  const kind =
    c.kind === 'select'
      ? `select：${(c.options ?? []).map((o) => `${o.value}=${o.label}`).join(' / ')}`
      : c.kind === 'slider' || c.kind === 'number'
        ? `${c.kind}${c.min !== undefined ? ` ${c.min}~${c.max ?? ''}` : ''}${c.step ? `，步长 ${c.step}` : ''}`
        : c.kind
  const dflt = c.default === undefined ? '' : `，默认 ${JSON.stringify(c.default)}`
  const hint = c.hint ? `。${c.hint}` : ''
  return `  - ${c.key} · ${c.label}（${kind}${dflt}）${hint}`
}

/** 单个构建器的详细说明：用途、数据形状、控件、示例 */
function helpText(id: string): string {
  const def = getUiType(id)
  if (!def || def.hidden) {
    return `未知构建器「${id}」。可用：${listBuildableUiTypes().map((d) => d.id).join(' / ')}`
  }

  const lines = [`【${def.id} · ${def.label}】`]
  if (def.summary) lines.push(`用途：${def.summary}`)
  lines.push(`数据形状：${def.schemaDescription}`)

  if (def.controls.length) {
    lines.push(`控件（用户在卡片上可调，不写就取默认）：`)
    for (const c of def.controls) lines.push(describeControl(c))
  } else {
    lines.push('控件：无')
  }

  lines.push(`示例：ui(action="build", builder="${def.id}", input=${exampleOf(def.id)})`)
  return lines.join('\n')
}

/** 生成 builder 清单文本（给 LLM 看，只列不 hidden 的） */
function buildersText(): string {
  const defs = listBuildableUiTypes()
  const lines = [
    `【UI 构建器】共 ${defs.length} 个。用 ui(action="build", builder="<id>", input={...}) 构建。`,
    `同一组数据只选一种最合适的表示，不要为同一内容重复建多张卡（如直方图与频次表二选一）。`,
    `要看某个构建器的用途与控件，用 ui(action="help", builder="<id>")。`,
  ]

  for (const def of defs) {
    const gestures = def.gestures?.length ? ` · 手势：${def.gestures.join('/')}` : ''
    lines.push('', `- **${def.id}**（${def.label}）${gestures}`)
    if (def.summary) lines.push(`  ${def.summary}`)
    lines.push(`  数据形状：${def.schemaDescription}`)
    const example = BUILDER_EXAMPLES[def.id]
    if (example) lines.push(`  示例：${example}`)
  }

  return lines.join('\n')
}

/* ============================================================================
 * 工具
 * ========================================================================== */

export const uiTool = tool(
  async (params) => {
    const { action, builder, title, subtitle, source, input } = params

    /* ---------- 列构建器 ---------- */
    if (action === 'builders') {
      return buildersText()
    }

    /* ---------- 单个构建器说明 ---------- */
    if (action === 'help') {
      if (!builder) {
        return `help 需要 builder 参数。可用：${listBuildableUiTypes().map((d) => d.id).join(' / ')}`
      }
      return helpText(builder)
    }

    /* ---------- 构建 ---------- */
    if (!builder) {
      return `错误：build 需要 builder 参数。可用：${listBuildableUiTypes().map((d) => d.id).join(' / ')}`
    }

    const def = getUiType(builder)
    if (!def) {
      return `未知构建器「${builder}」。可用：${listBuildableUiTypes().map((d) => d.id).join(' / ')}`
    }
    if (def.hidden) {
      return `「${builder}」是内部类型，由工具自动产生，不能直接构建。`
    }

    const payload = (input ?? {}) as Record<string, unknown>
    const specTitle = title?.trim() || def.label
    const baseSpec = {
      version: UI_SPEC_VERSION,
      type: def.id,
      title: specTitle,
      subtitle,
      source,
    }

    /* ---------- 构建：input 就是数据 ---------- */
    const parsed = def.schema.safeParse(payload)
    if (!parsed.success) {
      const issues = parsed.error.issues
        .slice(0, 6)
        .map((i) => `  - ${i.path.join('.') || '(根)'}：${i.message}`)
        .join('\n')
      return [
        `input 不符合「${def.id}」的要求，未生成界面。`,
        ``,
        `期望的 input 形状：${def.schemaDescription}`,
        ``,
        `具体问题：`,
        issues,
        ``,
        `示例：${exampleOf(def.id)}`,
      ].join('\n')
    }

    // moments 是「时刻」的输入形式（date/title），渲染前转成 markers + moments
    const { moments, ...data } = parsed.data as Record<string, unknown> & {
      moments?: MomentInput[]
    }
    applyMoments(data, moments)

    const spec: UiSpec = {
      ...baseSpec,
      params: mergeParams(def, undefined),
      data,
      controls: def.controls,
    }
    const artifact = makeArtifact('ui', specTitle, spec, {
      subtitle,
      source: source ?? `ui · ${def.id}`,
    })

    return {
      text: `已生成「${specTitle}」（${def.label}）。${summarize(def.id, data)}这些数值已展示给用户，正文不要再重复列出，只做结论与解读。`,
      artifact,
    } as ToolArtifactResult
  },
  {
    name: 'ui',
    description:
      '界面构建工具（常驻）。结果适合可视化、需要用户输入、或长任务需要进度时产出界面；' +
      '纯文字回答更合适时不要调用。\n' +
      "1) action='builders' —— 列出可用构建器（id、用途、数据形状、示例）；第一次用某类型前先查。\n" +
      "2) action='help' builder='<id>' —— 看某个构建器的用途、全部控件参数与示例。\n" +
      "3) action='build' builder='<id>' title='<标题>' input={...} —— input 就是数据本身，按 builders 给出的形状给全。\n" +
      '数值必须来自 Tool 返回或用户提供，禁止编造；时间戳用 Unix 秒，百分比用小数。\n' +
      '数据从哪来：先用取数工具拿原始行情，需要派生量（滚动波动率、ACF、直方图、' +
      '分布拟合、相关矩阵、特征值分解等）时用 javascript 工具写脚本算 —— 沙箱里备好了 ' +
      'math.* 数学工具（histogramCounts / fitDistribution / mpStats / spectrumRatio 等）。\n' +
      '示例（按 builder）：\n' +
      '  - 时间序列：ui(action="build", builder="timeseries", title="<标题>", ' +
      'input={"x":[1767225600,1767312000],"cols":[{"n":"收盘价","v":[42.0,43.32],"u":"元"}],' +
      '"x_label":"日期","y_label":"价格"})\n' +
      '  - 指标卡：ui(action="build", builder="metric", input={"items":' +
      '[{"key":"sharpe","label":"Sharpe","value":0.42,"precision":2},' +
      '{"key":"mdd","label":"最大回撤","value":-0.83,"format":"percent"}]})\n' +
      '  - 表格：ui(action="build", builder="table", input={"columns":' +
      '[{"k":"date","label":"日期"},{"k":"close","label":"收盘","precision":2}],' +
      '"rows":[{"date":"2026-12-01","close":40.66}]})\n' +
      '  - 直方图：ui(action="build", builder="histogram", input={' +
      '"bins":[-0.05,-0.02,0,0.02,0.05],"counts":[12,88,140,95,21]})\n' +
      '  - 热力图：ui(action="build", builder="matrix", input={"rows":["sh.600549","sz.000657"],' +
      '"cols":["sh.600549","sz.000657"],"values":[[1,0.62],[0.62,1]],"diverging":true})',
    schema: z.object({
      action: z
        .enum(['builders', 'help', 'build'])
        .describe('builders=列出可用构建器；help=看某个构建器的用途与控件；build=构建界面'),
      builder: z.string().optional().describe('构建器 id（help/build 时必填），取值见 builders 的输出'),
      title: z.string().optional().describe('界面标题（build 时建议给）'),
      subtitle: z.string().optional().describe('副标题'),
      source: z.string().optional().describe('数据来源说明'),
      input: z
        .record(z.string(), z.any())
        .optional()
        .describe('构建器输入：数据本身，形状见 builders 的输出'),
    }),
  },
)

/** 生成一句话的数据摘要（回灌给 LLM） */
function summarize(type: string, data: Record<string, unknown>): string {
  switch (type) {
    case 'timeseries': {
      const cols = (data?.cols ?? []) as Array<{ n: string; v: unknown[] }>
      const x = (data?.x ?? []) as unknown[]
      return `含 ${x.length} 个数据点、${cols.length} 条序列（${cols.map((c) => c.n).join(' / ')}）。`
    }
    case 'histogram': {
      const counts = (data?.counts ?? []) as number[]
      return `含 ${counts.length} 个分箱。`
    }
    case 'matrix': {
      const values = (data?.values ?? []) as number[][]
      return `含 ${values.length}×${values[0]?.length ?? 0} 的矩阵。`
    }
    case 'table': {
      const rows = (data?.rows ?? []) as unknown[]
      const columns = (data?.columns ?? []) as unknown[]
      return `含 ${rows.length} 行、${columns.length} 列。`
    }
    case 'metric': {
      const items = (data?.items ?? []) as Array<{ label: string }>
      return `含 ${items.length} 个指标（${items.map((i) => i.label).join(' / ')}）。`
    }
    default:
      return ''
  }
}
