<template>
  <div class="main-container">
    <FlowTabHeader v-model="activeTab" />

    <!-- 流程图面板 -->
    <div v-show="activeTab === 'flow'" class="flow-panel">
      <div class="flow-container-wrapper">
        <InfoPanel ref="infoPanelRef" />

        <!-- 回测配置栏（顶部） -->
        <div class="backtest-config-bar">
          <label class="config-label">回测周期</label>
          <DateRangeParam
            :value="backtestRange"
            @update="updateBacktestRange"
          />
          <label class="config-label">滑点</label>
          <span class="slippage-input-wrapper">
            <input
              v-model.number="strategySlippage"
              type="number"
              class="slippage-input"
              min="0"
              max="0.01"
              step="0.0001"
              title="固定比例滑点率（比例值，如 0.0005 表示 0.05%）；执行节点使用「固定比例」滑点模型时生效"
            />
          </span>
          <label class="config-label" style="margin-left: 8px;">本金</label>
          <span class="capital-input-wrapper">
            <span class="capital-prefix">¥</span>
            <input
              v-model.number="strategyCapital"
              type="number"
              class="capital-input"
              min="10000"
              step="100000"
              placeholder="初始资金"
            />
          </span>
        </div>

        <FlowCanvas
          ref="flowCanvasRef"
          :nodes="getNodes"
          :edges="getEdges"
          :is-valid-connection="isValidConnection"
          @pane-ready="onPaneReady"
          @drop="onDrop"
          @dragover="onDragOver"
          @node-context-menu="onNodeContextMenu"
          @edge-click="onEdgeClick"
          @selection-drag-start="onSelectionDragStart"
          @selection-drag="onSelectionDrag"
          @selection-drag-stop="onSelectionDragStop"
          @selection-context-menu="onSelectionContextMenu"
          @pane-click="onPaneClick"
          @pane-context-menu="onPaneContextMenu"
          @connect="onConnect"
          @edges-delete="onEdgesDelete"
          @node-click="onNodeClick"
          @update-node="updateNodeData"
          @visualize-debug="onVisualizeDebug"
          @emd-edge-selected="onEmdEdgeSelected"
        />

        <FlowContextMenu
          :visible="contextMenu.visible"
          :x="contextMenu.x"
          :y="contextMenu.y"
          @delete-nodes="deleteSelectedNodes"
          @duplicate-nodes="duplicateSelectedNodes"
          @clear-selection="clearSelection"
        />

        <PaneContextMenu
          :visible="paneContextMenu.visible"
          :x="paneContextMenu.x"
          :y="paneContextMenu.y"
          @fit-view="handlePaneFitView"
          @auto-layout="handleAutoLayout"
          @clear-canvas="handleClearCanvas"
          @clear-and-new="handleClearAndNew"
        />
      </div>
    </div>

    <!-- 回测结果面板 -->
    <div v-show="activeTab === 'backtest'" class="backtest-panel">
      <ReportView ref="reportViewRef"></ReportView>
    </div>

    <!-- 稳定性分析面板 -->
    <div v-show="activeTab === 'stability'" class="stability-panel-container">
      <StabilityPanel />
    </div>

    <PromptDialog ref="promptDialogRef" />
  </div>
</template>

<script setup>
import { ref, watch, nextTick, onMounted, onUnmounted, provide, computed, inject } from 'vue'
import ReportView from './report/ReportView.vue'
import InfoPanel from './strategy/InfoPanel.vue'
import StabilityPanel from './strategy/StabilityPanel.vue'
import FlowCanvas from './FlowCanvas.vue'
import FlowTabHeader from './FlowTabHeader.vue'
import FlowContextMenu from './FlowContextMenu.vue'
import PaneContextMenu from './PaneContextMenu.vue'
import PromptDialog from './PromptDialog.vue'
import DateRangeParam from './flow/params/DateRangeParam.vue'
import { message } from '@/tool'
import { usePortfolioStore } from '@/stores/portfolio'
import { useFlowState } from '@/components/strategy/composables/useFlowState'
import { useFlowOperations } from '@/components/strategy/composables/useFlowOperations'
import { useFlowSaveLoad } from '@/components/strategy/composables/useFlowSaveLoad'
import { useBacktest } from '@/components/strategy/composables/useBacktest'
import { useFlowLayout } from '@/components/strategy/composables/useFlowLayout'
import { convertLabelsToKeys, normalizeCodeParams } from '@/lib/nodes'

const emit = defineEmits(['load-version', 'emd-edge-selected', 'flow-nodes-updated'])

// 注入报表配置面板控制方法（从 App.vue）
const onShowReportConfig = inject('onShowReportConfig', () => {
  console.warn('[StrategyFactory] onShowReportConfig 未提供')
})
const onHideReportConfig = inject('onHideReportConfig', () => {
  console.warn('[StrategyFactory] onHideReportConfig 未提供')
})

// 初始化 portfolio store
const portfolioStore = usePortfolioStore()

// 初始化 composables
const state = useFlowState()
const {
  fitView, addNodes, addEdges, screenToFlowCoordinate, updateNode,
  getNodes, getEdges, removeNodes, removeEdges, getConnectedEdges,
  getSelectedNodes, getSelectedEdges, addSelectedNodes, addSelectedEdges,
  removeSelectedEdges, edgesSelectionActive, nodesSelectionActive,
  removeSelectedNodes, onNodesInitialized,
  selectedNodes, selectedEdges, currentStrategyId, currentVersionId,
  hasUnsavedChanges, nodeIdCounter, activeTab
} = state

// 自动布局（dagre 风格水平方向）
const flowLayout = useFlowLayout()

// 右键菜单状态
const contextMenu = ref({
  visible: false,
  x: 0,
  y: 0,
  targetNode: null
})

// 画布空白处右键菜单状态
const paneContextMenu = ref({
  visible: false,
  x: 0,
  y: 0
})

// 绑定到 state
state.contextMenu = contextMenu

// 初始化 operations
const operations = useFlowOperations(state)
const {
  selectNode, deselectNode, toggleNodeSelection,
  selectEdge, deselectEdge, toggleEdgeSelection,
  clearSelection, clearEdgeSelection,
  deleteSelectedNodes, deleteSelectedEdges, duplicateSelectedNodes,
  onNodeContextMenu, onNodeClick, onPaneClick, onEdgeClick,
  onSelectionContextMenu, onDrop, onDragOver, onPaneReady,
  updateNodeData, onConnect, setEdgeImfIndex, isValidConnection
} = operations

// 回测时间范围配置（根级别，不配置则使用数据文件全范围）
const backtestRange = ref(['2020-01-01', '2025-12-31'])

// 策略本金配置
const strategyCapital = ref(1000000)

// 滑点配置（顶部配置栏统一设置，映射到执行节点的固定滑点参数）
const strategySlippage = ref(0)

const SLIPPAGE_MIN = 0
const SLIPPAGE_MAX = 0.01

// 归一化滑点值：非法输入回落到 0，避免脏值写进策略脚本
const normalizeSlippage = (raw) => {
  const num = typeof raw === 'number' ? raw : parseFloat(raw)
  if (!Number.isFinite(num)) return 0
  return Math.min(Math.max(num, SLIPPAGE_MIN), SLIPPAGE_MAX)
}

// 把滑点写入执行节点参数（节点面板不再单独展示固定滑点）
const writeSlippageToNode = (node, value) => {
  if (node.data?.params?.slippage?.value !== value) {
    updateNodeData(node.id, 'slippage', value)
  }
  const param = getNodes.value.find(n => n.id === node.id)?.data?.params?.slippage
  if (!param) return
  Object.assign(param, {
    value,
    type: param.type || 'number',
    label: param.label || '固定滑点',
    min: param.min ?? SLIPPAGE_MIN,
    max: param.max ?? SLIPPAGE_MAX,
    step: param.step ?? 0.0001,
    visible: false,
  })
}

// 初始化 saveLoad（传入 strategyCapital / strategySlippage 供版本保存/加载使用）
const saveLoad = useFlowSaveLoad(state, operations, strategyCapital, strategySlippage)
const {
  saveFlow, saveAsNewVersion, createNewVersion,
  loadVersionFromHistory, validateFlow, ensureVersionId,
  historyStore, strategies, versions
} = saveLoad

// 注入父组件的 currentStrategyId（用于同步部署/启动/停止按钮状态）
const parentStrategyId = inject('currentStrategyId', null)

// 监听子组件 currentStrategyId 变化，同步到父组件
watch(currentStrategyId, (newId) => {
  if (parentStrategyId) {
    parentStrategyId.value = newId
  }
})

// 初始化 backtest（传入 backtestRange 引用和 strategyCapital 引用）
const backtest = useBacktest(state, saveLoad, backtestRange, strategyCapital)
const { runBacktest } = backtest

// Refs
const infoPanelRef = ref(null)
const flowCanvasRef = ref(null)
const reportViewRef = ref(null)
const promptDialogRef = ref(null)

const updateBacktestRange = (range) => {
  backtestRange.value = range
}

// 提供 selectedNodes/Edges 和 backtestRange 给子组件
provide('selectedNodes', selectedNodes)
provide('selectedEdges', selectedEdges)
provide('backtestRange', backtestRange)
provide('strategyCapital', strategyCapital)
provide('strategySlippage', strategySlippage)
provide('portfolioConfigs', computed(() => portfolioStore.portfolioConfigs))

// 顶部滑点 → 执行节点参数
watch(strategySlippage, (raw) => {
  const value = normalizeSlippage(raw)
  getNodes.value
    .filter(node => node.data?.nodeType === 'execution')
    .forEach(node => writeSlippageToNode(node, value))
})

// 执行节点参数 → 顶部滑点
// 新增的执行节点沿用顶部当前值；已存在的节点以参数值为准回填顶部
const knownNodeIds = new Set()
watch(getNodes, (nodes) => {
  nodes.forEach(node => {
    if (node.data?.nodeType !== 'execution') return
    const isNewNode = !knownNodeIds.has(node.id)
    knownNodeIds.add(node.id)

    if (isNewNode) {
      // 新增执行节点：沿用顶部配置栏当前滑点值
      writeSlippageToNode(node, normalizeSlippage(strategySlippage.value))
      return
    }

    // 节点内不再展示固定滑点（改由顶部配置栏统一设置）
    const param = node.data.params?.slippage
    if (param && param.visible !== false) {
      param.visible = false
    }
  })

  const execNode = nodes.find(n => n.data?.nodeType === 'execution' && n.data.params?.slippage)
  const value = execNode?.data.params.slippage.value
  if (typeof value === 'number' && Number.isFinite(value) && value !== strategySlippage.value) {
    strategySlippage.value = value
  }
}, { deep: true, immediate: true })

watch(getNodes, (newNodes) => {
  emit('flow-nodes-updated', newNodes)
}, { deep: true, immediate: true })

const onEmdEdgeSelected = (edge) => {
  emit('emd-edge-selected', edge)
}

// 监听 Vue Flow 的选中状态变化
watch(getSelectedNodes, (newSelectedNodes) => {
  selectedNodes.value = newSelectedNodes
}, { deep: true })

watch(getSelectedEdges, (newSelectedEdges) => {
  selectedEdges.value = newSelectedEdges
}, { deep: true })

// 监听节点和边变化，标记未保存
watch(() => getNodes.value, () => {
  hasUnsavedChanges.value = true
}, { deep: true, immediate: false })

watch(() => getEdges.value, () => {
  hasUnsavedChanges.value = true
}, { deep: true, immediate: false })

// 可视化调试：通知父组件切换视图
const onVisualizeDebug = (debugNodeId) => {
  // 收集当前流程图中所有 DebugNode
  const debugNodes = getNodes.value.filter(n => n.data?.nodeType === 'debug')

  console.log('[StrategyFactory] visualize-strategy 事件发出:', {
    debugNodeId,
    debugNodesCount: debugNodes.length,
    debugNodeIds: debugNodes.map(n => ({ id: n.id, label: n.data?.label })),
    strategyId: currentStrategyId.value,
  })

  // 发送事件到 App.vue
  window.dispatchEvent(new CustomEvent('visualize-strategy', {
    detail: {
      debugNodeId,
      debugNodes,
      nodes: JSON.parse(JSON.stringify(getNodes.value)),
      edges: JSON.parse(JSON.stringify(getEdges.value)),
      strategyId: currentStrategyId.value,
      versionId: currentVersionId.value,
    }
  }))
}

// 监听选项卡切换
watch(activeTab, async (newTab) => {
  if (newTab !== 'backtest') {
    onHideReportConfig()
  }

  if (newTab === 'backtest' && reportViewRef.value) {
    onShowReportConfig()

    await nextTick()
    await new Promise(resolve => setTimeout(resolve, 300))

    const quoteNode = getNodes.value.find(node => node.data.nodeType === 'input' || node.data.nodeType === 'quote')
    const executionNode = getNodes.value.find(node => node.data.nodeType === 'execution')
    if (quoteNode && executionNode) {
      const codes = quoteNode.data.params['code']?.value || quoteNode.data.params['代码']?.value
      const rangeDate = executionNode.data.params['range']?.value || executionNode.data.params['回测周期']?.value

      if (codes && rangeDate && rangeDate.length === 2) {
        const symbols = Array.isArray(codes) ? codes : codes.split(',').map(s => s.trim()).filter(s => s.length > 0)
        if (symbols.length > 0 && reportViewRef.value.updatePrice) {
          console.info(`[StrategyFactory] 更新价格图表：标的 ${symbols.join(', ')}, 默认加载 ${symbols[0]}, ${rangeDate[0]} - ${rangeDate[1]}`)
          // 设置所有标的到 select 选项
          if (reportViewRef.value.setSelectedSymbol) {
            reportViewRef.value.setSelectedSymbol(symbols)
          }
          // 只加载第一个标的的价格
          reportViewRef.value.updatePrice(symbols[0], rangeDate[0], rangeDate[1])
        }
      }
    }
  }
})

// 键盘事件
const onKeyDown = (event) => {
  // Ctrl+S / Cmd+S: 保存
  if ((event.ctrlKey || event.metaKey) && event.key === 's' && !event.shiftKey) {
    event.preventDefault()
    handleSaveFlow()
    return
  }
  
  // Ctrl+Shift+S / Cmd+Shift+S: 另存为
  if ((event.ctrlKey || event.metaKey) && event.key === 's' && event.shiftKey) {
    event.preventDefault()
    handleSaveAsNewVersion()
    return
  }
  
  // Delete/Backspace: 删除选中节点或边
  if ((event.key === 'Delete' || event.key === 'Backspace') &&
      (selectedNodes.value.length > 0 || selectedEdges.value.length > 0)) {
    event.preventDefault()
    if (selectedNodes.value.length > 0) {
      deleteSelectedNodes()
    } else if (selectedEdges.value.length > 0) {
      deleteSelectedEdges()
    }
  }
}

// 关闭右键菜单
const closeContextMenu = () => {
  contextMenu.value.visible = false
  paneContextMenu.value.visible = false
}

// 画布空白处右键菜单 - 显示菜单
const onPaneContextMenu = (event) => {
  const native = event?.event
  paneContextMenu.value.x = native?.clientX ?? event?.clientX ?? 0
  paneContextMenu.value.y = native?.clientY ?? event?.clientY ?? 0
  paneContextMenu.value.visible = true
  contextMenu.value.visible = false
}

// 适配视图（鸟瞰图点击后的回退入口）
const handlePaneFitView = () => {
  paneContextMenu.value.visible = false
  flowCanvasRef.value?.fitView?.({ padding: 0.1, duration: 300 })
}

// 水平展开布局（dagre 风格：拓扑分层 + 层内排序 + X/Y 坐标分配）
const handleAutoLayout = () => {
  paneContextMenu.value.visible = false
  const nodes = getNodes.value
  const edges = getEdges.value
  if (nodes.length === 0) {
    message.info('画布为空，无需布局')
    return
  }
  const { positions } = flowLayout.layout(nodes, edges)
  if (!positions || positions.size === 0) return

  // 应用新位置到每个节点
  for (const [id, pos] of positions) {
    updateNode(id, { position: pos })
  }

  // 等 Vue Flow 应用完位置再 fitView（确保 fitView 拿到最新尺寸）
  nextTick(() => {
    flowCanvasRef.value?.fitView?.({
      padding: 0.15,
      duration: 400,
      minZoom: 0.25
    })
  })

  message.success('布局已应用')
}

// 清空画布（仅清空，不弹新建）
const handleClearCanvas = async () => {
  paneContextMenu.value.visible = false
  const nodeCount = getNodes.value.length
  if (nodeCount === 0) {
    message.info('画布已为空')
    return
  }
  const ok = await promptDialogRef.value?.confirm({
    title: '清空画布',
    message: `当前画布有 ${nodeCount} 个节点，确定清空吗？未保存的更改将丢失。`
  })
  if (!ok) return
  emit('emd-edge-selected', null)
  removeNodes(getNodes.value.map(n => n.id))
  removeEdges(getEdges.value.map(e => e.id))
  currentStrategyId.value = null
  currentVersionId.value = null
  hasUnsavedChanges.value = false
  message.success('画布已清空')
}

// 清空并新建策略：先弹确认框，再调用 saveFlow 走"新建策略"流程
const handleClearAndNew = async () => {
  paneContextMenu.value.visible = false
  const nodeCount = getNodes.value.length
  if (nodeCount > 0) {
    const ok = await promptDialogRef.value?.confirm({
      title: '清空并新建策略',
      message: `当前画布有 ${nodeCount} 个节点，新建策略将清空当前画布，未保存的更改将丢失。是否继续？`
    })
    if (!ok) return
  }
  emit('emd-edge-selected', null)
  removeNodes(getNodes.value.map(n => n.id))
  removeEdges(getEdges.value.map(e => e.id))
  currentStrategyId.value = null
  currentVersionId.value = null
  hasUnsavedChanges.value = false
  // 走 saveFlow：画布为空 → 弹命名对话框 → 新建策略并保存为版本
  await handleSaveFlow()
}

// 事件处理包装函数
const handleSaveFlow = () => saveFlow(promptDialogRef.value, infoPanelRef.value?.addInfoMessage)
const handleSaveAsNewVersion = () => saveAsNewVersion(promptDialogRef.value, infoPanelRef.value?.addInfoMessage)

const onSelectionDragStart = () => {}
const onSelectionDrag = () => {}
const onSelectionDragStop = () => {}

const onEdgesDelete = (deletedEdges) => {
  // 调用 useFlowOperations 中的 deleteSelectedEdges 来处理 EMD 参数更新
  deleteSelectedEdges(deletedEdges)
}

// 生命周期
onMounted(async () => {
  await historyStore.initialize()
  document.addEventListener('click', closeContextMenu)
  document.addEventListener('keydown', onKeyDown)
  console.log('[StrategyFactory] onMounted: 注册 SSE handlers')
})

onUnmounted(() => {
  document.removeEventListener('click', closeContextMenu)
  document.removeEventListener('keydown', onKeyDown)
  emit('emd-edge-selected', null)
  emit('flow-nodes-updated', [])
  console.log('[StrategyFactory] onUnmounted: 移除 SSE handlers')
})

// 包装 runBacktest 和 loadVersionFromHistory
const handleRunBacktest = async () => {
  return runBacktest(reportViewRef, infoPanelRef.value?.addInfoMessage, message, historyStore)
}

const handleLoadVersionFromHistory = async (version) => {
  emit('emd-edge-selected', null)
  return loadVersionFromHistory(version, message, reportViewRef)
}

/**
 * 如果当前画布显示的正是被删除的策略，则清空
 */
const clearCanvasIfStrategyMatches = (strategyId) => {
  if (currentStrategyId.value === strategyId) {
    console.info(`[StrategyFactory] 策略 ${strategyId} 已删除，清空画布`)
    emit('emd-edge-selected', null)
    removeNodes(getNodes.value.map(n => n.id))
    removeEdges(getEdges.value.map(e => e.id))
    currentStrategyId.value = null
    currentVersionId.value = null
  }
}

/**
 * 如果当前画布显示的正是被删除的版本，则清空
 */
const clearCanvasIfVersionMatches = (versionId) => {
  if (currentVersionId.value === versionId) {
    console.info(`[StrategyFactory] 版本 ${versionId} 已删除，清空画布`)
    emit('emd-edge-selected', null)
    removeNodes(getNodes.value.map(n => n.id))
    removeEdges(getEdges.value.map(e => e.id))
    currentStrategyId.value = null
    currentVersionId.value = null
  }
}

/**
 * 获取当前策略图数据（用于部署到服务端）
 * 返回 JSON 对象（非字符串），供 axios 自动序列化
 */
const getStrategyGraph = () => {
  // 获取策略名称
  const strategy = currentStrategyId.value
    ? strategies.value.find(s => s.id === currentStrategyId.value)
    : null
  const strategyName = strategy?.name || ''

  if (!strategyName) {
    console.warn('[StrategyFactory] 未找到策略名称，无法获取图数据')
    return null
  }

  // 构建图数据（与 runBacktest 中的结构一致）
  // strategy.script 是从远程下载时保留的顶层附加字段（margin / shadow 等），
  // 铺在底层让部署时原样回传服务端
  const curGraph = {
    ...(strategy?.script || {}),
    version: 1,
    id: `strategy_${currentStrategyId.value}`,
    name: strategyName,
    description: strategy?.script?.description || '用户自定义策略',
    nodes: getNodes.value,
    edges: getEdges.value
  }

  const capital = strategyCapital.value || strategy?.script?.capital
  if (capital !== undefined) {
    curGraph.capital = capital
  }
  const backtest = backtestRange.value
    ? { start: backtestRange.value[0], end: backtestRange.value[1] }
    : strategy?.script?.backtest
  if (backtest !== undefined) {
    curGraph.backtest = backtest
  }

  // 先序列化为 JSON 字符串，转换中文键名为英文键名，确保 code 为数组，再解析回对象
  const graphJson = JSON.stringify(curGraph)
  const convertedJson = convertLabelsToKeys(graphJson)
  const normalizedJson = normalizeCodeParams(convertedJson)
  return JSON.parse(normalizedJson)
}

// 稳定性扫描以当前画布为基准：必须在本函数声明之后 provide，
// 否则 provide 执行时 getStrategyGraph 还在 TDZ
provide('getStrategyGraph', getStrategyGraph)

// 对外暴露
defineExpose({
  runBacktest: handleRunBacktest,
  loadVersionFromHistory: handleLoadVersionFromHistory,
  clearCanvasIfStrategyMatches,
  clearCanvasIfVersionMatches,
  getStrategyGraph,
  setEdgeImfIndex,
  onVisualizeDebug,
})
</script>

<style scoped>
/* 回测配置栏 */
.backtest-config-bar {
  display: flex;
  align-items: center;
  gap: 12px;
  padding: 8px 16px;
  background: var(--panel-bg);
  border-bottom: 1px solid var(--border-color);
  min-height: 44px;
}

.backtest-config-bar .config-label {
  font-size: 13px;
  color: var(--text-secondary);
  white-space: nowrap;
  margin: 0;
}

.backtest-config-bar .capital-input-wrapper {
  display: inline-flex;
  align-items: center;
  border: 1px solid var(--border-color);
  border-radius: 4px;
  background: var(--input-bg);
  transition: border-color 0.2s;
}

.backtest-config-bar .slippage-input-wrapper {
  display: inline-flex;
  align-items: center;
  border: 1px solid var(--border-color);
  border-radius: 4px;
  background: var(--input-bg);
  transition: border-color 0.2s;
  flex-shrink: 0;
}

.backtest-config-bar .slippage-input-wrapper:focus-within {
  border-color: var(--primary);
}

.backtest-config-bar .slippage-input {
  width: 88px;
  padding: 4px 8px;
  font-size: 13px;
  border: none;
  background: transparent;
  color: var(--text-primary);
  outline: none;
  border-radius: 0;
}

.backtest-config-bar .capital-input-wrapper:focus-within {
  border-color: var(--primary);
}

.backtest-config-bar .capital-prefix {
  padding: 0 6px 0 8px;
  font-size: 13px;
  color: var(--text-secondary, #8899aa);
  user-select: none;
  line-height: 1;
}

.backtest-config-bar .capital-input {
  width: 110px;
  padding: 4px 8px 4px 0;
  font-size: 13px;
  border: none;
  background: transparent;
  color: var(--text-primary);
  outline: none;
  border-radius: 0;
}

.main-container {
  height: 100%;
  display: flex;
  flex-direction: column;
  background-color: var(--dark-bg);
}

/* 流程图面板 */
.flow-panel {
  flex: 1;
  display: flex;
  background-color: var(--dark-bg);
  border-radius: 10px;
  border: 1px solid var(--border);
  overflow: hidden;
  box-shadow: 0 4px 12px rgba(0, 0, 0, 0.15);
}

/* 添加包装容器样式 */
.flow-container-wrapper {
  position: relative;
  width: 100%;
  height: 100%;
  flex: 1;
}

/* 回测结果面板 */
.backtest-panel {
  flex: 1;
  display: flex;
  flex-direction: column;
  width: 100%;
  min-height: 0;
}

/* 稳定性分析面板 */
.stability-panel-container {
  flex: 1;
  display: flex;
  flex-direction: column;
  width: 100%;
  min-height: 0;
}

/* 响应式布局 */
@media (max-width: 1200px) {
  .metrics-grid {
    grid-template-columns: repeat(2, 1fr);
  }
}

@media (max-width: 768px) {
  .tabs {
    padding: 0 10px;
  }

  .tab-button {
    padding: 10px 16px;
    font-size: 14px;
  }
}
</style>
