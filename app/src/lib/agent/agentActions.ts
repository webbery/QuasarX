/**
 * 内置产物动作处理器
 *
 * 动作是「声明式 + 用户点击」的：Agent 在产物里声明能做什么，
 * 用户点击后才由这里真正执行。
 *
 * P0 接通：
 * - strategy.apply_patch  应用策略修改提案（写 historyStore）
 * - backtest.run_backtest 执行回测（读写门禁产卡用）
 * - open_panel            切换到指定分析面板
 *
 * P1 接通（走 app/src/composables/useStrategyControl.ts 统一 API）：
 * - run_strategy          远程启动策略（service mode: 1）
 * - stop_strategy         远程停止策略（service mode: 2）
 * - deploy_strategy       部署本地策略的最新版本到 service
 *
 * 写操作（tool.action）：门禁产待确认卡，用户点击后才执行，
 * 副作用逻辑统一在 lib/tools/*.ts 的 executeXxx 里，这里只做转发。
 */

import { registerAction } from './actionRegistry'
import { type PatchArtifact } from './artifacts'
import { applyStrategyUpdate, executeCreateStrategy, executeDeleteStrategy } from '@/lib/tools/strategy'
import {
  executeDeleteFinance,
  executeDeleteQuote,
  executeDownloadFinance,
  executeDownloadQuote,
  executeImportQuote,
} from '@/lib/tools/data'
import { executeRunBacktest } from '@/lib/tools/backtest'
import { executeXgboostDelete, executeXgboostTrain } from '@/lib/tools/analysis'
import { useStrategyControl } from '@/composables/useStrategyControl'
import { useHistoryStore } from '@/stores/history'

let registered = false

/**
 * 从 historyStore 取策略最新版本，组装成可部署的策略 JSON。
 *
 * 部署载荷 = { ...graph, data }
 *   - graph: { nodes, edges }
 *   - data:  策略级配置，含 data.models（XGBoost 模型绑定）
 */
function buildDeployPayload(strategyId: string): {
  ok: boolean
  message?: string
  json?: any
  versionLabel?: string
} {
  const history = useHistoryStore()
  const strategy = history.strategies.find((s) => s.id === strategyId)
  if (!strategy) {
    return { ok: false, message: `找不到策略 ${strategyId}` }
  }
  const version = history.getLatestVersion(strategyId)
  if (!version) {
    return { ok: false, message: `策略「${strategy.name}」还没有任何版本，无法部署` }
  }
  const graph = strategy.graph
  if (!graph?.nodes?.length) {
    return { ok: false, message: `策略「${strategy.name}」缺少策略图节点，无法部署` }
  }
  return {
    ok: true,
    json: { ...graph, data: strategy.data ?? {} },
    versionLabel: version.remark || version.id,
  }
}

/** 幂等注册（多次调用只注册一次） */
export function ensureAgentActionsRegistered(): void {
  if (registered) return
  registered = true

  /* ---------- 应用策略修改提案 ---------- */
  registerAction('strategy.apply_patch', async (action, ctx) => {
    const artifact = ctx.artifact as PatchArtifact

    if (artifact.kind !== 'patch') {
      return { ok: false, message: '该操作只能作用于策略修改提案' }
    }

    const payload = artifact.payload
    const strategyId =
      (action.params?.strategyId as string | undefined) || payload?.target?.strategyId

    if (!strategyId) {
      return { ok: false, message: '提案缺少 strategyId，无法应用' }
    }

    if (!payload?.validation?.valid) {
      const errors = payload?.validation?.errors ?? []
      return {
        ok: false,
        message: `提案结构校验未通过，已拒绝应用：${errors.join('；') || '未知错误'}`,
      }
    }

    if (!payload?.graph) {
      return { ok: false, message: '提案缺少策略图数据，无法应用' }
    }

    const result = await applyStrategyUpdate(
      strategyId,
      payload.graph,
      `Agent 提案应用 ${new Date().toLocaleString('zh-CN')}`,
    )

    return { ok: result.ok, message: result.message }
  })

  /* ---------- 行情数据下载（写操作，需用户点击确认） ---------- */
  registerAction('data_manager.download_quote', async (action, ctx) => {
    try {
      const result = await executeDownloadQuote(action.params ?? {}, {
        emitArtifact: ctx.emitArtifact,
      })
      return { ok: true, message: result.text }
    } catch (e) {
      const reason = e instanceof Error ? e.message : String(e)
      return { ok: false, message: `下载行情数据失败：${reason}` }
    }
  })

  /* ---------- 财务数据下载（写操作，需用户点击确认） ---------- */
  registerAction('data_manager.download_finance', async (action, ctx) => {
    try {
      const result = await executeDownloadFinance(action.params ?? {}, {
        emitArtifact: ctx.emitArtifact,
      })
      return { ok: true, message: result.text }
    } catch (e) {
      const reason = e instanceof Error ? e.message : String(e)
      return { ok: false, message: `下载财务数据失败：${reason}` }
    }
  })

  /* ---------- 行情数据导入（写操作，需用户点击确认） ---------- */
  registerAction('data_manager.import_quote', async (action, ctx) => {
    try {
      const result = await executeImportQuote(action.params ?? {}, {
        emitArtifact: ctx.emitArtifact,
      })
      return { ok: true, message: result.text }
    } catch (e) {
      const reason = e instanceof Error ? e.message : String(e)
      return { ok: false, message: `导入行情数据失败：${reason}` }
    }
  })

  /* ---------- 删除行情数据（不可逆，需用户点击确认） ---------- */
  registerAction('data_manager.delete_quote', async (action, ctx) => {
    try {
      const result = await executeDeleteQuote(action.params ?? {}, {
        emitArtifact: ctx.emitArtifact,
      })
      return { ok: true, message: result.text }
    } catch (e) {
      const reason = e instanceof Error ? e.message : String(e)
      return { ok: false, message: `删除行情数据失败：${reason}` }
    }
  })

  /* ---------- 删除财务数据（不可逆，需用户点击确认） ---------- */
  registerAction('data_manager.delete_finance', async (action, ctx) => {
    try {
      const result = await executeDeleteFinance(action.params ?? {}, {
        emitArtifact: ctx.emitArtifact,
      })
      return { ok: true, message: result.text }
    } catch (e) {
      const reason = e instanceof Error ? e.message : String(e)
      return { ok: false, message: `删除财务数据失败：${reason}` }
    }
  })

  /* ---------- 创建策略图（写操作，需用户点击确认） ---------- */
  registerAction('strategy.create_strategy', async (action, ctx) => {
    try {
      const result = await executeCreateStrategy(action.params ?? {}, {
        emitArtifact: ctx.emitArtifact,
      })
      return { ok: true, message: result.text }
    } catch (e) {
      const reason = e instanceof Error ? e.message : String(e)
      return { ok: false, message: `创建策略图失败：${reason}` }
    }
  })

  /* ---------- 删除策略图（不可逆，需用户点击确认） ---------- */
  registerAction('strategy.delete_strategy', async (action, ctx) => {
    try {
      const result = await executeDeleteStrategy(action.params ?? {}, {
        emitArtifact: ctx.emitArtifact,
      })
      return { ok: true, message: result.text }
    } catch (e) {
      const reason = e instanceof Error ? e.message : String(e)
      return { ok: false, message: `删除策略图失败：${reason}` }
    }
  })

  /* ---------- 训练 XGBoost 模型（写操作，需用户点击确认） ---------- */
  registerAction('analysis.xgboost_train', async (action, ctx) => {
    try {
      const result = await executeXgboostTrain(action.params ?? {}, {
        emitArtifact: ctx.emitArtifact,
      })
      return { ok: true, message: result.text }
    } catch (e) {
      const reason = e instanceof Error ? e.message : String(e)
      return { ok: false, message: `XGBoost 训练失败：${reason}` }
    }
  })

  /* ---------- 删除 XGBoost 模型（不可逆，需用户点击确认） ---------- */
  registerAction('analysis.xgboost_delete', async (action, ctx) => {
    try {
      const result = await executeXgboostDelete(action.params ?? {}, {
        emitArtifact: ctx.emitArtifact,
      })
      return { ok: true, message: result.text }
    } catch (e) {
      const reason = e instanceof Error ? e.message : String(e)
      return { ok: false, message: `删除 XGBoost 模型失败：${reason}` }
    }
  })

  /* ---------- 执行回测（门禁产卡用：tool.action） ---------- */
  registerAction('backtest.run_backtest', async (action, ctx) => {
    try {
      const result = await executeRunBacktest(action.params ?? {}, {
        emitArtifact: ctx.emitArtifact,
      })
      return { ok: true, message: result.text }
    } catch (e) {
      const reason = e instanceof Error ? e.message : String(e)
      return { ok: false, message: `执行回测失败：${reason}` }
    }
  })

  /* ---------- 打开已有分析面板 ---------- */
  registerAction('open_panel', async (action) => {
    const tab = action.params?.tab as string | undefined
    if (!tab) return { ok: false, message: '缺少 tab 参数' }
    window.dispatchEvent(new CustomEvent('switch-analysis-tab', { detail: { tab } }))
    return { ok: true, message: `已切换到 ${tab} 面板` }
  })

  /* ---------- 远程启动策略 ---------- */
  registerAction('run_strategy', async (action) => {
    const name = action.params?.name as string | undefined
    if (!name) return { ok: false, message: '缺少 name 参数（策略名）' }

    const result = await useStrategyControl().start(name)
    return { ok: result.success, message: result.message }
  })

  /* ---------- 远程停止策略 ---------- */
  registerAction('stop_strategy', async (action) => {
    const name = action.params?.name as string | undefined
    if (!name) return { ok: false, message: '缺少 name 参数（策略名）' }

    const result = await useStrategyControl().stop(name)
    return { ok: result.success, message: result.message }
  })

  /* ---------- 部署本地策略的最新版本 ---------- */
  registerAction('deploy_strategy', async (action) => {
    const strategyId = action.params?.strategyId as string | undefined
    const name = action.params?.name as string | undefined
    if (!strategyId && !name) {
      return { ok: false, message: '缺少 strategyId 或 name 参数' }
    }

    const payload = strategyId
      ? buildDeployPayload(strategyId)
      : { ok: false, message: '部署需要 strategyId（本地策略 id）' }

    if (!payload.ok || !payload.json) {
      return { ok: false, message: payload.message }
    }

    const history = useHistoryStore()
    const strategy = history.strategies.find((s) => s.id === strategyId)
    const strategyName = name || strategy?.name || strategyId!

    const result = await useStrategyControl().deploy(strategyName, payload.json)
    if (!result.success && result.conflict) {
      return {
        ok: false,
        message: `${result.message}（可先停止该策略，或用强制部署）`,
      }
    }
    return { ok: result.success, message: result.message }
  })
}
