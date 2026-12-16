/**
 * 策略 Tool
 *
 * Agent 可通过此工具：
 * - 查询所有可用节点类型
 * - 获取单个节点的详细信息（参数、输入输出、示例）
 * - 获取当前策略图
 * - 更新/删除策略图
 * - 根据描述创建策略图
 *
 * 写操作（create_strategy / delete_strategy）不在工具层直接执行：
 * 只做参数校验并返回待确认提示，副作用在同文件的 `executeXxx` 里。
 */

import { tool } from "@langchain/core/tools"
import { z } from "zod"
import { createStrategyNode, getAllNodes, getNode, searchNodes } from "../nodes"
import { useHistoryStore } from "@/stores/history"
import { applyAuthHeader } from "./common/auth"
import { checkDateRangeArg } from "./common/args"
import { writeOpNotice } from "./common/writeOps"
import {
  makeArtifact,
  type ActionExecContext,
  type ActionExecResult,
  type ArtifactAction,
  type PatchOp,
  type ToolArtifactResult,
} from "@/lib/agent/artifacts"

// === 策略图 CRUD（使用 historyStore 管理）===

/** 验证策略图 JSON 结构是否完整有效 */
function validateStrategyGraph(data: any): { valid: boolean; errors: string[]; suggestions: string[] } {
  const errors: string[] = []
  const suggestions: string[] = []

  if (!data || typeof data !== "object") {
    return {
      valid: false,
      errors: ["策略图数据为空或格式错误"],
      suggestions: ["确保 data 参数是有效的 JSON 对象，包含 nodes 和 edges 数组"]
    }
  }

  if (!data.nodes || !Array.isArray(data.nodes) || data.nodes.length === 0) {
    errors.push("缺少 nodes 数组或 nodes 为空")
    suggestions.push("策略图必须包含 nodes 数组，至少需要 4 个节点：Input、Signal、Portfolio、Execution")
  } else {
    // 检查每个节点的结构
    data.nodes.forEach((node: any, index: number) => {
      if (!node.id) {
        errors.push(`节点[${index}] 缺少 id`)
        suggestions.push(`每个节点必须有唯一的字符串 id，如 "${index + 1}"`)
      }
      if (!node.type) {
        errors.push(`节点[${index}] 缺少 type 字段`)
        suggestions.push('每个节点必须有 type: "custom" 字段')
      }
      if (!node.data?.nodeType) {
        errors.push(`节点[${index}] 缺少 data.nodeType`)
        suggestions.push("每个节点必须有 data.nodeType，可选值: input, signal, portfolio, execution, function, xgboost, protection 等")
      }
      if (node.data && !node.data.label) {
        errors.push(`节点[${index}] 缺少 data.label`)
        suggestions.push('每个节点必须有 data.label，如 "数据输入"、"交易信号生成" 等')
      }
      if (!node.position) {
        errors.push(`节点[${index}] 缺少 position`)
        suggestions.push("每个节点必须有 position: { x: 数字, y: 数字 }，建议按流向从左到右排列")
      }
    })

    // 检查必需节点类型
    const nodeTypes = data.nodes.map((n: any) => n.data?.nodeType)
    if (!nodeTypes.includes("input")) {
      errors.push("缺少必需节点类型: input (数据输入)")
      suggestions.push('添加: { id: "1", type: "custom", data: { label: "数据输入", nodeType: "input", params: { source: "股票", code: ["sz.000001"], freq: "1d" } }, position: { x: 100, y: 200 } }')
    }
    if (!nodeTypes.includes("signal")) {
      errors.push("缺少必需节点类型: signal (信号生成)")
      suggestions.push('添加: { id: "2", type: "custom", data: { label: "交易信号生成", nodeType: "signal", params: { buy: "close[t] > MA_5[t]", sell: "close[t] < MA_5[t]" } }, position: { x: 400, y: 200 } }')
    }
    if (!nodeTypes.includes("portfolio")) {
      errors.push("缺少必需节点类型: portfolio (投资组合)")
      suggestions.push('添加: { id: "3", type: "custom", data: { label: "投资组合", nodeType: "portfolio", params: { positionRatio: 1.0 } }, position: { x: 700, y: 200 } }')
    }
    if (!nodeTypes.includes("execution")) {
      errors.push("缺少必需节点类型: execution (交易执行)")
      suggestions.push('添加: { id: "4", type: "custom", data: { label: "执行交易", nodeType: "execution", params: { commission: 0.0003, stampDuty: 0.001 } }, position: { x: 1000, y: 200 } }')
    }
  }

  if (!data.edges || !Array.isArray(data.edges)) {
    errors.push("缺少 edges 数组")
    suggestions.push("策略图必须包含 edges 数组，定义节点之间的连接关系")
  } else {
    const nodeIds = new Set(data.nodes?.map((n: any) => n.id) || [])

    data.edges.forEach((edge: any, index: number) => {
      if (!edge.source) {
        errors.push(`边[${index}] 缺少 source`)
        suggestions.push("每条边必须有 source 字段（源节点 ID）")
      }
      if (!edge.target) {
        errors.push(`边[${index}] 缺少 target`)
        suggestions.push("每条边必须有 target 字段（目标节点 ID）")
      }
      if (!edge.sourceHandle) {
        errors.push(`边[${index}] 缺少 sourceHandle`)
        suggestions.push("【关键】Input 节点的 sourceHandle 格式为 \"{id}-{字段名}\"（如 \"1-close\"），其他节点直接用节点 ID（如 \"2\"）")
      }
      if (!edge.targetHandle) {
        errors.push(`边[${index}] 缺少 targetHandle`)
        suggestions.push("targetHandle 通常等于目标节点的 ID（如 \"2\", \"3\"）")
      }

      if (edge.source && !nodeIds.has(edge.source)) {
        errors.push(`边[${index}] 的 source "${edge.source}" 指向不存在的节点`)
        suggestions.push("检查 source 值是否与实际节点 ID 匹配")
      }
      if (edge.target && !nodeIds.has(edge.target)) {
        errors.push(`边[${index}] 的 target "${edge.target}" 指向不存在的节点`)
        suggestions.push("检查 target 值是否与实际节点 ID 匹配")
      }
    })
  }

  return { valid: errors.length === 0, errors, suggestions }
}

function normalizeStrategyGraphNodes(data: any): any {
  if (!Array.isArray(data?.nodes)) return data

  return {
    ...data,
    nodes: data.nodes.map((node: any) => createStrategyNode({
      id: node.id,
      nodeType: node.data?.nodeType,
      position: node.position,
      label: node.data?.label,
      params: node.data?.params,
    }))
  }
}

/** 获取所有已保存策略 */
function listStrategies(): string {
  const historyStore = useHistoryStore()
  if (historyStore.strategies.length === 0) return "当前没有已保存的策略图"
  const lines = historyStore.strategies.map(s => {
    const versions = historyStore.getVersionsByStrategy(s.id)
    let verInfo = "，无历史版本"
    if (versions.length > 0) {
      const latest = versions.reduce((acc, v) =>
        new Date(v.saveTime).getTime() > new Date(acc.saveTime).getTime() ? v : acc
      )
      verInfo = `，${versions.length} 个历史版本，最近保存于 ${new Date(latest.saveTime).toLocaleString('zh-CN')}`
    }
    return `- **${s.name}** (id: \`${s.id}\`，更新于 ${new Date(s.updatedAt).toLocaleString('zh-CN')}${verInfo})`
  })
  return `已保存的策略图（共 ${historyStore.strategies.length} 个）：\n${lines.join('\n')}`
}

/** 列出本地缓存的历史版本（keyword 为空时列出全部策略的历史版本） */
function listStrategyVersions(strategyId?: string): string {
  const historyStore = useHistoryStore()
  const all = historyStore.versions
  if (all.length === 0) return "当前没有已保存的策略历史版本"

  const scoped = strategyId ? all.filter(v => v.strategyId === strategyId) : all
  if (scoped.length === 0) {
    return strategyId
      ? `策略 "${strategyId}" 没有历史版本`
      : "当前没有已保存的策略历史版本"
  }

  const sorted = [...scoped].sort(
    (a, b) => new Date(b.saveTime).getTime() - new Date(a.saveTime).getTime()
  )
  const lines = sorted.map(v => {
    const strategy = historyStore.strategies.find(s => s.id === v.strategyId)
    const name = strategy?.name ?? v.strategyId
    const bt = v.backtestResult ? "含回测结果" : "无回测结果"
    const remark = v.remark ? `，备注: ${v.remark}` : ""
    return `- **${name}**（strategyId: \`${v.strategyId}\`）版本 \`${v.id}\` — 保存于 ${new Date(v.saveTime).toLocaleString('zh-CN')}，${bt}${remark}`
  })
  const header = strategyId
    ? `策略 "${strategyId}" 的历史版本（共 ${scoped.length} 个）：`
    : `全部策略历史版本（共 ${scoped.length} 个）：`
  return `${header}\n${lines.join('\n')}`
}

/** 获取单个策略（versionId 为空时取最新版本） */
async function getStrategy(id: string, versionId?: string): Promise<string> {
  const historyStore = useHistoryStore()
  const strategy = historyStore.strategies.find(s => s.id === id)
  if (!strategy) return `未找到策略图 "${id}"`

  // 取指定版本，未指定则取最新版本
  const target = versionId
    ? historyStore.versions.find(v => v.id === versionId && v.strategyId === id)
    : historyStore.getLatestVersion(id)
  if (versionId && !target) {
    return `策略图 "${strategy.name}" (${id}) 没有版本 "${versionId}"`
  }
  if (!target) return `策略图 "${strategy.name}" (${id}) 没有已保存的版本`

  // 加载流程图数据
  const flowData = await historyStore.loadVersionFlowData(target.id)
  if (!flowData) return `策略图 "${strategy.name}" (${id}) 的流程图数据加载失败`

  const prefix = versionId ? `（版本 ${versionId}）` : ""
  return `\`\`\`json\n${JSON.stringify(flowData, null, 2)}\n\`\`\`\n\n_策略: ${strategy.name}${prefix}_`
}

/** 解析节点参数值：兼容 ParamConfig 包装（{value,...}）与裸值两种形态 */
function resolveParamValue(p: any): any {
  if (p && typeof p === "object" && !Array.isArray(p) && "value" in p) return p.value
  return p
}

/** 参数值的可读化输出 */
function formatParamValue(v: any): string {
  if (v === undefined) return "undefined"
  if (v === null) return "null"
  if (typeof v === "string") return v
  if (typeof v === "number") return Number.isFinite(v) ? String(v) : String(v)
  if (typeof v === "boolean") return v ? "true" : "false"
  try {
    return JSON.stringify(v)
  } catch {
    return String(v)
  }
}

/** 提取策略图的节点内容、配置参数与连接关系 */
function formatStrategyGraph(
  strategyName: string,
  strategyId: string,
  versionLabel: string,
  flowData: any,
): string {
  const nodes = Array.isArray(flowData?.nodes) ? flowData.nodes : []
  const edges = Array.isArray(flowData?.edges) ? flowData.edges : []
  const nodeById = new Map<string, any>()
  for (const n of nodes) nodeById.set(String(n?.id ?? ""), n)

  const lines: string[] = []
  lines.push(`**策略图结构** — ${strategyName}（id: \`${strategyId}\`）${versionLabel}`)
  lines.push("")
  lines.push(`**节点内容与配置参数**（共 ${nodes.length} 个节点）:`)
  if (nodes.length === 0) lines.push("  （空）")
  for (const n of nodes) {
    const id = String(n?.id ?? "")
    const label = n?.data?.label ?? `节点${id}`
    const nodeType = n?.data?.nodeType ?? n?.type ?? "unknown"
    lines.push(`- [${id}] ${label}（类型: ${nodeType}）`)
    const params = n?.data?.params
    if (params && typeof params === "object") {
      const entries = Object.entries(params)
      if (entries.length === 0) {
        lines.push("    （无参数）")
      }
      for (const [key, raw] of entries) {
        const conf = raw && typeof raw === "object" && !Array.isArray(raw) ? (raw as any) : undefined
        const pLabel = conf?.label || PARAM_LABELS[key] || key
        lines.push(`    ${pLabel}（${key}）: ${formatParamValue(resolveParamValue(raw))}`)
      }
    }
  }

  lines.push("")
  lines.push(`**连接关系**（共 ${edges.length} 条边）:`)
  if (edges.length === 0) lines.push("  （空）")
  for (const e of edges) {
    const source = String(e?.source ?? "")
    const target = String(e?.target ?? "")
    const sLabel = nodeById.get(source)?.data?.label ?? source
    const tLabel = nodeById.get(target)?.data?.label ?? target
    const srcHandle = e?.sourceHandle ? `，出口 \`${e.sourceHandle}\`` : ""
    const tgtHandle = e?.targetHandle ? `，入口 \`${e.targetHandle}\`` : ""
    lines.push(`- ${sLabel}（${source}） → ${tLabel}（${target}）${srcHandle}${tgtHandle}`)
  }

  return lines.join("\n")
}

/** 查询策略图的节点内容、配置参数与连接关系（keyword=策略 id，versionId 可选） */
async function getStrategyParams(strategyId: string, versionId?: string): Promise<string> {
  const historyStore = useHistoryStore()
  const strategy = historyStore.strategies.find(s => s.id === strategyId)
  if (!strategy) return `未找到策略图 "${strategyId}"`

  let version = versionId
    ? historyStore.versions.find(v => v.id === versionId && v.strategyId === strategyId)
    : historyStore.getLatestVersion(strategyId)

  if (versionId && !version) {
    return `策略图 "${strategy.name}" (${strategyId}) 没有版本 "${versionId}"`
  }
  if (!version) return `策略图 "${strategy.name}" (${strategyId}) 没有已保存的版本`

  const flowData = await historyStore.loadVersionFlowData(version.id)
  if (!flowData) return `策略图 "${strategy.name}" (${strategyId}) 的流程图数据加载失败`

  const versionLabel = `，版本 \`${version.id}\`（${new Date(version.saveTime).toLocaleString('zh-CN')}）`
  return formatStrategyGraph(strategy.name, strategyId, versionLabel, flowData)
}

/* === 策略图差异比对（生成修改提案用） === */

/** 常见参数名 → 人类可读名称 */
const PARAM_LABELS: Record<string, string> = {
  threshold: '阈值',
  stop_loss: '止损线',
  stop_loss_threshold: '止损阈值',
  take_profit: '止盈线',
  trailing_stop: '追踪止损',
  weight: '权重',
  position_size: '仓位',
  position_ratio: '仓位比例',
  max_position: '最大持仓',
  lookback: '回看周期',
  period: '周期',
  source: '数据源',
  field: '字段',
  frequency: '频率',
}

/**
 * 比对两份策略图，产出修改操作列表。
 * 只比对节点与节点参数（params），不比对位置（position）与连线（edges），
 * 避免纯排版调整被当成实质修改。
 */
export function diffStrategyGraphs(before: any, after: any): PatchOp[] {
  const ops: PatchOp[] = []
  const beforeNodes = new Map<string, any>((before?.nodes || []).map((n: any) => [String(n.id), n]))
  const afterNodes = new Map<string, any>((after?.nodes || []).map((n: any) => [String(n.id), n]))

  // 新增节点
  for (const [id, node] of afterNodes) {
    if (beforeNodes.has(id)) continue
    ops.push({
      op: 'add',
      nodeId: id,
      nodeLabel: node.data?.label,
      path: 'node',
      label: `新增节点「${node.data?.label || id}」`,
      after: node,
    })
  }

  // 删除节点
  for (const [id, node] of beforeNodes) {
    if (afterNodes.has(id)) continue
    ops.push({
      op: 'remove',
      nodeId: id,
      nodeLabel: node.data?.label,
      path: 'node',
      label: `删除节点「${node.data?.label || id}」`,
      before: node,
    })
  }

  // 参数修改
  for (const [id, afterNode] of afterNodes) {
    const beforeNode = beforeNodes.get(id)
    if (!beforeNode) continue

    const beforeParams = beforeNode.data?.params || {}
    const afterParams = afterNode.data?.params || {}
    const keys = new Set([...Object.keys(beforeParams), ...Object.keys(afterParams)])
    const nodeLabel = afterNode.data?.label || id

    for (const key of keys) {
      const b = beforeParams[key]
      const a = afterParams[key]
      if (JSON.stringify(b) === JSON.stringify(a)) continue
      ops.push({
        op: 'update',
        nodeId: id,
        nodeLabel,
        path: `params.${key}`,
        label: `${nodeLabel} · ${PARAM_LABELS[key] || key}`,
        before: b,
        after: a,
      })
    }
  }

  return ops
}

/**
 * 把策略图写入版本历史。
 * 这是「应用修改」的唯一写入口 —— Agent 的任何改动都必须经过用户确认才会调用它。
 */
export async function applyStrategyUpdate(
  id: string,
  flowData: any,
  remark?: string,
): Promise<{ ok: boolean; versionId?: string; message: string }> {
  const historyStore = useHistoryStore()
  const strategy = historyStore.strategies.find((s) => s.id === id)
  if (!strategy) {
    return { ok: false, message: `未找到策略图 "${id}"` }
  }

  try {
    const versionId = await historyStore.addVersion(
      id,
      flowData,
      remark || `Agent 更新 ${new Date().toLocaleString('zh-CN')}`,
    )
    await historyStore.touchStrategy(id)
    return { ok: true, versionId, message: `已写入版本 ${versionId}` }
  } catch (error) {
    const reason = error instanceof Error ? error.message : String(error)
    return { ok: false, message: `写入策略版本失败：${reason}` }
  }
}

/**
 * 生成策略修改提案（不写入任何数据）。
 * 产出 PatchArtifact，由用户在界面上确认后才写入。
 */
async function proposeStrategyUpdate(id: string, data: any): Promise<ToolArtifactResult> {
  const historyStore = useHistoryStore()
  const strategy = historyStore.strategies.find((s) => s.id === id)
  if (!strategy) {
    return { text: `未找到策略图 "${id}"，请先使用 create_strategy 创建` }
  }

  // 解析并规范化策略图数据
  const sourceFlowData = data?.nodes && data?.edges ? data : data?.graph || data
  let flowData: any
  try {
    flowData = normalizeStrategyGraphNodes(sourceFlowData)
  } catch (error) {
    const reason = error instanceof Error ? error.message : String(error)
    return { text: `策略图 "${strategy.name}" (${id}) 提案生成失败：${reason}` }
  }

  // 校验结构
  const validation = validateStrategyGraph(flowData)

  // 取当前版本作为 diff 基线
  const latestVersion = historyStore.getLatestVersion(id)
  let currentFlow: any = null
  if (latestVersion) {
    try {
      currentFlow = await historyStore.loadVersionFlowData(latestVersion.id)
    } catch {
      currentFlow = null
    }
  }

  const ops = currentFlow ? diffStrategyGraphs(currentFlow, flowData) : []

  const summary = ops.length
    ? `共 ${ops.length} 处修改`
    : currentFlow
      ? '与当前版本无实质差异'
      : '当前策略尚无已保存版本，本次将创建首个版本'

  const artifact = makeArtifact(
    'patch',
    `策略修改提案 · ${strategy.name}`,
    {
      summary,
      target: {
        strategyId: id,
        strategyName: strategy.name,
        versionBefore: latestVersion?.id,
      },
      ops,
      validation,
      graph: { nodes: flowData.nodes || [], edges: flowData.edges || [] },
    },
    {
      subtitle: summary,
      source: `strategy · propose_update · ${id}`,
      actions: [
        {
          id: 'apply-patch',
          kind: 'apply_patch',
          label: '应用到策略画布',
          handler: 'strategy.apply_patch',
          params: { strategyId: id },
          pendingLabel: '写入中…',
          doneLabel: '已应用',
        },
      ],
      ui: { height: undefined },
    },
  )

  const lines = [
    `已生成策略修改提案（**未写入**，需用户确认）：`,
    `- 策略: ${strategy.name} (${id})`,
    `- ${summary}`,
  ]
  if (ops.length) {
    lines.push(`- 修改明细:`)
    ops.forEach((op) => {
      lines.push(
        `  · [${op.op}] ${op.label}` +
        (op.op === 'update' ? `：${JSON.stringify(op.before)} → ${JSON.stringify(op.after)}` : ''),
      )
    })
  }
  if (!validation.valid) {
    lines.push(`- ⚠️ 结构校验未通过：${validation.errors.join('；')}`)
  }
  lines.push(`提案已展示在对话流中，用户确认后才会写入版本历史。`)

  return { text: lines.join('\n'), artifact }
}

/**
 * 策略图更新的直写入口已移除
 *
 * 以前 update_strategy 直接调用 applyStrategyUpdate 写库，绕过了用户确认 ——
 * 与 propose_update「只出 diff、用户确认才写」的范式冲突，也是一个静默改写策略图的后门。
 * 现在 update_strategy 与 propose_update 走同一条路：产出提案 → 用户确认 → apply_patch 写入。
 */

/** 删除策略图（由「待确认动作」调用） */
export async function deleteStrategyById(id: string): Promise<string> {
  const historyStore = useHistoryStore()
  const strategy = historyStore.strategies.find(s => s.id === id)
  if (!strategy) return `未找到策略图 "${id}"`

  await historyStore.removeStrategy(id)
  // 清理本地模型文件
  try {
    const { ipcRenderer } = await import('electron')
    await ipcRenderer.invoke('model-delete-strategy', strategy.name)
  } catch { /* IPC 不可用时静默跳过 */ }
  return `策略图 "${strategy.name}" (${id}) 及其所有版本已删除`
}

/** 创建策略图 */
async function createStrategy(name: string, data: any): Promise<string> {
  const historyStore = useHistoryStore()

  // 解析并规范化策略图数据
  const sourceFlowData = data.nodes && data.edges ? data : data.graph || data
  let flowData: any
  try {
    flowData = normalizeStrategyGraphNodes(sourceFlowData)
  } catch (error) {
    const reason = error instanceof Error ? error.message : String(error)
    return `策略图 "${name}" 创建失败：${reason}`
  }

  // 验证策略图结构
  const validation = validateStrategyGraph(flowData)
  if (!validation.valid) {
    return [
      `策略图 "${name}" 创建失败：结构验证未通过`,
      ``,
      `错误信息：`,
      ...validation.errors.map(e => `- ${e}`),
      ``,
      `修正建议：`,
      ...validation.suggestions.map(s => `- ${s}`)
    ].join('\n')
  }

  // 创建新策略
  const strategyId = await historyStore.addStrategy(name)

  // 保存为第一个版本
  const versionId = await historyStore.addVersion(strategyId, flowData, `初始版本 ${new Date().toLocaleString('zh-CN')}`)

  // 返回创建结果 + 策略图 JSON 内容（方便调试检查）
  return [
    `✅ 策略图 "${name}" 已创建`,
    `- 策略 ID: \`${strategyId}\``,
    `- 版本 ID: \`${versionId}\``,
    `- 节点数: ${flowData.nodes.length}`,
    `- 边数: ${flowData.edges.length}`,
    ``,
    `策略图结构：`,
    `\`\`\`json`,
    JSON.stringify(flowData, null, 2),
    `\`\`\``
  ].join('\n')
}

/* ============================================================================
 * 写操作执行函数（副作用代码所在）
 * ========================================================================== */

/**
 * 创建策略图（写操作）
 *
 * 写入 historyStore：新建策略 + 存首个版本。
 */
export async function executeCreateStrategy(
  params: any,
  ctx?: ActionExecContext,
): Promise<ActionExecResult> {
  const data = params?.data
  if (!data) throw new Error("create_strategy 需要提供 data 参数（策略图 JSON）")

  const strategyName = data.graph?.name || data.name || "未命名策略"
  const text = await createStrategy(strategyName, data)
  // createStrategy 用文案返回结构校验失败，这里转成 Error
  if (text.includes("创建失败")) throw new Error(text)

  return { text }
}

/**
 * 删除策略图（写操作，不可逆）
 *
 * 删策略 + 全部版本历史 + 本地模型文件。
 */
export async function executeDeleteStrategy(
  params: any,
  ctx?: ActionExecContext,
): Promise<ActionExecResult> {
  const keyword = params?.keyword
  if (!keyword) throw new Error("delete_strategy 需要提供 keyword 参数（策略 id）")

  const text = await deleteStrategyById(keyword)
  return { text }
}

// === Signal 公式语法文档 ===

function getSignalSyntaxDoc(): string {
  return `# Signal 公式语法

Signal 节点使用类 C 表达式语法生成买卖信号，公式分为 \`buy\` 和 \`sell\` 两部分。

## 变量来源（核心规则）

**公式中的变量名只能来自 Signal 节点的前驱节点（直接相连的上游节点）的输出。**

### 如何确定可用变量

1. 查看 Signal 节点的上游节点是谁（通过 edges 的 target 指向 Signal 节点）
2. 使用 \`strategy(action="get_node_info", keyword="上游节点类型")\` 查看该节点的 outputs 字段
3. 这些 outputs 就是公式中可以使用的变量名

### 常见前驱节点及其输出

| 前驱节点类型 | 可用变量 | 示例 |
|-------------|---------|------|
| Input（数据输入） | close, open, high, low, volume | \`close[t]\`, \`volume[t]\` |
| Function（指标计算） | 根据方法不同而不同 | MA: \`MA_5[t]\`, STD: \`STD_20[t]\`, Return: \`ReturnRate[t]\` |
| ML 模型 | prediction | \`prediction[t]\` |

### 变量引用格式

格式：\`变量名[时间索引]\`
- \`close[t]\` — 当前时刻收盘价
- \`MA_5[t-1]\` — 前 1 个时刻的 5 日均线
- \`ReturnRate[t-5]\` — 前 5 个时刻的收益率

时间索引支持：
- \`[t]\` — 当前时刻（最新值）
- \`[t-N]\` — 前 N 个时刻（如 \`[t-1]\`, \`[t-5]\`）
- \`[N]\` — 绝对索引位置（如 \`[0]\`）

## 运算符
- **比较运算**: \`>\`, \`<\`, \`>=\`, \`<=\`, \`==\`, \`!=\`
- **算术运算**: \`+\`, \`-\`, \`*\`, \`/\`
- **逻辑运算**: \`and\`, \`or\`, \`not\` / \`!\` （优先级：\`or\` < \`and\` < \`not\`/ \`!\` < 比较运算）

## 截面函数（对股票池所有股票计算）
- \`topk(表达式, k)\` — 值最大的前 k 只股票返回 true
- \`bottomk(表达式, k)\` — 值最小的前 k 只股票返回 true
- \`rank(表达式)\` — 返回 0~1 的排名归一化值（最高 1.0，最低 0.0），并列取平均名次
- \`pct(表达式)\` — 返回截面百分位排名（最高 1.0，最低 1/N），并列取平均名次；等价于 pandas \`rank(pct=True)\`
- \`pct(表达式, p)\` — 返回截面的 p 分位数（p∈[0,1]，线性插值），所有标的一个标量值
- \`zscore(表达式)\` — Z-Score 标准化：(x - mean) / std

> 排名类函数在**有效值之间**排名；值为 NaN 的标的（数据缺失，如基本面尚未公告）输出 NaN，不参与排名，也不会被 \`topk\`/\`bottomk\` 选中。

## 典型示例

### CTA 趋势跟踪
\`\`\`
buy: topk(ReturnRate[t], 2)
sell: bottomk(ReturnRate[t], 2)
\`\`\`

### 均值回归
\`\`\`
buy: zscore(close[t]) < -2
sell: zscore(close[t]) > 2
\`\`\`

### 多因子选股
\`\`\`
buy: rank(ReturnRate[t]) > 0.7 and rank(volume[t]) > 0.5
sell: rank(ReturnRate[t]) < 0.3
\`\`\`

### 动量突破
\`\`\`
buy: close[t] > high[t-5] and volume[t] > volume[t-1] * 1.5
sell: close[t] < MA_5[t]
\`\`\`

### 逻辑运算
\`\`\`
buy: ReturnRate[t] > 0.03 and STD[t] < 0.02
sell: not (ReturnRate[t] < -0.05)
buy: MA_5[t] > MA_10[t] or close[t] > high[t-1]
\`\`\`

## 重要注意事项
1. **变量必须来自前驱节点**：公式中的变量名只能是 Signal 节点的前驱节点输出，不能使用未连接的节点输出
2. **比较运算必须带时间索引**：\`close[t] > 3000\` 正确，\`close > 3000\` 错误（不能直接比较 Vector）
3. \`not\` 优先级高于比较运算符：\`not a > b\` 等价于 \`not (a > b)\`
4. 避免 \`not topk(...)\` 作为卖出条件：应使用 \`bottomk(...)\` 替代
5. 同一股票同时触发买卖：系统会输出警告并跳过该信号
6. 不允许做空时：无持仓股票的 SELL 信号会被过滤为 HOLD
7. 已持仓不追加：已持仓股票的 BUY 信号会被过滤为 HOLD`
}

// === Formula 公式计算使用指南 ===

function getFormulaSyntaxDoc(): string {
  return `# Formula 公式语法

Formula 节点通过自定义公式对输入数据进行计算，输出数值结果。

## 与 Signal 节点的区别

| | Signal 节点 | Formula 节点 |
|---|---|---|
| 输出类型 | TradeAction (BUY/SELL/HOLD) | double (数值结果) |
| 用途 | 生成交易信号 | 任意数值计算 |
| 公式结果 | 必须为布尔值 | 可以是任意数值 |
| 时间索引 | 必须带 [t] | 可选 |

## 变量来源

公式中的变量名来自 Formula 节点的前驱节点（直接相连的上游节点）的输出。

### 如何确定可用变量

1. 查看 Formula 节点的上游节点是谁
2. 使用 \`strategy(action="get_node_info", keyword="上游节点类型")\` 查看该节点的 outputs 字段
3. 这些 outputs 就是公式中可以使用的变量名

### 变量引用格式

格式：\`变量名[时间索引]\`
- \`A[t]\` — 当前时刻的值
- \`MA_5[t-1]\` — 前 1 个时刻的值
- \`ReturnRate[t-5]\` — 前 5 个时刻的值

时间索引支持：
- \`[t]\` — 当前时刻（最新值）
- \`[t-N]\` — 前 N 个时刻
- 省略时间索引 — 使用最新值

## 运算符
- **算术运算**: \`+\`, \`-\`, \`*\`, \`/\`
- **括号**: \`(...)\`
- **逻辑运算**: \`and\`, \`or\`, \`not\` / \`!\`

## 截面函数（对所有标的联合计算）
- \`topk(表达式, k)\` — 值最大的前 k 个标的返回 1，其余返回 0
- \`bottomk(表达式, k)\` — 值最小的前 k 个标的返回 1，其余返回 0
- \`rank(表达式)\` — 返回 0~1 的排名归一化值（最高 1.0，最低 0.0），并列取平均名次
- \`pct(表达式)\` — 返回截面百分位排名（最高 1.0，最低 1/N），并列取平均名次；等价于 pandas \`rank(pct=True)\`
- \`pct(表达式, p)\` — 返回截面的 p 分位数（p∈[0,1]，线性插值），所有标的一个标量值
- \`zscore(表达式)\` — Z-Score 标准化：(x - mean) / std

> 排名类函数在**有效值之间**排名；值为 NaN 的标的（数据缺失，如基本面尚未公告）输出 NaN，不参与排名，也不会被 \`topk\`/\`bottomk\` 选中。

## 典型示例

### 加权平均
\`\`\`
A * 0.5 + B * 0.3 + C * 0.2
\`\`\`

### 差值计算
\`\`\`
MA_short[t] - MA_long[t]
\`\`\`

### 排名得分
\`\`\`
rank(ReturnRate[t]) * 0.6 + rank(volume[t]) * 0.4
\`\`\`

### 条件打分
\`\`\`
(RSI[t] > 50 ? 1 : -1) * ZScore[t]
\`\`\`

## 重要注意事项
1. **变量来自上游节点**：公式中的变量名只能是 Formula 节点前驱节点的输出
2. **输出是连续数值**：与 Signal 节点输出 BUY/SELL 不同，Formula 输出数值结果
3. **截面函数改变语义**：使用 topk/rank/zscore 时，公式对所有标的联合计算
4. **时间索引可选**：\`RSI\` 使用最新值，\`RSI[t-1]\` 使用前一时刻值`
}

// === HMM 市场状态识别使用指南 ===

function getHMMUsageGuide(): string {
  return `# HMM 市场状态识别使用指南

## 何时使用
- 需要识别市场状态（牛市/熊市/震荡）并据此调整策略行为
- 需要根据状态转移概率预测未来市场走向
- 需要在不同市场状态下使用不同的交易逻辑（如牛市追涨、熊市防守）

## 典型策略流
\`\`\`
[Input 数据输入] → [HMM 市场状态识别] → [Signal 交易信号] → [Portfolio] → [Execution]
                        ↓
                  输出 4 个变量到 context
\`\`\`

## 输出变量说明（Signal 公式中可用）

| 变量名 | 类型 | 说明 |
|--------|------|------|
| \`hmm_state\` | 整数时间序列 | 当前最可能的隐状态编号（0, 1, 2...），如 n_states=3 则值为 0/1/2 |
| \`hmm_probs\` | 向量时间序列 | 各状态的概率分布，长度为 n_states，如 [0.7, 0.2, 0.1] 表示 70% 概率为状态 0 |
| \`hmm_probs_{j}\` | 时间序列 | 第 j 个状态的概率（逐 bar），公式里用列索引 \`hmm_probs[j]\` 读取 |
| \`hmm_transition\` | 向量时间序列 | 状态转移矩阵展平，长度为 n_states²，按行优先排列：A[0,0], A[0,1], ..., A[N-1,N-1] |
| \`hmm_duration\` | 向量时间序列 | 各状态的期望持续时间（天），长度为 n_states |

## 训练机制
- **离线批量训练**：每 \`retrain_interval\` 天用过去 \`train_window\` 天数据重新训练
- **预热期**：前 \`warmup_period\` 天不输出状态（模型未训练）
- **滑动窗口**：缓冲区满后每次左移一位追加新观测

## Signal 公式中的用法

HMM 输出的是**时间序列**，在 Signal 公式中需带时间索引 \`[t]\` 引用；
概率向量按列拆成了 \`hmm_probs_{j}\` 时间序列，用列索引 \`[j]\` 读取第 j 个状态：

\`\`\`
// 基于状态编号的简单规则
buy: hmm_state[t] == 0    // 状态 0 时买入（假设 0 = 牛市）
sell: hmm_state[t] == 2   // 状态 2 时卖出（假设 2 = 熊市）

// 基于状态概率的高置信度规则
buy: hmm_state[t] == 0 and hmm_probs[0] > 0.7   // 高置信度牛市

// 结合技术指标的状态过滤
buy: close[t] > MA_5[t] and hmm_state[t] == 0   // 金叉 + 牛市状态
sell: close[t] < MA_5[t] and hmm_state[t] == 2  // 死叉 + 熊市状态

// 基于状态转移的预测（转移矩阵展平后索引）
// 例：n_states=3 时，A[0,1] 在 hmm_transition[1]，A[1,2] 在 hmm_transition[5]
\`\`\`

## 参数建议
- **n_states**：一般 2-3 即可
  - 2 状态：牛/熊
  - 3 状态：牛/震荡/熊（推荐）
- **train_window**：252（一年交易日）
- **retrain_interval**：60（约一季度重训一次）
- **warmup_period**：60（给模型足够的预热时间）
- **features**：建议包含 close 和一个波动率指标，如 \`close,volatility\`

## 注意事项
1. 状态编号（0, 1, 2）的具体含义由模型训练决定，**不保证** 0=牛市、1=震荡、2=熊市
2. 建议先用简单策略测试，观察输出状态与实际市场状态的对应关系
3. 预热期内 HMM 节点返回 Skip，下游 Signal 节点收不到数据会跳过处理
4. HMM 节点必须在 Input 节点之后，Signal 节点之前`
}

// === EMD 分解使用指南 ===

function getEMDUsageGuide(): string {
  return `# EMD 分解使用指南

## 何时使用
- 需要将非平稳时间序列（如价格、收益率）分解为多个本征模态函数（IMF）
- 需要降噪或多尺度分析（如分离高频噪声和低频趋势）
- 需要提取不同时间尺度的特征供 Signal 节点使用

## 典型策略流
\`\`\`
[Input 数据输入] → [EMD 分解] → [Signal 交易信号] → [Portfolio] → [Execution]
                        ↓
                  输出多个 IMF 分量到 context
\`\`\`

## 输出变量说明（Signal 公式中可用）

EMD 节点对每个输入时间序列输出 \`numIMFs\` 个 IMF 分量，命名规则为：

| 变量名 | 说明 |
|--------|------|
| \`{label}.IMF_0\` | 第 0 个 IMF 分量（最高频，波动最大） |
| \`{label}.IMF_1\` | 第 1 个 IMF 分量 |
| \`{label}.IMF_2\` | 第 2 个 IMF 分量 |
| \`...\` | ... |
| \`{label}.IMF_{N-1}\` | 第 N-1 个 IMF 分量（最低频，接近趋势） |

- \`label\` 是 EMD 节点在策略图中的标签名（可在节点参数中修改）
- 分量编号从 0 开始，\`IMF_0\` 频率最高，编号越大频率越低
- 所有输出均为**双精度浮点时间序列**（Double_TimeSeries）

## Signal 公式中的用法

EMD 输出的是**时间序列**，在 Signal 公式中需带时间索引 \`[t]\` 引用：

\`\`\`
// 使用最高频分量作为动量指标
buy: node1.IMF_0[t] > 0.5
sell: node1.IMF_0[t] < -0.5

// 使用低频分量判断趋势方向
buy: node1.IMF_3[t] > 0  // 低频分量为正，上升趋势
sell: node1.IMF_3[t] < 0 // 低频分量为负，下降趋势

// 组合多个分量
buy: node1.IMF_0[t] > 0 and node1.IMF_2[t] > 0  // 高频和低频同向
sell: node1.IMF_0[t] < node1.IMF_1[t]  // 高频低于中频，短期走弱

// 与原始价格结合使用
buy: close[t] > MA_5[t] and node1.IMF_0[t] > 0  // 金叉 + 高频动量为正
\`\`\`

## 参数建议
- **numIMFs**：一般 3~8 即可
  - 3~5：适合短期交易，保留主要波动特征
  - 5~8：适合多尺度分析，分离更精细
  - 过大（>10）会导致计算缓慢且分量物理意义不清晰
- **输入数据**：建议使用收益率而非原始价格，或先做标准化

## 注意事项
1. IMF 分量的物理意义由数据本身决定，不保证 IMF_0 一定是噪声或趋势
2. EMD 分解计算量较大，建议在前置节点做好数据过滤（如只选关注的股票）
3. EMD 节点必须在 Input 节点之后，Signal 节点之前
4. 分解后的 IMF 分量数量等于输入的 numIMFs 参数，Signal 公式中可用的变量名由节点的 label 决定`
}


// === Resample 数据重采样使用指南 ===

function getResampleUsageGuide(): string {
  return `# 数据重采样节点使用指南

## 何时使用
- 需要将高频数据（秒级/分钟级）转换为低频数据（小时/日级）供趋势判断模块使用
- 需要多时间框架分析（如 1min 交易信号 + 1h 趋势判断）
- HMM/EMD 等因果推理节点需要在较低频率上运行以减少噪声

## 典型策略流
\`\`\`
[Input freq=1min] → [Resample target_freq=1h] → [HMM n_states=3] → [Signal] → [Portfolio] → [Execution]
                         ↓
                   每小时输出一次聚合后的 bar 数据
\`\`\`

## 数据流说明

**输入**：上游节点每个 bar 输出的所有属性（如 close/open/high/low/volume）

**处理**：
- 内部缓存每个 bar 的数据
- 当达到目标频率边界时，输出聚合后的 bar
- 未达到边界时，返回 Skip（下游节点不执行）

**输出**：为每个输入属性生成对应的重采样输出，命名规则为 \`{原key}_resampled\`
- close → close_resampled
- open → open_resampled
- volume → volume_resampled
- ...

## OHLCV 聚合规则

| 属性类型 | 聚合方式 | 说明 |
|----------|---------|------|
| price 类（close/open/high/low） | OHLC 标准聚合 | open=首值, high=最大值, low=最小值, close=末值 |
| volume 类（包含 volume/vol 关键字） | 求和 | 所有 bar 的 volume 累加 |
| 其他属性 | 取末值 | 使用最后一个 bar 的值 |

## 支持的频率选项

| 选项 | 说明 | 间隔（秒） |
|------|------|-----------|
| 1m | 1 分钟 | 60 |
| 5m | 5 分钟 | 300 |
| 15m | 15 分钟 | 900 |
| 30m | 30 分钟 | 1800 |
| 1h | 1 小时 | 3600 |
| 2h | 2 小时 | 7200 |
| 4h | 4 小时 | 14400 |
| 1d | 1 天 | 86400 |

## 参数建议
- **target_freq**：根据下游节点的决策频率选择
  - HMM 趋势判断：推荐 \`1h\` 或 \`4h\`
  - 日线策略：推荐 \`1d\`
  - 短线交易：推荐 \`5m\` 或 \`15m\`

## Signal 公式中的用法

Resample 输出的是**时间序列**，在 Signal 公式中需带时间索引 \`[t]\` 引用：

\`\`\`
// 使用重采样后的收盘价
buy: close_resampled[t] > MA_20[t]
sell: close_resampled[t] < MA_20[t]

// 结合 HMM 状态的多频率策略
buy: hmm_state[t] == 0 and close_resampled[t] > open_resampled[t]
sell: volume_resampled[t] > MA_volume_20[t] * 1.5
\`\`\`

## 注意事项
1. ResampleNode 不会改变 Input 节点的原始频率，只是在内部缓存并聚合
2. 未完成聚合的 bar 不会触发下游节点（返回 Skip）
3. 输出 key 带有 \`_resampled\` 后缀，避免与上游原始数据冲突
4. 下游节点（如 HMM、Function）需要引用带后缀的 key（如 \`close_resampled\`）
5. 建议将 ResampleNode 放在 Input 和 HMM/Function 之间`
}

// === 多频率行情输入使用指南 ===

function getMultiFreqUsage(): string {
  return `# 多频率行情输入（日线 + 周线）

## 概述

\`input\` 节点的 \`freq\` 支持 \`1w\`，用于在同一个策略图里同时使用日频和周频数据。
典型场景是「日频信号 + 周频状态过滤」。

**关键点：周线由日线在引擎内聚合而成，不是单独的数据源。** 基础数据始终是日线，
引擎按 ISO 周年周号（周一为首日）聚合成周线，因此无需额外的行情文件。

## 输入节点配置

\`\`\`json
{ "label": "周线视图", "nodeType": "input",
  "params": { "source": "股票", "code": ["sz.000001"], "freq": "1w" } }
\`\`\`

周频输入会**同时**输出两套序列：

| key | 含义 |
|-----|------|
| \`sz.000001.close\` | 日线收盘（后复权） |
| \`sz.000001.close_w\` | 周线收盘（后复权，ISO 周聚合） |
| \`sz.000001.org_close_w\` | 周线收盘（原始价） |
| \`sz.000001.high_w\` / \`low_w\` / \`open_w\` | 周内最高 / 最低 / 首个交易日开盘 |
| \`sz.000001.volume_w\` | 周内成交量之和 |

## 周线聚合语义（完成周滞后）

周线 bar 采用**完成周滞后一周**的语义，与 KBarBuilder 只发完成 bar 的行为一致：

- 周频序列只在**本周走完**后才追加一个点，即下周一才对下游可见
- 周内任一日读到的周频值，都恒等于**上一周**的定稿值
- 因此不存在前视风险，也不会有周内逐日跳变
- 代价是状态最多滞后 5 个交易日；回测区间内最后一周不完整，不产出

## 窗口单位：bar，不是时间

\`function\` 节点的 \`range\` 单位是 **bar 数**，不再带 s/m/h/d 后缀。这让窗口长度
与频率彻底解耦：

- 挂在日频输入下：\`range=20\` 是 20 个交易日
- 挂在周频输入（\`freq=1w\`）下：\`range=20\` 是 20 周

**这正是多频率策略能正确工作的原因**——不需要任何「时间 → bar」的换算。

## 完整示例：日频信号 + 周频状态过滤

\`\`\`json
{
  "nodes": [
    { "id": "1", "data": { "label": "日线", "nodeType": "input",
      "params": { "source": "股票", "code": ["sz.000001"], "freq": "1d" } } },
    { "id": "2", "data": { "label": "周线", "nodeType": "input",
      "params": { "source": "股票", "code": ["sz.000001"], "freq": "1w" } } },
    { "id": "3", "data": { "label": "周线MA", "nodeType": "function",
      "params": { "method": "MA", "range": 10 } } },
    { "id": "4", "data": { "label": "日线MA", "nodeType": "function",
      "params": { "method": "MA", "range": 5 } } },
    { "id": "5", "data": { "label": "信号", "nodeType": "signal",
      "params": { "buy": "...", "sell": "..." } } },
    { "id": "6", "data": { "label": "组合", "nodeType": "portfolio",
      "params": { "positionRatio": 1.0 } } },
    { "id": "7", "data": { "label": "执行", "nodeType": "execution",
      "params": { "commission": 0.0003, "stampDuty": 0.001 } } }
  ]
}
\`\`

节点 3 的 \`range=10\` 自动表示 **10 周**，节点 4 的 \`range=5\` 是 **5 个交易日**，
两者写在同一份配置里不会互相干扰。

## 注意事项

1. 周频输入的基础数据仍是日线，所以需要至少覆盖目标回测区间起点往前 1 周
2. 同图可有多个 input 节点；同 symbol 的日线与周线靠 \`_w\` 后缀区分，不会互相覆盖
3. 周频序列增长慢于日线，下游窗口指标因此自动按周计算
4. 若只想做单纯的周频门控（如判断周频值与日频值的相对关系），无需 ResampleNode
`
}

// === 策略图约束规则 ===

function getFlowConstraints(): string {
  return `# 策略图（Flow）约束规则

## 节点结构

每个节点必须包含以下字段：

\`\`\`json
{
  "id": "1",
  "type": "custom",
  "data": {
    "label": "数据输入",
    "nodeType": "input",
    "params": { ... }
  },
  "position": { "x": 100, "y": 200 }
}
\`\`\`

**字段说明**：
- \`id\`：字符串，唯一标识，建议用数字字符串如 "1", "2", "3"
- \`type\`：固定为 \`"custom"\`，不可修改
- \`data.label\`：节点显示名称，需与 nodeType 匹配（见下表）
- \`data.nodeType\`：节点类型，决定节点行为
- \`data.params\`：节点参数，根据 nodeType 不同而不同
- \`position\`：布局坐标，建议从左到右排列（x 递增）

## 必需节点

创建策略图时，必须包含以下 4 类节点：

| nodeType | data.label | 必填参数 | 示例 |
|----------|------------|----------|------|
| \`input\` | "数据输入" | source, code, freq | \`{ source: "股票", code: ["sz.000001"], freq: "1d" }\` |
| \`signal\` | "交易信号生成" | buy, sell | \`{ buy: "close[t] > MA_5[t]", sell: "close[t] < MA_5[t]" }\` |
| \`portfolio\` | "投资组合" | positionRatio | \`{ positionRatio: 1.0 }\` |
| \`execution\` | "执行交易" | commission, stampDuty | \`{ commission: 0.0003, stampDuty: 0.001 }\` |

## Edge（连线）结构

\`\`\`json
{
  "id": "1-close->2",
  "source": "1",
  "target": "2",
  "sourceHandle": "1-close",
  "targetHandle": "2",
  "type": "default",
  "markerEnd": { "type": "arrowclosed" },
  "style": { "stroke": "#666" }
}
\`\`\`

**端点命名规则（极易出错）**：

1. **Input 节点的输出端点**：格式为 \`{节点id}-{字段名}\`
   - 示例：\`"1-close"\`, \`"1-open"\`, \`"1-high"\`, \`"1-low"\`, \`"1-volume"\`

2. **其他所有节点的输入/输出端点**：直接使用节点 ID
   - 示例：\`"2"\`, \`"3"\`, \`"4"\`

**Edge ID 格式**：\`{source}-{sourceHandle}->{target}\`

## 数据流向

\`\`\`
[Input] → [Function/ML 可选] → [Signal] → [Portfolio] → [Execution]
\`\`\`

## 完整示例（均线交叉策略）

\`\`\`json
{
  "nodes": [
    {
      "id": "1",
      "type": "custom",
      "data": { "label": "数据输入", "nodeType": "input", "params": { "source": "股票", "code": ["sz.000001"], "freq": "1d" } },
      "position": { "x": 100, "y": 200 }
    },
    {
      "id": "2",
      "type": "custom",
      "data": { "label": "交易信号生成", "nodeType": "signal", "params": { "buy": "MA_5[t] >= MA_15[t]", "sell": "MA_5[t] < MA_15[t]" } },
      "position": { "x": 400, "y": 200 }
    },
    {
      "id": "3",
      "type": "custom",
      "data": { "label": "投资组合", "nodeType": "portfolio", "params": { "positionRatio": 1.0 } },
      "position": { "x": 700, "y": 200 }
    },
    {
      "id": "4",
      "type": "custom",
      "data": { "label": "执行交易", "nodeType": "execution", "params": { "commission": 0.0003, "stampDuty": 0.001 } },
      "position": { "x": 1000, "y": 200 }
    }
  ],
  "edges": [
    { "id": "1-close->2", "source": "1", "target": "2", "sourceHandle": "1-close", "targetHandle": "2", "type": "default", "markerEnd": { "type": "arrowclosed" }, "style": { "stroke": "#666" } },
    { "id": "2->3", "source": "2", "target": "3", "sourceHandle": "2", "targetHandle": "3", "type": "default", "markerEnd": { "type": "arrowclosed" }, "style": { "stroke": "#666" } },
    { "id": "3->4", "source": "3", "target": "4", "sourceHandle": "3", "targetHandle": "4", "type": "default", "markerEnd": { "type": "arrowclosed" }, "style": { "stroke": "#666" } }
  ]
}
\`\`\``
}

// === 远程 service 策略查询 ===

/**
 * 查询远程 service 上已部署的策略（GET /v0/strategy）
 *
 * 返回体：{ strategies: StrategyStatus[], failed: StrategyInitFailure[] }
 * includePools=true 时附带每条策略的 symbols 标的池。
 */
async function queryRemoteStrategies(includePools: boolean): Promise<ToolArtifactResult> {
  const axios = await import("axios")
  if (!applyAuthHeader(axios.default)) {
    return { text: "错误：查询远程 service 策略需要先登录（本地没有 token）" }
  }

  const response = await axios.default.get("/v0/strategy", {
    params: includePools ? { include: "pools" } : undefined,
  })

  const d = response.data
  const strategies = Array.isArray(d) ? d : (d?.strategies ?? [])
  const failed = Array.isArray(d?.failed) ? d.failed : []

  if (strategies.length === 0 && failed.length === 0) {
    return { text: "远程 service 上没有已部署的策略" }
  }

  const lines: string[] = [
    `**远程 service 策略** — 已部署 ${strategies.length} 个` +
      (failed.length > 0 ? `，初始化失败 ${failed.length} 个` : ""),
  ]

  for (const s of strategies.slice(0, 50)) {
    const parts: string[] = [s.running ? "运行中" : "已停止"]
    if (s.executionMode) parts.push(`执行模式=${s.executionMode}`)
    if (s.epochCount !== undefined) parts.push(`运行轮数=${s.epochCount}`)
    if (s.allocatedCapital !== undefined) parts.push(`分配资金=${s.allocatedCapital}`)
    if (s.usedCapital !== undefined) parts.push(`占用资金=${s.usedCapital}`)
    if (s.availableCapital !== undefined) parts.push(`可用资金=${s.availableCapital}`)
    if (s.lastHeartbeat) {
      parts.push(`最后心跳=${new Date(s.lastHeartbeat).toLocaleString("zh-CN")}`)
    }
    if (Array.isArray(s.symbols) && s.symbols.length > 0) {
      parts.push(`标的池=[${s.symbols.join(", ")}]`)
    }
    lines.push(`- **${s.name}** — ${parts.join("，")}`)
  }
  if (strategies.length > 50) {
    lines.push(`- ... 共 ${strategies.length} 个，仅显示前 50 个`)
  }

  for (const f of failed) {
    const node = f?.failed_node
    const nodeDesc = node
      ? `失败节点 [${node.id}] ${node.label}（type=${node.type}）`
      : "失败节点信息缺失"
    lines.push(`- ⚠️ **${f?.name ?? "未命名"}** 初始化失败 — ${nodeDesc}；原因: ${f?.error ?? "未提供"}`)
  }

  // 顺带把「启停 / 部署」做成可点击的动作，产物卡上直接操作。
  // P1-5 的 strategy 产物还没做，这里先用 action 产物承载。
  const artifact = makeArtifact(
    "action",
    `远程策略操作 · ${strategies.length} 个已部署`,
    {
      context: "点击按钮可直接启动 / 停止远程策略，或把本地策略的最新版本部署到 service。",
      actions: buildRemoteStrategyActions(strategies),
    },
    {
      subtitle: `${strategies.length} 个已部署${failed.length ? ` · ${failed.length} 个初始化失败` : ""}`,
      source: "strategy · query_remote_strategies",
      ui: { collapsible: true, defaultCollapsed: strategies.length > 8 },
    },
  )

  return { text: lines.join("\n"), artifact }
}

/**
 * 为远程策略列表生成可执行动作：
 * - 运行中的 → 「停止」
 * - 已停止的 → 「启动」
 * - 本地有版本的策略 → 「部署」（部署的是本地最新版本）
 */
function buildRemoteStrategyActions(strategies: any[]): ArtifactAction[] {
  const actions: ArtifactAction[] = []

  for (const s of strategies.slice(0, 20)) {
    const name = s?.name
    if (!name) continue
    const running = !!s.running
    actions.push({
      id: running ? `stop-${name}` : `start-${name}`,
      kind: running ? "stop_strategy" : "run_strategy",
      label: running ? `停止 ${name}` : `启动 ${name}`,
      icon: running ? "stop" : "play",
      params: { name },
      pendingLabel: running ? "停止中…" : "启动中…",
      doneLabel: running ? "已停止" : "已启动",
    })
  }

  // 本地策略的部署入口（部署本地最新版本）
  const historyStore = useHistoryStore()
  for (const strategy of historyStore.strategies.slice(0, 10)) {
    const version = historyStore.getLatestVersion(strategy.id)
    if (!version) continue
    actions.push({
      id: `deploy-${strategy.id}`,
      kind: "deploy_strategy",
      label: `部署 ${strategy.name}`,
      icon: "upload",
      params: { strategyId: strategy.id, name: strategy.name },
      destructive: true,
      confirm: {
        title: `确认部署策略「${strategy.name}」？`,
        body: `将本地最新版本（${version.remark || version.id}）部署到 service 并可能立即运行。`,
      },
      pendingLabel: "部署中…",
      doneLabel: "已部署",
    })
  }

  return actions
}

// === 主 Tool ===

export const strategyTool = tool(
  async (params) => {
    const { action, keyword, data, category, name, start, end, limit, versionId, includePools } = params
    switch (action) {
      // === 节点查询 ===

      case "list_nodes": {
        const nodes = keyword ? searchNodes(keyword) :
          category ? getAllNodes().filter(n => n.category === category) :
          getAllNodes()

        const lines = nodes.map(n =>
          `- **${n.label}** (id: \`${n.id}\`, type: \`${n.nodeType}\`) — ${n.description}`
        )
        return `可用节点类型（共 ${nodes.length} 个）：\n${lines.join('\n')}`
      }

      case "get_node_info": {
        if (!keyword) return "错误：get_node_info 需要提供 keyword 参数（节点 id 或名称）"
        const n = getNode(keyword) || searchNodes(keyword)[0]
        if (!n) return `未找到节点 "${keyword}"`

        const info = [
          `**${n.label}** (id: \`${n.id}\`, type: \`${n.nodeType}\`)`,
          ``,
          `**描述**: ${n.description}`,
          `**分类**: ${n.category}`,
          `**输入**: ${n.inputs.length ? n.inputs.join(', ') : '无（数据源）'}`,
          `**输出**: ${n.outputs.length ? n.outputs.join(', ') : '无（终端节点）'}`,
          ``,
          `**参数**：`,
          ...n.params.map(p => {
            const opts = p.options
              ? `，可选: ${Array.isArray(p.options) && typeof p.options[0] === 'object' ? p.options.map((o: any) => o.label).join('/') : p.options.join('/')}`
              : ''
            return `  - \`${p.key}\` (${p.label}): ${p.type}，默认值 = ${JSON.stringify(p.default)}${opts}`
          }),
          ``,
          `**示例**：`,
          `\`\`\`json`,
          JSON.stringify(n.example, null, 2),
          `\`\`\``,
        ]

        // 为 Signal 节点添加特殊提示
        if (n.nodeType === "signal" || n.id === "signal") {
          info.push('')
          info.push('[提示] 此节点使用 Signal 公式语法（buy/sell 表达式）。使用 `action="signal_syntax"` 获取完整语法文档。')
        }

        // 为 HMM 节点添加特殊提示
        if (n.nodeType === "hmm" || n.id === "hmm") {
          info.push('')
          info.push('[提示] HMM 市场状态识别节点有详细的使用指南。使用 `action="hmm_usage"` 获取完整说明（输出变量含义、Signal 公式用法、参数建议）。')
        }

        // 为 EMD 节点添加特殊提示
        if (n.nodeType === "emd" || n.id === "emd") {
          info.push('')
          info.push('[提示] EMD 分解节点有详细的使用指南。使用 `action="emd_usage"` 获取完整说明（输出变量命名规则、Signal 公式用法、参数建议）。')
        }

        // 为 Resample 节点添加特殊提示
        if (n.nodeType === "resample" || n.id === "resample") {
          info.push('')
          info.push('[提示] 数据重采样节点有详细的使用指南。使用 `action="resample_usage"` 获取完整说明（聚合规则、频率选项、Signal 公式用法）。')
        }

        // 为 Formula 节点添加特殊提示
        if (n.nodeType === "formula" || n.id === "formula") {
          info.push('')
          info.push('[提示] 公式计算节点有完整的语法文档。使用 `action="formula_syntax"` 获取完整说明（运算符、变量引用、截面函数、典型示例）。')
        }

        // 为其他关键节点添加策略图约束提示
        if (["input", "execution", "portfolio", "function", "xgboost", "spread", "protection"].includes(n.nodeType)) {
          info.push('')
          info.push('[提示] 创建策略图时需遵循节点约束规则。使用 `action="flow_constraints"` 获取完整约束规则。')
        }

        return info.join('\n')
      }

      // === 策略图 CRUD ===

      case "list_strategies": {
        return listStrategies()
      }

      case "list_strategy_versions": {
        return listStrategyVersions(keyword)
      }

      case "get_strategy_params": {
        if (!keyword) return "错误：get_strategy_params 需要提供 keyword 参数（策略 id）"
        return getStrategyParams(keyword, versionId)
      }

      case "get_strategy": {
        if (!keyword) return "错误：get_strategy 需要提供 keyword 参数（策略 id）"
        return await getStrategy(keyword, versionId)
      }

      case "create_strategy": {
        if (!data) return "错误：create_strategy 需要提供 data 参数（策略图 JSON）"
        // 写操作：交给门禁生成待确认动作卡
        return writeOpNotice("create_strategy")
      }

      case "update_strategy": {
        if (!keyword) return "错误：update_strategy 需要提供 keyword 参数（策略 id）"
        if (!data) return "错误：update_strategy 需要提供 data 参数（新策略图 JSON）"
        // update_strategy 不再直接写入 —— 统一走提案模式：
        // 只产出 diff，用户在界面上确认后才落库（与 propose_update 同一条路径）
        const proposal = await proposeStrategyUpdate(keyword, data)
        if (typeof proposal === "string") return proposal
        return {
          text: [
            "⚠️ update_strategy 已收敛为「提案模式」：修改不会直接写入，需用户确认后应用。",
            "",
            proposal.text,
          ].join("\n"),
          artifact: proposal.artifact,
        } as ToolArtifactResult
      }

      case "propose_update": {
        if (!keyword) return "错误：propose_update 需要提供 keyword 参数（策略 id）"
        if (!data) return "错误：propose_update 需要提供 data 参数（新策略图 JSON）"
        return await proposeStrategyUpdate(keyword, data)
      }

      case "delete_strategy": {
        if (!keyword) return "错误：delete_strategy 需要提供 keyword 参数（策略 id）"
        // 写操作：交给门禁生成待确认动作卡
        return writeOpNotice("delete_strategy")
      }

      // === 语法和约束文档 ===

      case "signal_syntax": {
        return getSignalSyntaxDoc()
      }

      case "formula_syntax": {
        return getFormulaSyntaxDoc()
      }

      case "flow_constraints": {
        return getFlowConstraints()
      }

      case "hmm_usage": {
        return getHMMUsageGuide()
      }

      case "emd_usage": {
        return getEMDUsageGuide()
      }

      case "resample_usage": {
        return getResampleUsageGuide()
      }

      case "multi_freq_usage": {
        return getMultiFreqUsage()
      }

      // === 策略绩效与风控（聚合查询） ===

      case "query_remote_strategies": {
        return queryRemoteStrategies(!!includePools)
      }

      case "query_strategy_performance": {
        const { name } = params
        if (!name) return "错误：query_strategy_performance 需要提供 name 参数（策略名或 ID）"

        const axios = await import('axios')
        applyAuthHeader(axios.default)
        const response = await axios.default.get(`/v0/strategy/performance`, {
          params: { id: name },
        })

        const d = response.data
        if (!d) return `策略 ${name} 无绩效数据`

        const lines = [`**策略绩效** — ${name}`]
        const pctKeys = ['annual_return', 'total_return', 'max_drawdown', 'win_rate']
        for (const [k, v] of Object.entries(d as Record<string, any>)) {
          if (typeof v !== 'number') continue
          const formatted = pctKeys.includes(k)
            ? `${(v * 100).toFixed(2)}%`
            : (Math.abs(v) < 100 ? v.toFixed(4) : String(v))
          lines.push(`  ${k}: ${formatted}`)
        }
        return lines.join('\n')
      }

      case "query_risk_aggregated": {
        const axios = await import('axios')
        applyAuthHeader(axios.default)
        const response = await axios.default.get(`/v0/risk/strategies`)
        const items = response.data
        if (!items || (Array.isArray(items) && items.length === 0)) {
          return "暂无策略风险指标（策略系统未初始化或无运行策略）"
        }

        const list = Array.isArray(items) ? items : Object.values(items)
        const lines = [`**所有策略风险指标** — 共 ${list.length} 个策略`]
        for (const item of list.slice(0, 30)) {
          const name = item.name ?? item.strategy ?? item.strategy_id ?? "?"
          const fields: [string, string][] = []
          if (item.information_ratio !== undefined) fields.push(["IR", item.information_ratio.toFixed(4)])
          if (item.sharpe !== undefined) fields.push(["Sharpe", item.sharpe.toFixed(4)])
          if (item.max_drawdown !== undefined) fields.push(["MaxDD", `${(item.max_drawdown * 100).toFixed(2)}%`])
          if (item.var !== undefined) fields.push(["VaR", `${(item.var * 100).toFixed(2)}%`])
          if (item.cusum_signal !== undefined) fields.push(["CUSUM", item.cusum_signal.toFixed(4)])
          if (item.win_rate !== undefined) fields.push(["WinRate", `${(item.win_rate * 100).toFixed(2)}%`])
          if (item.health !== undefined) fields.push(["Health", String(item.health)])
          const summary = fields.map(([k, v]) => `${k}=${v}`).join(", ")
          lines.push(`  ${name}: ${summary}`)
        }
        if (list.length > 30) lines.push(`  ... 共 ${list.length} 个，仅显示前 30 个`)
        return lines.join('\n')
      }

      case "query_capital_risk": {
        const axios = await import('axios')
        applyAuthHeader(axios.default)
        const response = await axios.default.get(`/v0/risk/capital`)
        const d = response.data
        if (!d) return "无资金风控配置"

        const lines = [`**资金风控配置与状态**`]
        if (d.stoploss_line !== undefined) lines.push(`  止损线: ${d.stoploss_line}`)
        if (d.daily_limit !== undefined) lines.push(`  单日限额: ${d.daily_limit}`)
        if (d.current_equity !== undefined) lines.push(`  当前权益: ${d.current_equity}`)
        if (d.total_capital !== undefined) lines.push(`  总资金: ${d.total_capital}`)
        if (d.used_capital !== undefined) lines.push(`  已用资金: ${d.used_capital}`)
        if (d.available !== undefined) lines.push(`  可用: ${d.available}`)
        // 兼容不同字段命名
        for (const [k, v] of Object.entries(d as Record<string, any>)) {
          if (['stoploss_line', 'daily_limit', 'current_equity', 'total_capital', 'used_capital', 'available'].includes(k)) continue
          lines.push(`  ${k}: ${typeof v === 'number' ? v.toFixed(4) : v}`)
        }
        return lines.join('\n')
      }

      case "query_risk_status": {
        const axios = await import('axios')
        applyAuthHeader(axios.default)
        const response = await axios.default.get(`/v0/risk/status`)
        const d = response.data
        if (!d) return "无风控状态数据"

        const lines = [`**风控断路器状态**`]
        for (const [k, v] of Object.entries(d as Record<string, any>)) {
          if (typeof v === 'object' && v !== null) {
            lines.push(`  ${k}:`)
            for (const [kk, vv] of Object.entries(v)) {
              lines.push(`    ${kk}: ${typeof vv === 'number' ? vv.toFixed(4) : vv}`)
            }
          } else {
            lines.push(`  ${k}: ${typeof v === 'number' ? v.toFixed(4) : v}`)
          }
        }
        return lines.join('\n')
      }

      case "query_strategy_logs": {
        const { name, start, end, limit } = params
        if (!name) return "错误：query_strategy_logs 需要提供 name 参数（策略 ID）"

        const dateErr = checkDateRangeArg(start, end)
        if (dateErr) return dateErr

        const axios = await import('axios')
        applyAuthHeader(axios.default)
        const response = await axios.default.get(`/v0/strategy/logs`, {
          params: {
            strategy_id: name,
            ...(start ? { start_time: start } : {}),
            ...(end ? { end_time: end } : {}),
            limit: limit ?? 100,
          },
        })

        const d = response.data
        const logs = d?.logs ?? (Array.isArray(d) ? d : [])
        if (!logs || logs.length === 0) return `策略 ${name} 无日志记录`

        const lines = [`**策略日志** — ${name}（共 ${logs.length} 条）`]
        for (const log of logs.slice(0, 30)) {
          const ts = log.timestamp ?? log.datetime ?? log.time ?? ""
          const lv = log.level ?? log.severity ?? "info"
          const msg = log.message ?? log.msg ?? JSON.stringify(log).slice(0, 200)
          lines.push(`  [${lv}] ${ts} ${msg}`)
        }
        if (logs.length > 30) lines.push(`  ... 共 ${logs.length} 条，仅显示前 30 条`)
        return lines.join('\n')
      }

      default:
        return `未知 action: ${action}。支持的 action: list_nodes, get_node_info, list_strategies, list_strategy_versions, get_strategy_params, get_strategy, create_strategy, update_strategy, propose_update, delete_strategy, signal_syntax, formula_syntax, flow_constraints, hmm_usage, emd_usage, resample_usage, multi_freq_usage, query_remote_strategies, query_strategy_performance, query_risk_aggregated, query_capital_risk, query_risk_status, query_strategy_logs`
    }
  },
  {
    name: "strategy",
    description: [
      '策略管理工具：节点元数据查询、策略图 CRUD、公式/节点语法文档查询、远程策略查看。',
      '',
      '## WHEN TO USE',
      '- 用户要“查有哪些节点类型/某个节点怎么配” → list_nodes / get_node_info',
      '- 用户要“看本地保存了哪些策略图/某个策略的结构/版本历史” → list_strategies / get_strategy / get_strategy_params / list_strategy_versions',
      '- 用户要“新建/修改/删除策略图” → create_strategy / propose_update / delete_strategy',
      '- 用户要“Signal 公式怎么写/Formula 怎么写/策略图 JSON 怎么建/HMM/EMD/Resample 怎么用/周线怎么接” → 对应 *_syntax / *_usage / flow_constraints',
      '- 用户要“看远程 service 上部署了哪些策略/启停远程策略” → query_remote_strategies',
      '- 用户要“看某策略的运行日志” → query_strategy_logs',
      '',
      '## WHEN NOT TO USE',
      '- 用户要“查某策略的绩效指标（Sharpe/MaxDD 等）” → 用 performance.query_strategy_performance（本工具同名 action 已弃用，见下）',
      '- 用户要“横向对比所有策略的风险指标（IR/CUSUM/VaR）” → 用 risk_monitor.query_strategies',
      '- 用户要“查资金风控配置/断路器状态/单日亏损” → 用 risk_monitor.query_capital / query_status / query_daily',
      '- 用户要“查持仓/可用资金/订单” → 用 order_query',
      '- 用户要“跑回测/算行情指标” → 用 backtest / performance，本工具不执行回测',
      '- 用户只问“什么是策略图”等概念 → 不调用',
      '',
      '## DO NOT USE FOR（跨工具互斥，重要）',
      '本工具的以下 4 个 action 与外部工具完全重复，已标记弃用，请改用外部工具：',
      '- query_strategy_performance → 改用 performance.query_strategy_performance',
      '- query_risk_aggregated → 改用 risk_monitor.query_strategies',
      '- query_capital_risk → 改用 risk_monitor.query_capital',
      '- query_risk_status → 改用 risk_monitor.query_status',
      '（保留这四个 action 仅为向后兼容，新调用一律不要走这里）',
      '',
      '## ACTION 分组与选择规则',
      '',
      '### A. 节点元数据（只读，无前置）',
      '- list_nodes：列出可用节点类型。keyword 可选（按名搜索），category 可选（input/process/signal/execution/ml/risk/utility）',
      '- get_node_info：查单个节点详情（参数、输入输出、示例）。keyword=节点 id 或名称。查 Signal/Formula/HMM/EMD/Resample/Input/Execution 节点时，返回末尾会附带“去查哪个文档 action”的提示',
      '',
      '### B. 本地策略图 CRUD',
      '- list_strategies：列出本地已保存策略（含版本数与最近保存时间），无参数',
      '- list_strategy_versions：列历史版本。keyword=策略 id 时只看该策略；省略则列全部策略的历史版本',
      '- get_strategy：返回策略图完整 JSON（适合需要拿到原始结构的场景）。keyword=策略 id，versionId 可选（默认最新）',
      '- get_strategy_params：返回策略图的**人类可读格式化摘要**（节点+参数+连线，适合给用户看）。keyword=策略 id，versionId 可选。用户问“这个策略怎么配的”用这个；用户要“把 JSON 给我”用 get_strategy',
      '- create_strategy：新建策略图。data 必须是 `{ nodes, edges }` 或 `{ graph: { name, nodes, edges } }`；策略名优先取 `data.graph.name`，其次 `data.name`，都无则“未命名策略”',
      '- propose_update：**修改策略的唯一推荐入口**。keyword=策略 id，data=新策略图。只产出 diff 提案，用户确认后才写入版本历史',
      '- update_strategy：**已收敛为提案模式，与 propose_update 行为完全一致**。仅为兼容旧调用保留；新调用一律用 propose_update。不要指望它直接写入——它不会',
      '- delete_strategy：删除策略。keyword=策略 id。产出待确认动作卡，用户点击“确认删除”后才真删',
      '',
      '### C. 语法 / 使用文档（只读，按问题选）',
      '用户问什么，就查对应的那一个，不要一次查多个：',
      '- 用户问“Signal 节点 buy/sell 表达式怎么写” → signal_syntax',
      '- 用户问“Formula 节点表达式怎么写（数值计算）” → formula_syntax',
      '- 用户问“策略图 JSON 整体结构/节点字段/Edge 端点命名” → flow_constraints',
      '- 用户问“HMM 节点怎么用/输出哪些变量” → hmm_usage',
      '- 用户问“EMD 节点怎么用/IMF 怎么引用” → emd_usage',
      '- 用户问“Resample 节点怎么用/高频转低频” → resample_usage',
      '- 用户问“周线怎么接/日线+周线多频率” → multi_freq_usage',
      '判据：问“公式语法”走 signal/formula_syntax；问“图结构约束”走 flow_constraints；问“某个特殊节点怎么用”走对应 *_usage',
      '',
      '### D. 远程策略（需登录）',
      '- query_remote_strategies：查远程 service 已部署策略与初始化失败列表。includePools=true 时附带标的池。返回中附带启停/部署的动作卡',
      '- query_strategy_logs：查某策略运行日志。name=**策略 ID**（不是策略名），start/end 时间范围，limit 默认 100',
      '',
      '## 参数一参多义提示',
      '- keyword：在 A 组是“节点 id/名称”；在 B 组是“策略 id”；在 list_strategy_versions 中是“可选策略 id”；在 list_nodes 中是“可选搜索词”。传错组会导致找不到',
      '- name：仅 query_strategy_logs 使用，语义是**策略 ID**，不是策略名',
      '- data：仅 create_strategy / propose_update / update_strategy 使用。create 时可以是 `{nodes, edges}` 或 `{graph:{name,...}, ...}`；propose/update 时必须是完整策略图',
      '',
      '## EXAMPLES',
      '- “有哪些节点可以用” → list_nodes',
      '- “Signal 节点有哪些参数” → get_node_info(keyword="signal")',
      '- “Signal 公式怎么写” → signal_syntax',
      '- “帮我建一个均线交叉策略图” → 先 flow_constraints（拿结构），再 create_strategy(data={nodes,edges})',
      '- “看看我保存了哪些策略” → list_strategies',
      '- “策略 abc 的版本历史” → list_strategy_versions(keyword="abc")',
      '- “策略 abc 怎么配的（给人看）” → get_strategy_params(keyword="abc")',
      '- “把策略 abc 的 JSON 给我” → get_strategy(keyword="abc")',
      '- “把策略 abc 的止损改成 3%” → propose_update(keyword="abc", data=新图)（不要用 update_strategy）',
      '- “删除策略 abc” → delete_strategy(keyword="abc")（会出确认卡）',
      '- “HMM 节点怎么用” → hmm_usage',
      '- “怎么接周线” → multi_freq_usage',
      '- “远程部署了哪些策略” → query_remote_strategies',
      '- “策略 abc 最近的运行日志” → query_strategy_logs(name="abc")',
      '- “策略 abc 的 Sharpe 多少” → NOT this tool → performance.query_strategy_performance',
      '- “所有策略的风险指标” → NOT this tool → risk_monitor.query_strategies',
    ].join('\n'),
    schema: z.object({
      action: z.enum([
        "list_nodes", "get_node_info",
        "list_strategies", "list_strategy_versions", "get_strategy_params",
        "get_strategy", "create_strategy", "update_strategy", "propose_update", "delete_strategy",
        "signal_syntax", "formula_syntax", "flow_constraints", "hmm_usage", "emd_usage", "resample_usage",
        "multi_freq_usage",
        "query_remote_strategies", "query_strategy_performance", "query_risk_aggregated", "query_capital_risk", "query_risk_status",
        "query_strategy_logs"
      ]).describe("操作类型"),
      keyword: z.string().optional().describe("节点 id/名称（get_node_info）；策略 id（get_strategy/get_strategy_params/propose_update/update_strategy/delete_strategy）；可选策略 id（list_strategy_versions）；可选搜索词（list_nodes）"),
      versionId: z.string().optional().describe("版本 id（get_strategy_params 时可选，默认取最新版本）"),
      includePools: z.boolean().optional().describe("是否附带标的池（query_remote_strategies 时可选，默认 false）"),
      data: z.any().optional().describe("策略图 JSON 数据（create_strategy / update_strategy / propose_update 时必填）"),
      category: z.string().optional().describe("节点分类过滤（list_nodes 时可选）: input/process/signal/execution/ml/risk/utility"),
      name: z.union([z.string(), z.number()]).optional().describe("策略名或 ID（query_strategy_performance/query_strategy_logs）"),
      start: z.string().optional().describe("起始时间（query_strategy_logs，YYYY-MM-DD）"),
      end: z.string().optional().describe("结束时间（query_strategy_logs，YYYY-MM-DD）"),
      limit: z.number().optional().describe("返回条数上限（query_strategy_logs 默认 100）"),
    }),
  }
)
