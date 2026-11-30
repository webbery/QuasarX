/**
 * 图表控件定义
 *
 * 单独成文件：类型定义（uiTypes）与 resolver 都要用同一份控件表，
 * 放在一起避免循环依赖，也免得两处各写一遍默认值。
 */

import type { UiControlDef } from './types'

/** 图形类型 */
export const CHART_TYPE_OPTIONS = [
  { value: 'line', label: '折线' },
  { value: 'area', label: '面积' },
  { value: 'bar', label: '柱状' },
  { value: 'scatter', label: '散点' },
]

/** 缩放方式 */
export const ZOOM_OPTIONS = [
  { value: 'none', label: '不缩放' },
  { value: 'inside', label: '滚轮' },
  { value: 'slider', label: '滑块' },
  { value: 'both', label: '滚轮+滑块' },
]

/** 通用时序图的呈现层控件 */
export const TIMESERIES_VIEW_CONTROLS: UiControlDef[] = [
  {
    key: 'chart_type',
    label: '图形',
    kind: 'select',
    layer: 'view',
    options: CHART_TYPE_OPTIONS,
    default: 'line',
  },
  { key: 'smooth', label: '平滑', kind: 'toggle', layer: 'view', default: false },
  { key: 'legend', label: '图例', kind: 'toggle', layer: 'view', default: false },
  { key: 'zoom', label: '缩放', kind: 'select', layer: 'view', options: ZOOM_OPTIONS, default: 'none' },
  { key: 'thresholds', label: '参考线', kind: 'toggle', layer: 'view', default: true },
  { key: 'log_y', label: '对数轴', kind: 'toggle', layer: 'view', default: false },
]
