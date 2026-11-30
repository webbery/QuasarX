<!-- 共享列式时序图：Agent 产物与可视化分析面板共用同一个渲染组件 -->
<template>
  <div class="ui-view">
    <div ref="chartRef" class="ui-view__canvas" :style="{ height: canvasHeight }"></div>
  </div>
</template>

<script setup lang="ts">
import { computed, nextTick, onMounted, watch } from 'vue'
import * as echarts from 'echarts'
import { useECharts } from '@/components/report/composables/useECharts'
import {
  buildTimeseriesOption,
  type TimeSeriesData,
  type TimeSeriesOptions,
} from '@/lib/charts/options/timeseries'

const props = withDefaults(
  defineProps<{
    data: Record<string, unknown> | TimeSeriesData
    params?: Record<string, unknown>
    /** 图区高度；不传则填满父容器 */
    height?: number
    density?: string
  }>(),
  { height: 0, density: 'full' },
)

const { chartRef, initChart, updateChart } = useECharts(false)

const canvasHeight = computed(() => (props.height > 0 ? `${props.height}px` : '100%'))

const option = computed(() => {
  const p = props.params ?? {}
  return buildTimeseriesOption(props.data as unknown as TimeSeriesData, {
    chartType: (p.chart_type as TimeSeriesOptions['chartType']) ?? 'line',
    smooth: p.smooth as boolean | undefined,
    legend: p.legend as boolean | undefined,
    zoom: (p.zoom as TimeSeriesOptions['zoom']) ?? 'none',
    logY: p.log_y as boolean | undefined,
    showThresholds: p.thresholds as boolean | undefined,
    bandColor: p.band_color as string | undefined,
  })
})

function render() {
  if (!chartRef.value) return
  if (!echarts.getInstanceByDom(chartRef.value)) {
    initChart()
  }
  updateChart(option.value, true)
}

onMounted(() => nextTick(render))

watch(
  () => [props.data, props.params],
  () => nextTick(render),
  { deep: true },
)
</script>

<style scoped>
.ui-view {
  width: 100%;
  height: 100%;
  min-height: 180px;
}

.ui-view__canvas {
  width: 100%;
}
</style>
