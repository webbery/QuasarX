/**
 * 工具目录（渐进式披露）
 *
 * 设计要点：
 * 1. 目录从**真实 Tool 实例**派生（getAllTools()），不手写 description 副本 ——
 *    手写副本必然与 src/lib/tools/*.ts 漂移，改了 description 忘同步目录，
 *    Agent 看到的说明和实际行为就会不一致，比硬编码更难 debug。
 * 2. 中文别名表是召回率的关键：Tool 的 description 已是中文，但 action 名是英文
 *    （download_quote / list_strategies…），用户 query 又是中文口语，
 *    纯英文匹配必然零命中。
 * 3. 匹配用「分词 + 子串」而非「整串 includes」：
 *    「下载 行情 数据」这类多词短语按整串匹配必然搜不到（老 skill 工具的 bug）；
 *    「下载600584.SH行情数据」这种无空格中文串靠二元组分词才能命中。
 * 4. 打分分两层：核心关键词（整词）分数最高，二元组等派生碎片降权，
 *    且不与核心关键词在同一字段重复计分；描述里提到别的工具名只算指路，折扣后不参与排序。
 *
 * 目录条目同时服务两处：
 * - 检索结果：只给 summary + 命中原因 + action 列表，几百字符
 * - 启用之后：完整 description + schema 由绑定的 tools 数组提供，不在这里重复
 */

import { toJsonSchema } from "@langchain/core/utils/json_schema"
import type { StructuredToolInterface } from "@langchain/core/tools"
import { getAllTools } from "../tools"
import { toolAccessSummary, verifyActionAccess } from "../tools/access"
import { verifyCapabilityMap } from "./capabilityMap"
import { AGENT_TOOL_CONFIG } from "./types"

/**
 * 中文别名表（手写静态）
 *
 * key 必须与真实 Tool 名一致（src/lib/tools/*.ts 里的 name 字段）。
 * 改了 Tool 名字要同步改这里 —— 构建目录时会对不上的 key 打告警。
 */
const TOOL_ALIASES: Record<string, string[]> = {
  data_manager: ["行情", "数据下载", "下载数据", "财务", "股票列表", "期权", "期货", "数据管理", "导入", "导出", "K线"],
  analysis: ["波动率", "pca", "分解", "信号", "蒙特卡洛", "突变", "变点", "变点检测", "cusum", "emd", "xgboost", "协方差", "矩阵", "特征值", "正定性"],
  time_series: ["协整", "单位根", "ADF", "KPSS", "平稳性", "平稳", "迹检验", "最大特征值", "Johansen", "Granger", "因果", "时序", "时间序列", "半衰期", "配对", "Engle-Granger"],
  risk_monitor: ["风控", "风险", "止损", "资本", "敞口", "断路器"],
  order_query: ["订单", "成交", "交易查询", "资金流水"],
  performance: ["绩效", "收益", "业绩", "年化", "夏普"],
  strategy: ["策略", "策略图", "节点", "回测", "参数", "信号语法", "公式语法", "均线", "技术指标", "指标"],
  backtest: ["回测", "绩效指标", "最大回撤", "策略回测"],
  quote: ["日线", "报价", "最新价", "收盘价", "历史行情"],
  option_pricing: ["期权", "定价", "希腊", "隐波", "IV", "波动率曲面", "期权收益", "组合收益", "盈亏", "盈亏平衡"],
  account: ["账户", "资金", "杠杆", "保证金"],
  position: ["持仓", "仓位", "持仓结构", "集中度"],
  javascript: ["计算", "脚本", "百分比", "复利", "单利", "标准差", "均值", "方差", "日期", "时间", "今天", "几点", "系统环境", "操作系统", "平台"],
  knowledge: ["知识库", "文档", "检索"],
  web_search: ["联网", "搜索", "新闻", "网络"],
}

/**
 * 不进入目录的 Tool
 *
 * - skill：能力检索已由 agent 层的 search 工具统一承担，而 skill 自带的 search 是
 *   整串 includes 匹配（多词短语搜不到），留着只会误导；它的 Tool 定义仍保留，
 *   供 getAllTools() 直接取用。
 * - ui：常驻工具，每个 Agent 都已绑定，不需要检索/启用。
 */
const EXCLUDED_TOOLS = new Set(["skill", "ui"])

/** 目录条目 */
export interface ToolCatalogEntry {
  /** 真实 Tool 名（与 Tool 实例的 name 一致） */
  name: string
  /** 首句摘要（≤120 字），检索结果里显示这个 */
  summary: string
  /** 完整描述（启用后由 tools 数组提供，这里只做检索用） */
  description: string
  /** 精简参数说明，多行 "name: 描述 (类型, 必填/可选)" */
  params: string
  /** schema 里 action 属性的枚举值 */
  actions: string[]
  /** 中文别名 */
  aliases: string[]
  /** 工具级读写聚合：全是读 / 全是写 / 读写混装 */
  access: "read" | "write" | "mixed"
  /** 该工具里的写操作（模型看到就知道哪些要用户确认） */
  writeActions: string[]
  /** 真实 Tool 实例 —— 启用时绑定的就是它 */
  instance: StructuredToolInterface
}

/** 单个关键词的命中记录 */
export interface ToolKeywordHit {
  /** 命中的关键词 */
  keyword: string
  /** 命中落在哪个字段 */
  field: FieldKey
  /** 该关键词的得分 */
  score: number
  /** 是否是核心关键词（整词）—— 核心关键词分数高于派生碎片 */
  core: boolean
}

/** 检索命中结果 */
export interface ToolCatalogMatch {
  entry: ToolCatalogEntry
  /** 命中强度，越大越相关 */
  score: number
  /** 命中的查询片段（碎片已合并进核心关键词） */
  matched: string[]
  /** 命中落在哪些字段（名称/别名/操作/描述/参数） */
  fields: string[]
  /** 逐关键词的得分，核心关键词在前 */
  hits: ToolKeywordHit[]
}

/** 检索结果：本 Agent 能用的命中 + 存在但归别的 Agent 的命中 */
export interface ToolCatalogSearchResult {
  /** 白名单内的命中 */
  inside: ToolCatalogMatch[]
  /** 白名单外的命中（用于生成转交提示） */
  outside: ToolCatalogMatch[]
}

/** 检索时的字段权重 */
const FIELD_WEIGHT = {
  name: 40,
  alias: 35,
  action: 30,
  description: 18,
  params: 10,
} as const

/** 整串精确命中（片段与字段值完全相等）的加分 */
const EXACT_WEIGHT = {
  name: 120,
  alias: 100,
  action: 95,
} as const

/** 派生碎片（二元组、标识符拆分）的权重系数 */
const FRAGMENT_FACTOR = 0.35

/** 描述里提到别的工具名时的折扣 */
const CROSS_REF_FACTOR = 0.25

/** 低于这个分的命中不展示（多为「描述里提到别的工具」造成的弱命中） */
const MIN_MATCH_SCORE = 5

/** 字段对应的展示名 */
export const FIELD_LABEL = {
  name: "名称",
  alias: "别名",
  action: "操作",
  description: "描述",
  params: "参数",
} as const

type FieldKey = keyof typeof FIELD_WEIGHT

/** 取描述的首句作为摘要；首句太短则继续拼接，直到够长或到上限 */
function summarize(description: string, limit = 120): string {
  const text = description.replace(/\s+/g, " ").trim()
  if (!text) return ""
  const parts = text.split(/(?<=[。；;!?])\s*/)
  let out = ""
  for (const part of parts) {
    if (out.length + part.length > limit) break
    out += part
    if (out.length >= 24) break
  }
  return (out || text.slice(0, limit)).trim()
}

/** JSON schema 类型 → 短类型名 */
function typeNameOf(schema: any): string {
  if (!schema) return "any"
  const t = schema.type
  if (Array.isArray(t)) return t.join("|")
  if (t === "integer" || t === "number") return "number"
  if (t === "boolean") return "boolean"
  if (t === "array") return "array"
  if (t === "object") return "object"
  return "string"
}

/**
 * 把 JSON schema 压成多行 "name: 描述 (类型, 必填/可选)" 文本
 *
 * 只保留每个属性的 description + 类型 + required 标记，丢掉嵌套结构 ——
 * 嵌套结构在启用后由完整 schema 提供，目录里重复一遍没有价值。
 */
function simplifyParams(schema: any): string {
  const props = schema?.properties
  if (!props || typeof props !== "object") return ""
  const required: string[] = Array.isArray(schema?.required) ? schema.required : []

  const lines: string[] = []
  for (const [key, value] of Object.entries<any>(props)) {
    const desc = typeof value?.description === "string" ? value.description : ""
    const req = required.includes(key) ? "必填" : "可选"
    let line = `${key}: ${desc.slice(0, 70)} (${typeNameOf(value)}, ${req})`
    // action 的枚举单独放在 actions 字段，不在这里重复
    if (key !== "action" && Array.isArray(value?.enum) && value.enum.length <= 12) {
      line += ` [${value.enum.join("|")}]`
    }
    lines.push(line)
  }
  return lines.join("\n")
}

/** 取出 schema 里 action 属性的枚举 */
function extractActions(schema: any): string[] {
  const action = schema?.properties?.action
  return Array.isArray(action?.enum) ? action.enum.map((v: any) => String(v)) : []
}

/** 查询分词结果 */
export interface QuerySegments {
  /** 核心关键词：整词（按空格与标点切出的词）、中文连续串、英文标识符、中英混排词 */
  phrases: string[]
  /** 派生碎片：中文二元组、英文标识符按 _ - . 拆出的部分 */
  fragments: string[]
}

/**
 * 查询分词
 *
 * 中文没有空格，按整串匹配必然失败（「下载600584.SH行情数据」整串匹配不到任何东西）。
 * 策略：
 * - 整词优先：按空格与标点切词，每个词整体作为核心关键词（「数据管理」「data_manager」「k线」）
 * - 连续中文 → 核心关键词 + 二元组碎片（「行情数据」→ 行情数据 / 行情 / 场数 / 数据）
 * - 连续英文数字 → 核心关键词 + 按 _ - . 拆分的碎片（「download_quote」→ download_quote/download/quote）
 * - 过短的片段丢弃（单字中文、两字母英文噪音太大 ——「ma」会命中 data_manager 里的 "ma"）
 */
export function tokenizeQuerySegments(query: string): QuerySegments {
  const q = (query ?? "").toLowerCase()
  const phrases = new Set<string>()
  const fragments = new Set<string>()

  const words = q.split(/[\s,，。、;；:：!！?？/\\()（）\[\]{}"'`~]+/).filter(Boolean)
  for (const word of words) {
    const hasCjk = /[㐀-鿿]/.test(word)
    const hasLatin = /[a-z]/.test(word)

    // 混排词（k线 / 600549的）整体保留，纯英文词 3 字以上，纯数字词 4 位以上
    if (hasCjk ? word.length >= 2 : hasLatin ? word.length >= 3 : word.length >= 4) {
      phrases.add(word)
    }

    // 中文连续串
    for (const cn of word.match(/[㐀-鿿]+/g) ?? []) {
      if (cn.length >= 2) phrases.add(cn)
      for (let i = 0; i + 2 <= cn.length; i++) {
        const frag = cn.slice(i, i + 2)
        if (frag !== cn) fragments.add(frag)
      }
    }

    // 英文与数字串
    for (const en of word.match(/[a-z0-9_+.\-]+/g) ?? []) {
      if (en.length >= 3) phrases.add(en)
      if (/[_\-.]/.test(en)) {
        for (const part of en.split(/[_\-.]+/)) {
          if (part.length >= 3 && part !== en) fragments.add(part)
        }
      }
    }
  }

  return { phrases: [...phrases], fragments: [...fragments] }
}

/** 查询分词（核心关键词 + 派生碎片） */
export function tokenizeQuery(query: string): string[] {
  const { phrases, fragments } = tokenizeQuerySegments(query)
  return [...phrases, ...fragments]
}

/** 片段在条目里的命中位置 */
interface FieldHit {
  field: FieldKey
  /** 该命中的得分 */
  score: number
}

/**
 * 片段命中哪个字段
 *
 * 顺序：整串相等（名称 → 别名 → 操作）优先，其次按 名称 → 别名 → 操作 → 描述 → 参数 取第一个命中的字段。
 */
function matchField(
  seg: string,
  name: string,
  aliases: string[],
  actions: string[],
  desc: string,
  params: string,
): FieldHit | undefined {
  if (name === seg) return { field: "name", score: EXACT_WEIGHT.name }
  if (aliases.includes(seg)) return { field: "alias", score: EXACT_WEIGHT.alias }
  if (actions.includes(seg)) return { field: "action", score: EXACT_WEIGHT.action }
  if (name.includes(seg)) return { field: "name", score: FIELD_WEIGHT.name }
  if (aliases.some((a) => a.includes(seg))) return { field: "alias", score: FIELD_WEIGHT.alias }
  if (actions.some((a) => a.includes(seg))) return { field: "action", score: FIELD_WEIGHT.action }
  if (desc.includes(seg)) return { field: "description", score: FIELD_WEIGHT.description }
  if (params.includes(seg)) return { field: "params", score: FIELD_WEIGHT.params }
  return undefined
}

/** 合并碎片命中：被更长命中覆盖的片段不再单独展示 */
function pruneMatched(matched: string[]): string[] {
  return matched.filter((s) => !matched.some((o) => o !== s && o.includes(s)))
}

/** 工具目录 */
export class ToolCatalog {
  private readonly entries = new Map<string, ToolCatalogEntry>()
  /** 归一化的工具名与别名 → 工具名（判断「这段字指的是别的工具」） */
  private readonly aliasIndex = new Map<string, string>()

  constructor(tools: StructuredToolInterface[]) {
    for (const tool of tools) {
      if (!tool?.name) continue
      if (EXCLUDED_TOOLS.has(tool.name)) continue

      let schema: any = null
      try {
        schema = toJsonSchema(tool.schema)
      } catch (err) {
        console.warn(`[ToolCatalog] 工具 "${tool.name}" 的 schema 解析失败:`, err)
      }

      const description = tool.description ?? ""
      const summary = toolAccessSummary(tool.name)
      this.entries.set(tool.name, {
        name: tool.name,
        summary: summarize(description),
        description,
        params: simplifyParams(schema),
        actions: extractActions(schema),
        aliases: TOOL_ALIASES[tool.name] ?? [],
        access: summary.access,
        writeActions: summary.writeActions,
        instance: tool,
      })
    }

    this.buildAliasIndex()
    this.warnMissingAliases()
  }

  /** 建立「工具名/别名 → 工具名」索引 */
  private buildAliasIndex(): void {
    for (const entry of this.entries.values()) {
      this.aliasIndex.set(entry.name.toLowerCase(), entry.name)
      for (const alias of entry.aliases) {
        const key = alias.toLowerCase()
        if (!this.aliasIndex.has(key)) this.aliasIndex.set(key, entry.name)
      }
      for (const action of entry.actions) {
        const key = action.toLowerCase()
        if (!this.aliasIndex.has(key)) this.aliasIndex.set(key, entry.name)
      }
    }
  }

  /**
   * 这段字指的是别的工具吗
   *
   * 描述里写「用数据管理工具」是在指路，不是在说本工具具备这个能力。
   */
  private isCrossReference(segment: string, selfName: string): boolean {
    const owner = this.aliasIndex.get(segment)
    return !!owner && owner !== selfName
  }

  /** 别名表里有、目录里没有 → Tool 改名了，提醒同步 */
  private warnMissingAliases(): void {
    for (const name of Object.keys(TOOL_ALIASES)) {
      if (!this.entries.has(name)) {
        console.warn(`[ToolCatalog] 别名表中的 "${name}" 在工具目录里不存在（Tool 改名了？）`)
      }
    }
  }

  /** 取单个条目 */
  get(name: string): ToolCatalogEntry | undefined {
    return this.entries.get(name)
  }

  /** 全部条目 */
  list(): ToolCatalogEntry[] {
    return [...this.entries.values()]
  }

  /** 目录里是否有名为 name 的工具 */
  has(name: string): boolean {
    return this.entries.has(name)
  }

  /**
   * 按关键词检索工具
   *
   * @param query 查询词（可含多个词，空格/逗号、顿号分隔）
   * @param limit 最多返回几条
   * @param allowed 可用白名单（Agent 只能启用白名单内的工具）
   */
  search(query: string, limit = 6, allowed?: Set<string>): ToolCatalogMatch[] {
    return this.searchScoped(query, limit, allowed).inside
  }

  /**
   * 检索并区分「本 Agent 能用」与「存在但归别的 Agent」
   *
   * 域外的命中不能藏起来：模型搜不到 data_manager 时，
   * 要让它看到「这个能力存在，归 Strategy Agent，用 ask_strategy 转交」。
   */
  searchScoped(query: string, limit = 6, allowed?: Set<string>): ToolCatalogSearchResult {
    const { phrases, fragments } = tokenizeQuerySegments(query)
    if (!phrases.length && !fragments.length) return { inside: [], outside: [] }

    const matches: ToolCatalogMatch[] = []

    for (const entry of this.entries.values()) {
      const name = entry.name.toLowerCase()
      const aliases = entry.aliases.map((a) => a.toLowerCase())
      const actions = entry.actions.map((a) => a.toLowerCase())
      const desc = entry.description.toLowerCase()
      const params = entry.params.toLowerCase()

      let score = 0
      const hits: ToolKeywordHit[] = []
      const fields = new Set<string>()
      /** 已被核心关键词占用的字段：同一字段不再重复计碎片分 */
      const coreFields = new Set<FieldKey>()
      const coreKeywords = new Set<string>()

      // 核心关键词：整串命中优先，分数最高
      for (const seg of phrases) {
        const hit = matchField(seg, name, aliases, actions, desc, params)
        if (!hit) continue
        let value = hit.score
        if (isSoftField(hit.field) && this.isCrossReference(seg, entry.name)) {
          value *= CROSS_REF_FACTOR
        }
        score += value
        hits.push({ keyword: seg, field: hit.field, score: Math.round(value), core: true })
        fields.add(FIELD_LABEL[hit.field])
        coreFields.add(hit.field)
        coreKeywords.add(seg)
      }

      // 派生碎片：降权，且同一字段已有核心关键词命中时不再计分
      for (const seg of fragments) {
        const hit = matchField(seg, name, aliases, actions, desc, params)
        if (!hit) continue
        if (coreFields.has(hit.field)) continue
        let value = hit.score * FRAGMENT_FACTOR
        if (isSoftField(hit.field) && this.isCrossReference(seg, entry.name)) {
          value *= CROSS_REF_FACTOR
        }
        score += value
        hits.push({ keyword: seg, field: hit.field, score: Math.round(value), core: false })
        fields.add(FIELD_LABEL[hit.field])
      }

      // 覆盖度加成：核心关键词命中越多越可能是用户想要的那个
      if (coreKeywords.size > 1) score += (coreKeywords.size - 1) * 8

      if (score >= MIN_MATCH_SCORE) {
        const matched = pruneMatched(hits.map((h) => h.keyword))
        matches.push({ entry, score, matched, fields: [...fields], hits })
      }
    }

    matches.sort((a, b) => b.score - a.score || a.entry.name.localeCompare(b.entry.name))

    const inside: ToolCatalogMatch[] = []
    const outside: ToolCatalogMatch[] = []
    for (const m of matches) {
      if (allowed && !allowed.has(m.entry.name)) outside.push(m)
      else inside.push(m)
    }
    return { inside: inside.slice(0, limit), outside: outside.slice(0, limit) }
  }
}

/** 软字段：描述与参数里的命中最容易是指路（提到别的工具）而不是能力 */
function isSoftField(field: FieldKey): boolean {
  return field === "description" || field === "params"
}

/** 目录构建（异步，含插件工具） */
export async function buildToolCatalog(): Promise<ToolCatalog> {
  const tools = await getAllTools()
  const catalog = new ToolCatalog(tools)

  // 能力地图与真实工具的一致性自检：地图会注入 system prompt，漂移了就是模型被误导
  const issues = [
    ...verifyCapabilityMap(catalog, AGENT_TOOL_CONFIG),
    ...verifyActionAccess(
      tools.map((t) => {
        let schema: any = null
        try {
          schema = toJsonSchema(t.schema)
        } catch {
          schema = null
        }
        return { name: t.name, schema }
      }),
    ),
  ]
  if (issues.length) {
    console.warn("[CapabilityMap] 能力地图 / 读写属性与工具目录不一致：")
    for (const issue of issues) console.warn(`  - ${issue}`)
  }

  return catalog
}

/**
 * 全局单例目录
 *
 * 插件加载是一次性的，没必要每个 Agent 节点都重建一份。
 */
let catalogPromise: Promise<ToolCatalog> | null = null

export function getToolCatalog(): Promise<ToolCatalog> {
  if (!catalogPromise) {
    catalogPromise = buildToolCatalog().catch((err) => {
      // 构建失败要能重试，不能把错误永久缓存住
      catalogPromise = null
      throw err
    })
  }
  return catalogPromise
}
