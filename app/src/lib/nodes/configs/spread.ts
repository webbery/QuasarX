/**
 * 价差计算节点
 */

import { registerNode } from '../registry'
import type { NodeRegistryEntry } from '../types'

export const spreadNode: NodeRegistryEntry = {
  id: 'spread',
  label: '价差计算',
  nodeType: 'spread',
  category: 'process',
  icon: 'fas fa-arrows-alt-h',
  description: '计算两个标的之间的价差，支持简单价差(A-B)、对数价差(ln(A)-ln(B))和滚动回归(A-β×B)。适用于配对交易。',
  inputs: ['timeseries', 'timeseries'],
  outputs: ['spread'],
  hasInput: true,
  hasOutput: true,
  params: [
    { key: 'symbolA', label: '标的A', type: 'text', default: 'sz.600000', placeholder: '输入标的A的代码（如 sz.600000）', description: '分子腿代码，留空则按上游连接顺序取第一条腿' },
    { key: 'stockB', label: '标的B', type: 'text', default: 'sz.600036', placeholder: '输入标的B的代码（如 sz.600036）', description: '仅作记录，后端按第二条上游连接取分母腿，此处填写不生效' },
    { key: 'method', label: '方法', type: 'select', default: 'rolling_regression', options: [
      { label: '简单价差 (A - B)', value: 'simple_diff' },
      { label: '对数价差 (ln(A) - ln(B))', value: 'log_diff' },
      { label: '滚动回归 (A - β×B)', value: 'rolling_regression' }
    ]},
    { key: 'window', label: '窗口大小', type: 'number', default: 60, min: 10, max: 500, step: 10, unit: '天' },
    { key: 'beta', label: '对冲比例β', type: 'number', default: 1.0, min: 0.1, max: 10.0, step: 0.1 },
    { key: 'priceField', label: '价格字段', type: 'select', default: 'close', options: [
      { label: '收盘价', value: 'close' },
      { label: '开盘价', value: 'open' },
      { label: '最高价', value: 'high' },
      { label: '最低价', value: 'low' },
      { label: '成交量', value: 'volume' },
    ], description: '从上游取哪个价格字段，边上已指定字段时优先用边上的' },
  ],
  example: { symbolA: 'sz.600000', method: 'rolling_regression', window: 60, beta: 1.0, priceField: 'close' }
}

registerNode(spreadNode)
