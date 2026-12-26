/**
 * 节点配置 — 统一入口
 *
 * 导入此文件时自动注册所有节点类型。
 * 新增节点：创建 configs/xxx.ts → 在此处加一行 import 即可。
 */

import './configs/input'
import './configs/macroInput'
import './configs/fundamental'
import './configs/function'
import './configs/signal'
import './configs/execution'
import './configs/risk'
import './configs/spread'
import './configs/portfolio'
import './configs/ml'
import './configs/utility'
import './configs/emd'
import './configs/hmm'
import './configs/resample'
import './configs/cusum'
import './configs/formula'
import './configs/factorCombine'
import './configs/breakout'

export { getNode, getAllNodes, getNodesByCategory, getAllCategories, searchNodes, getNodeIcon, getNodeColor, convertLabelsToKeys, convertKeysToLabels, normalizeCodeParams } from './registry'
export { createStrategyNode } from './factory'
export { CATEGORY_ICONS } from './types'
export type {
  NodeRegistryEntry,
  ParamSchema,
  NodeCategory,
  NodeParamConfig,
  NodeInstanceData,
  StrategyFlowNode,
  CreateStrategyNodeOptions,
} from './types'
