/**
 * 工具动作的读写属性（单一事实源）
 *
 * - `read`  → 直接执行
 * - `write` → 门禁拦截，产出待确认卡，用户点击后才真正执行
 * - 未登记的动作 → 拒绝执行（fail-closed）
 *
 * 语义说明见各字段注释。改动动作清单时必须同步工具 schema，
 * verifyActionAccess 会双向校验。
 */

import { useHistoryStore } from "@/stores/history"
import type { ActionExecContext, ActionExecResult } from "@/lib/agent/artifacts"
import {
  executeDeleteFinance,
  executeDeleteQuote,
  executeDownloadFinance,
  executeDownloadQuote,
  executeImportQuote,
} from "./data"
import { executeCreateStrategy, executeDeleteStrategy } from "./strategy"
import { executeRunBacktest, resolveBacktestTarget } from "./backtest"
import { executeXgboostDelete, executeXgboostTrain } from "./analysis"

/** 动作的读写属性 */
export type ActionAccess = "read" | "write"

/**
 * 写操作的确认方式
 * - `gate`     → 门禁拦截，统一产待确认卡（默认）
 * - `artifact` → 工具自己产带确认按钮的产物，门禁放行
 */
export type WriteGate = "gate" | "artifact"

/** 门禁产卡时用的标题与说明 */
export interface WriteActionDescription {
  /** 卡片标题 */
  title: string
  /** 卡片正文：说清会发生什么、影响什么 */
  context: string
  /** 二次确认弹窗（破坏性操作用） */
  confirm?: { title: string; body?: string }
}

/** 写操作规格 */
export interface WriteActionSpec {
  /** 门禁产卡时的标题与说明 */
  describe: (args: any) => Promise<WriteActionDescription> | WriteActionDescription
  /** 真正执行（用户点按钮时由 actionRegistry 调用）；gate === "artifact" 时不需要 */
  execute?: (args: any, ctx?: ActionExecContext) => Promise<ActionExecResult>
  /** "artifact" = 工具自己产带确认按钮的产物，门禁放行 */
  gate?: WriteGate
  /** 按钮文案 */
  label: string
  /** 执行中按钮文案 */
  pendingLabel?: string
  /** 执行完成按钮文案 */
  doneLabel?: string
  /** 破坏性：点击前弹二次确认 */
  destructive?: boolean
}

/**
 * 工具动作 → 读写属性
 *
 * key 是真实 Tool 名（与 src/lib/tools/*.ts 的 name 字段一致）。
 * 没有 action 参数的工具用 `"*"` 表示整个工具。
 */
export const TOOL_ACTION_ACCESS: Record<string, Record<string, ActionAccess>> = {
  /* ---------- 行情与基础数据（读写混装） ---------- */
  data_manager: {
    // 读
    list_tables: "read",
    query_quote: "read",
    job_status: "read",
    list_finance: "read",
    query_finance: "read",
    query_stock_info: "read",
    query_stock_detail: "read",
    query_index: "read",
    query_future: "read",
    query_option_simple: "read",
    query_option_history: "read",
    query_option_data: "read",
    // 导出只是读库后回传内容，不落盘 → 读
    export_quote: "read",
    // 写
    download_quote: "write",
    download_finance: "write",
    import_quote: "write",
    delete_quote: "write",
    delete_finance: "write",
  },
  quote: { "*": "read" },

  /* ---------- 统计与计量分析 ---------- */
  analysis: {
    signal_emd: "read",
    volatility: "read",
    cusum: "read",
    pca: "read",
    monte_carlo: "read",
    covariance_diagnostics: "read",
    change_point: "read",
    check_date: "read",
    list_targets: "read",
    xgboost_shap: "read",
    // 训练会在服务端落盘模型文件 / 训练 CSV / meta.json
    xgboost_train: "write",
    // 删除模型不可逆
    xgboost_delete: "write",
  },
  time_series: {
    adf: "read",
    kpss: "read",
    cointegration: "read",
    johansen_trace: "read",
    johansen_max_eigen: "read",
    granger: "read",
  },
  option_pricing: {
    pricing: "read",
    pricing_multi: "read",
    iv_surface: "read",
    payoff: "read",
  },
  performance: {
    query_strategy_performance: "read",
    compute_symbol_metrics: "read",
  },

  /* ---------- 策略与回测 ---------- */
  strategy: {
    list_nodes: "read",
    get_node_info: "read",
    list_strategies: "read",
    list_strategy_versions: "read",
    get_strategy_params: "read",
    get_strategy: "read",
    signal_syntax: "read",
    formula_syntax: "read",
    flow_constraints: "read",
    hmm_usage: "read",
    emd_usage: "read",
    resample_usage: "read",
    multi_freq_usage: "read",
    query_remote_strategies: "read",
    query_strategy_performance: "read",
    query_risk_aggregated: "read",
    query_capital_risk: "read",
    query_risk_status: "read",
    query_strategy_logs: "read",
    create_strategy: "write",
    // 提案本身不写库（只出 diff），写入发生在补丁卡的「应用」按钮上 → 门禁放行
    propose_update: "write",
    update_strategy: "write",
    delete_strategy: "write",
  },
  backtest: {
    get_metrics: "read",
    get_metric_value: "read",
    get_signals: "read",
    get_summary: "read",
    run_capacity_scan: "read",
    query_performance: "read",
    run_backtest: "write",
  },

  /* ---------- 风控 / 账户 / 持仓 / 订单 ---------- */
  risk_monitor: {
    query_strategies: "read",
    query_capital: "read",
    query_daily: "read",
    query_status: "read",
    query_stoploss: "read",
  },
  order_query: {
    query_position: "read",
    query_funds: "read",
    query_orders: "read",
  },
  account: { "*": "read" },
  position: { "*": "read" },
  // 系统环境信息：纯读。当前未挂进 builtinTools，先登记以免将来启用时被门禁误拒
  platform: { "*": "read" },

  /* ---------- 知识 / 联网 / 脚本 / 展示 ---------- */
  knowledge: { "*": "read" },
  web_search: { "*": "read" },
  javascript: { "*": "read" },
  ui: { builders: "read", help: "read", build: "read" },
  skill: { list: "read", search: "read", read: "read" },

  /* ---------- agent 层常驻工具 ---------- */
  search: {
    domain: "read",
    contract: "read",
    enable: "read",
    search: "read",
    read: "read",
    list: "read",
  },
  report_gap: { "*": "read" },
  // 会话内的记忆草稿，由用户顶部的记忆开关统一管辖，不是业务数据写操作
  memory: { recall: "read", reflect: "read", retain: "read", forget: "read" },
  // 跨 Agent 转交：本身不改数据；被转交的那个 Agent 内部仍要过读写门禁
  ask_chat: { "*": "read" },
  ask_strategy: { "*": "read" },
  ask_risk: { "*": "read" },
  ask_portfolio: { "*": "read" },
}

/**
 * 写操作规格表：key = "tool.action"
 *
 * describe → 门禁产卡；execute → 用户点按钮后真正执行。
 */
export const WRITE_ACTIONS: Record<string, WriteActionSpec> = {
  "data_manager.download_quote": {
    label: "确认下载",
    pendingLabel: "提交中…",
    doneLabel: "已提交",
    describe: (args) => {
      const symbols = String(args?.symbols ?? "").trim() || "（未指定标的）"
      const freq = String(args?.freq ?? "daily")
      const range = args?.start || args?.end ? `${args.start ?? "最早"} ~ ${args.end ?? "最新"}` : "全部区间"
      return {
        title: `下载行情数据 · ${symbols}`,
        context:
          `将向服务端提交下载任务：${symbols} 的 ${freq} 数据（${range}）会写入本地行情库。\n` +
          `会占用磁盘与外网流量；同标的同频率的已有数据会被新数据覆盖。\n` +
          `点击「确认下载」后开始，下载是异步任务，完成后可在进度卡上看到。`,
      }
    },
    execute: executeDownloadQuote,
  },

  "data_manager.download_finance": {
    label: "确认下载",
    pendingLabel: "提交中…",
    doneLabel: "已提交",
    describe: (args) => {
      const code = String(args?.code ?? "").trim() || "（未指定标的）"
      const category = String(args?.category ?? "all")
      return {
        title: `下载财务数据 · ${code}`,
        context:
          `将向服务端提交下载任务：${code} 的财务数据（${category}）会写入本地财务库。\n` +
          `会占用磁盘与外网流量。\n` +
          `点击「确认下载」后开始。`,
      }
    },
    execute: executeDownloadFinance,
  },

  "data_manager.import_quote": {
    label: "确认导入",
    pendingLabel: "导入中…",
    doneLabel: "已导入",
    destructive: true,
    describe: (args) => {
      const table = String(args?.table ?? "").trim() || "（未指定表）"
      const symbol = String(args?.symbol ?? "").trim() || "（未指定标的）"
      const rows = Array.isArray(args?.data) ? args.data.length : 0
      return {
        title: `导入行情数据 · ${table}/${symbol}`,
        context:
          `将把 ${rows} 行 CSV 数据导入本地行情库 ${table}/${symbol}。\n` +
          `该标的已有的同表数据会被覆盖。\n` +
          `点击「确认导入」后开始。`,
        confirm: {
          title: `确认导入并覆盖「${table}/${symbol}」的已有数据？`,
          body: "导入会覆盖同标的的已有行情数据。",
        },
      }
    },
    execute: executeImportQuote,
  },

  "data_manager.delete_quote": {
    label: "确认删除",
    pendingLabel: "删除中…",
    doneLabel: "已删除",
    destructive: true,
    describe: (args) => {
      const table = args?.table ? String(args.table) : undefined
      const symbol = args?.symbol ? String(args.symbol) : undefined
      const target = table ? (symbol ? `${table}/${symbol}` : table) : "所有行情数据"
      return {
        title: `删除行情数据 · ${target}`,
        context: `即将删除行情数据：${target}。\n该操作不可撤销，删除后需要重新下载。`,
        confirm: {
          title: `确认删除行情数据「${target}」？`,
          body: "删除后需要重新下载才能恢复，操作不可撤销。",
        },
      }
    },
    execute: executeDeleteQuote,
  },

  "data_manager.delete_finance": {
    label: "确认删除",
    pendingLabel: "删除中…",
    doneLabel: "已删除",
    destructive: true,
    describe: (args) => {
      const code = String(args?.code ?? "").trim() || "（未指定标的）"
      const category = args?.category ? String(args.category) : undefined
      const target = `${code}${category ? `/${category}` : ""}`
      return {
        title: `删除财务数据 · ${target}`,
        context: `即将删除财务数据：${target}。\n该操作不可撤销，删除后需要重新下载。`,
        confirm: {
          title: `确认删除财务数据「${target}」？`,
          body: "删除后需要重新下载才能恢复，操作不可撤销。",
        },
      }
    },
    execute: executeDeleteFinance,
  },

  "strategy.create_strategy": {
    label: "确认创建",
    pendingLabel: "创建中…",
    doneLabel: "已创建",
    describe: (args) => {
      const name = args?.data?.graph?.name || args?.data?.name || "未命名策略"
      return {
        title: `新建策略图 · ${name}`,
        context:
          `将新建策略图「${name}」并写入本地策略库。\n` +
          `创建后可在流程图编辑器里打开、继续编辑或回测。\n` +
          `点击「确认创建」后生效。`,
      }
    },
    execute: executeCreateStrategy,
  },

  "strategy.delete_strategy": {
    label: "确认删除",
    pendingLabel: "删除中…",
    doneLabel: "已删除",
    destructive: true,
    describe: (args) => {
      const id = String(args?.keyword ?? "").trim() || "（未指定策略）"
      return {
        title: `删除策略图 · ${id}`,
        context:
          `即将删除策略图「${id}」，该策略的全部历史版本会一并消失。\n` +
          `该操作不可撤销。`,
        confirm: {
          title: `确认删除策略图「${id}」？`,
          body: "该策略的全部历史版本会一并删除，操作不可撤销。",
        },
      }
    },
    execute: executeDeleteStrategy,
  },

  "backtest.run_backtest": {
    label: "执行回测",
    pendingLabel: "回测中…",
    doneLabel: "回测完成",
    destructive: true,
    describe: async (args) => {
      const target = await resolveBacktestTarget(useHistoryStore(), args?.strategyId)
      if (!target) {
        return {
          title: "执行回测",
          context:
            "本地没有找到可回测的策略（historyStore 里没有带版本的策略）。\n" +
            "请先在流程图编辑器里保存一个带版本的策略，再点回测按钮。",
        }
      }
      return {
        title: `执行回测 · ${target.strategyName}`,
        context:
          `回测是长任务（30 秒~数分钟）。点击后由后台执行，完成后结果自动存入 historyStore，Agent 随后可读取分析。\n` +
          `目标版本：${target.versionRemark}`,
        confirm: {
          title: `确认执行「${target.strategyName}」的回测？`,
          body: "回测会请求后端跑一遍策略图，耗时 30 秒~数分钟。",
        },
      }
    },
    execute: executeRunBacktest,
  },

  "analysis.xgboost_train": {
    label: "确认训练",
    pendingLabel: "训练中…",
    doneLabel: "已训练",
    describe: (args) => {
      const label = String(args?.label ?? "").trim()
      return {
        title: "训练 XGBoost 模型",
        context:
          `将在服务端训练一个 XGBoost 模型${label ? `（标签配置：${label}）` : ""}。\n` +
          `训练过程会落盘模型文件、训练数据 CSV 与 meta.json，会占用磁盘。\n` +
          `点击「确认训练」后开始，训练耗时较长。`,
      }
    },
    execute: executeXgboostTrain,
  },

  "analysis.xgboost_delete": {
    label: "确认删除",
    pendingLabel: "删除中…",
    doneLabel: "已删除",
    destructive: true,
    describe: (args) => {
      const modelId = String(args?.model_id ?? "").trim() || "（未指定模型）"
      return {
        title: `删除 XGBoost 模型 · ${modelId}`,
        context: `即将释放模型 ${modelId} 及其关联文件。\n该操作不可撤销。`,
        confirm: {
          title: `确认删除模型「${modelId}」？`,
          body: "模型文件会被释放，删除后需要重新训练，操作不可撤销。",
        },
      }
    },
    execute: executeXgboostDelete,
  },

  /* ---------- 提案类：工具自己产补丁卡，门禁放行 ---------- */
  "strategy.propose_update": {
    gate: "artifact",
    label: "生成提案",
    describe: () => ({ title: "", context: "" }),
  },
  "strategy.update_strategy": {
    gate: "artifact",
    label: "生成提案",
    describe: () => ({ title: "", context: "" }),
  },
}

/**
 * 取动作的读写属性
 *
 * @param toolName 真实 Tool 名
 * @param action 动作名；没有 action 参数的工具传 undefined
 * @returns undefined 表示未登记 —— 调用方必须拒绝执行（fail-closed）
 */
export function accessOf(toolName: string, action?: string): ActionAccess | undefined {
  const table = TOOL_ACTION_ACCESS[toolName]
  if (!table) return undefined
  if (action && table[action]) return table[action]
  // 没有 action 参数的工具用 "*" 表示整体
  if (!action && table["*"]) return table["*"]
  return undefined
}

/** 取写操作规格（未登记或不是写操作时返回 undefined） */
export function writeSpecOf(toolName: string, action?: string): WriteActionSpec | undefined {
  if (!action) return undefined
  if (accessOf(toolName, action) !== "write") return undefined
  return WRITE_ACTIONS[`${toolName}.${action}`]
}

/** 工具级聚合：全是读 / 全是写 / 读写混装 */
export function toolAccessSummary(
  toolName: string,
): { access: "read" | "write" | "mixed"; writeActions: string[] } {
  const table = TOOL_ACTION_ACCESS[toolName]
  if (!table) return { access: "read", writeActions: [] }
  const writeActions = Object.entries(table)
    .filter(([key, v]) => v === "write" && key !== "*")
    .map(([key]) => key)
  const hasRead = Object.entries(table).some(([key, v]) => v === "read")
  if (writeActions.length === 0) return { access: "read", writeActions: [] }
  return { access: hasRead ? "mixed" : "write", writeActions }
}

/** 列出某个工具的全部写动作（检索结果里给模型看） */
export function writeActionsOf(toolName: string): string[] {
  return toolAccessSummary(toolName).writeActions
}

/**
 * 动作的读写标记（检索结果与契约正文里展示）
 *
 * 未登记的动作标成 [未登记] —— 运行时会被门禁拒绝，模型看到就该知道它调不了。
 */
export function accessMark(toolName: string, action: string): string {
  const access = accessOf(toolName, action)
  if (access === "write") return "[写]"
  if (access === "read") return "[读]"
  return "[未登记]"
}

/** 全部写动作（"tool.action" 形式） */
export function allWriteActions(): string[] {
  const out: string[] = []
  for (const [toolName, table] of Object.entries(TOOL_ACTION_ACCESS)) {
    for (const [action, access] of Object.entries(table)) {
      if (access === "write" && action !== "*") out.push(`${toolName}.${action}`)
    }
  }
  return out
}

/* ============================================================================
 * 自检：登记表 ↔ 真实工具 schema
 * ========================================================================== */

/**
 * 从 zod schema 里取 action 的枚举值
 *
 * 传入的必须是 `toJsonSchema(tool.schema)` 的结果 —— zod schema 本身没有 properties 字段。
 */
export function extractActionEnum(schema: any): string[] {
  const action = schema?.properties?.action
  return Array.isArray(action?.enum) ? action.enum.map((v: any) => String(v)) : []
}

/**
 * 完整自检：读写登记表 ↔ 真实工具
 *
 * 查四类漂移：
 * - 工具 schema 里的 action 没在登记表里（运行时会被拒绝）
 * - 登记表里的 action 在工具 schema 里不存在
 * - 写动作没有执行规格（点了按钮没人干活）
 * - 写动作的规格指向了不存在的工具/动作
 *
 * @param tools 真实工具列表（getAllTools() 的返回值）
 */
export function verifyActionAccess(
  tools: Array<{ name: string; schema?: any }>,
): string[] {
  const issues: string[] = []
  const byName = new Map(tools.map((t) => [t.name, t]))

  // 1) 工具里的每个 action 都必须登记
  for (const t of tools) {
    const actions = extractActionEnum(t.schema)
    const table = TOOL_ACTION_ACCESS[t.name]
    if (!table) {
      issues.push(`工具「${t.name}」没有登记读写属性（运行时会被拒绝执行）`)
      continue
    }
    for (const action of actions) {
      if (!table[action]) {
        issues.push(`工具「${t.name}」的 action「${action}」没有登记读写属性`)
      }
    }
  }

  // 2) 登记表的每个 action 都要真实存在
  for (const [toolName, table] of Object.entries(TOOL_ACTION_ACCESS)) {
    const t = byName.get(toolName)
    // agent 层工具（search / report_gap / memory）不在 getAllTools() 里，跳过存在性校验
    if (!t) continue
    const actions = extractActionEnum(t.schema)
    if (!actions.length) {
      // 没有 action 参数的工具：只允许 "*"
      const extra = Object.keys(table).filter((k) => k !== "*")
      if (extra.length) {
        issues.push(`工具「${toolName}」没有 action 参数，却登记了：${extra.join(", ")}`)
      }
      continue
    }
    for (const action of Object.keys(table)) {
      if (action === "*") continue
      if (!actions.includes(action)) {
        issues.push(`工具「${toolName}」登记的 action「${action}」在工具 schema 里不存在`)
      }
    }
  }

  // 3) 每个写动作都要有执行规格
  for (const [toolName, table] of Object.entries(TOOL_ACTION_ACCESS)) {
    for (const [action, access] of Object.entries(table)) {
      if (access !== "write" || action === "*") continue
      const spec = WRITE_ACTIONS[`${toolName}.${action}`]
      if (!spec) {
        issues.push(`写动作「${toolName}.${action}」没有登记执行规格（点了确认没人执行）`)
        continue
      }
      if (spec.gate !== "artifact" && !spec.execute) {
        issues.push(`写动作「${toolName}.${action}」缺少 execute 实现`)
      }
    }
  }

  // 4) 规格表里的 key 必须指向真实的写动作
  for (const key of Object.keys(WRITE_ACTIONS)) {
    const [toolName, action] = key.split(".")
    if (accessOf(toolName, action) !== "write") {
      issues.push(`执行规格「${key}」指向的动作不是写操作（登记表里没有或标成了读）`)
    }
  }

  return issues
}
