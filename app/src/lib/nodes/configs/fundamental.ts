/**
 * 基本面数据节点
 * 从本地财务数据库读取财报数据（利润表/成长/资产负债/经营/现金流/杜邦），
 * 按报告期对齐到行情日期，输出 类别.字段 形式的基本面因子。
 *
 * 需从上游行情节点取标的列表（输入连接点），下游公式节点用
 * profit.total_share / profit.revenue_ttm 这样的字段名引用。
 */

import { registerNode } from '../registry'
import type { NodeRegistryEntry } from '../types'

export const fundamentalNode: NodeRegistryEntry = {
  id: 'fundamental',
  label: '基本面数据',
  nodeType: 'fundamental',
  category: 'input',
  icon: 'fas fa-file-invoice-dollar',
  description: '从本地财务数据库读取基本面数据（利润表/成长/资产负债/经营/现金流/杜邦），按报告期对齐到行情日期。需连接上游行情节点取标的，输出以 类别.字段 命名（如 profit.total_share）。',
  inputs: ['symbols'],
  outputs: ['fundamental'],
  hasInput: true,
  hasOutput: true,
  params: [
    {
      key: 'categories',
      label: '数据类别',
      type: 'text',
      default: '',
      description: '逗号分隔的类别列表（profit/growth/balance/operation/cashflow/dupont），留空=自动推断下游实际用到的类别'
    },
    {
      key: 'fields',
      label: '字段',
      type: 'text',
      default: '',
      description: '逗号分隔的字段名，留空=该类别全部字段。派生字段（profit.revenue_ttm、profit.total_share_adj）也可直接填写'
    },
    {
      key: 'lookback',
      label: '历史期数',
      type: 'number',
      default: 8,
      min: 1,
      max: 40,
      description: '读取历史财报期数（默认 8 = 2 年季报）'
    },
    {
      key: 'alignMode',
      label: '时间对齐',
      type: 'select',
      default: 'latest',
      options: [
        { label: '前向填充', value: 'latest' },
        { label: '线性插值', value: 'interpolate' }
      ],
      description: 'latest=前向填充（按公告日取最新已发布财报），interpolate=在两期财报之间线性插值'
    }
  ],
  example: { categories: 'profit', fields: 'total_share,revenue_ttm', lookback: 8, alignMode: 'latest' }
}

registerNode(fundamentalNode)
