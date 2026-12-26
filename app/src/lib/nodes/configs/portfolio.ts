/**
 * 投资组合节点
 */

import { registerNode } from '../registry'
import type { NodeRegistryEntry } from '../types'

export const portfolioNode: NodeRegistryEntry = {
  id: 'portfolio',
  label: '投资组合',
  nodeType: 'portfolio',
  category: 'execution',
  icon: 'fas fa-layer-group',
  description: '管理多标的投资组合，可配置仓位比例、sizing 方法和约束条件。',
  inputs: ['signal'],
  outputs: ['signal'],
  params: [
    { key: 'configId', label: '配置 ID', type: 'config-select', default: '', placeholder: '选择或创建配置', options: [] },
    { key: 'configDesc', label: '配置简介', type: 'textarea', default: '', placeholder: '描述策略投资目标、风险偏好等' },
    { key: 'positionRatio', label: '仓位比例', type: 'number', default: 1.0, min: 0, max: 1, step: 0.1 },
    { key: 'allowShort', label: '允许做空', type: 'boolean', default: false, description: '允许目标持空，关闭时做空信号按目标空仓处理' },
    {
      key: 'sizing_method',
      label: '仓位计算方法',
      type: 'select',
      default: 'equal',
      options: [
        { label: '等权分配', value: 'equal' },
        { label: 'Kelly 公式', value: 'kelly' },
        { label: '目标波动率', value: 'volatility_target' },
        { label: '信号强度加权', value: 'strength' },
        { label: 'MVO 均值方差', value: 'mvo' },
      ],
      description: '选择仓位计算模型，只创建被选中的那一个（其余模型及其递推状态不占内存）',
    },
    { key: 'max_single_pct', label: '单标的上限', type: 'number', default: 1.0, min: 0, max: 1, step: 0.1, description: '仓位模型输出的单标的上限（0~1）' },
    { key: 'max_total_pct', label: '总仓位上限', type: 'number', default: 1.0, min: 0, max: 1, step: 0.1, description: '仓位模型输出的总仓位上限，缺省时等同总敞口上限' },
    { key: 'max_gross_pct', label: '总敞口上限', type: 'number', default: 1.0, min: 0, max: 1, step: 0.1, description: '仓位模型输出的总敞口上限 Σ|w|' },
    { key: 'max_net_pct', label: '净敞口上限', type: 'number', default: 0.0, min: 0, max: 1, step: 0.1, description: '仓位模型输出的净敞口上限 |Σ dir·w|，0=不限制' },
    { key: 'volatility_target', label: '波动率目标', type: 'number', default: 0.02, min: 0, max: 1, step: 0.01, dependsOn: 'sizing_method', dependsValue: 'volatility_target', description: '日波动率目标（目标波动率模型）' },
    { key: 'kelly_min_samples', label: '凯利最小样本数', type: 'number', default: 10, min: 1, dependsOn: 'sizing_method', dependsValue: 'kelly', description: 'Kelly 模型的最少收益样本数，不足则回退等权' },
    { key: 'mvo_mean_method', label: 'MVO 均值估计', type: 'select', default: 'kalman', dependsOn: 'sizing_method', dependsValue: 'mvo', options: [
      { label: 'Kalman 滤波', value: 'kalman' },
      { label: '样本均值', value: 'sample' },
    ]},
    { key: 'mvo_cov_method', label: 'MVO 协方差估计', type: 'select', default: 'ewma_shrunk', dependsOn: 'sizing_method', dependsValue: 'mvo', options: [
      { label: 'EWMA 收缩', value: 'ewma_shrunk' },
      { label: '样本协方差', value: 'sample' },
      { label: 'Ledoit-Wolf', value: 'ledoit_wolf' },
    ]},
    { key: 'mvo_risk_aversion', label: 'MVO 风险厌恶', type: 'number', default: 6.0, min: 0, step: 0.1, dependsOn: 'sizing_method', dependsValue: 'mvo', description: '风险厌恶系数 γ，越大越保守' },
    { key: 'mvo_turnover_penalty', label: 'MVO 换手惩罚', type: 'number', default: 1.0, min: 0, step: 0.1, dependsOn: 'sizing_method', dependsValue: 'mvo', description: '换手惩罚系数 κ' },
    { key: 'mvo_turnover_horizon', label: 'MVO 换手周期', type: 'number', default: 10.0, min: 1, step: 1, dependsOn: 'sizing_method', dependsValue: 'mvo', description: '预期持有天数 H' },
    { key: 'mvo_cost_rate', label: 'MVO 单边成本率', type: 'number', default: 0.00084, min: 0, step: 0.00001, dependsOn: 'sizing_method', dependsValue: 'mvo', description: '单边综合成本率，用于惩罚换手' },
    { key: 'mvo_max_weight', label: 'MVO 单标的上限', type: 'number', default: 0.6, min: 0, max: 1, step: 0.05, dependsOn: 'sizing_method', dependsValue: 'mvo' },
    { key: 'mvo_vol_target', label: 'MVO 波动率目标', type: 'number', default: 0.2, min: 0, max: 1, step: 0.01, dependsOn: 'sizing_method', dependsValue: 'mvo', description: '年化波动率目标' },
    { key: 'mvo_vol_target_enabled', label: 'MVO 波动率目标启用', type: 'boolean', default: false, dependsOn: 'sizing_method', dependsValue: 'mvo' },
    { key: 'mvo_min_samples', label: 'MVO 最小样本数', type: 'number', default: 60, min: 1, dependsOn: 'sizing_method', dependsValue: 'mvo', description: '收益样本不足则回退等权' },
    { key: 'mvo_min_names', label: 'MVO 最小候选数', type: 'number', default: 2, min: 1, dependsOn: 'sizing_method', dependsValue: 'mvo', description: '候选标的不足则回退等权' },
    { key: 'reversal_mode', label: '反手策略', type: 'select', default: 'two_bar', options: [
      { label: '两根 bar 反手', value: 'two_bar' },
    ], description: '反手时的成交时序。two_bar=先平后开，分两根 bar 成交' },
    { key: 'maxPositions', label: '最大持仓数', type: 'number', default: 0, min: 0, step: 1, description: '组合层最大持仓数，0=不限' },
    { key: 'maxSinglePct', label: '单标的硬上限', type: 'number', default: 1.0, min: 0, max: 1, step: 0.05, description: '组合层单标的占比硬上限（0~1），在仓位模型结果之上再收紧' },
    { key: 'maxGrossPct', label: '总敞口硬上限', type: 'number', default: 1.0, min: 0, max: 1, step: 0.05, description: '组合层总敞口上限（多头+空头）' },
    { key: 'maxNetPct', label: '净敞口硬上限', type: 'number', default: 1.0, min: 0, max: 1, step: 0.05, description: '组合层净敞口上限（多头-空头）' },
  ],
  example: { positionRatio: 1.0, sizing_method: 'equal' }
}

registerNode(portfolioNode)
