/**
 * 交易信号生成节点
 */

import { registerNode } from '../registry'
import type { NodeRegistryEntry } from '../types'

export const signalGenerationNode: NodeRegistryEntry = {
  id: 'signal-generation',
  label: '交易信号生成',
  nodeType: 'signal',
  category: 'signal',
  icon: 'fas fa-bolt',
  description: '根据指标或公式生成目标持仓方向信号。命中做多条件 → 目标持多(+1)；命中做空条件 → 目标持空(-1)；两个条件都不命中 → 目标空仓(0)，空仓会把已有持仓平掉。',
  inputs: ['indicator', 'timeseries'],
  outputs: ['signal'],
  hasInput: true,
  hasOutput: false,
  params: [
    { key: 'type', label: '类型', type: 'select', default: '股票', options: ['股票', '期货', '期权'] },
    {
      key: 'buy',
      label: '目标做多条件',
      type: 'text',
      default: 'MA_5-MA_15 >= 0',
      description: '命中 → 目标持多(+1)。与做空条件都不命中 → 目标空仓(0)，已有持仓会被平掉',
    },
    {
      key: 'sell',
      label: '目标做空条件',
      type: 'text',
      default: 'MA_5-MA_15 < 0',
      description: '命中 → 目标持空(-1)，需开启「允许做空」且标的在可做空名单内，否则按目标空仓(0)处理',
    },
    {
      key: 'allowShort',
      label: '允许做空',
      type: 'boolean',
      default: false,
      description: '允许目标持空。关闭时做空条件命中按目标空仓(0)处理',
    },
  ],
  example: { type: '股票', buy: 'MA_5-MA_15 >= 0', sell: 'MA_5-MA_15 < -1', allowShort: true }
}

registerNode(signalGenerationNode)
