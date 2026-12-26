<script setup lang="ts">
import { ref, computed, watch } from 'vue'
import axios from 'axios'
import sseService from '@/ts/SSEService'
import PromptDialog from '../PromptDialog.vue'
import SymbolCode from '../SymbolCode.vue'
import DataTablePager from './DataTablePager.vue'
import CollapsibleSection from './CollapsibleSection.vue'
import { symbolMatches } from '@/lib/symbol'
import { useIsLoggedIn } from './composables/useSession'

const props = defineProps<{ active?: boolean }>()

const isLoggedIn = useIsLoggedIn()
const promptDialogRef = ref<{ confirm: (opts: { title: string; message: string }) => Promise<boolean> } | null>(null)

// 概览
const marginRows = ref(0)
const marginSymbolCount = ref(0)
const marginStartDate = ref('')
const marginLatestDate = ref('')

// 标级列表
const symbolList = ref<any[]>([])
const selectedSymbols = ref(new Set<string>())
const selectedDetailKey = ref<string | null>(null)

// 下载
const marginDownloadDate = ref('')
const marginDownloadExpanded = ref(true)
const marginDownloading = ref(false)
const marginDeleting = ref(false)

// 筛选与排序
const symbolFilter = ref('')
const sortKey = ref<'symbol' | 'start_date' | 'end_date' | 'count'>('symbol')
const sortOrder = ref<'asc' | 'desc'>('asc')

// 分页
const marginPage = ref(1)
const marginPageSize = ref(20)

const marginStatus = ref('')
const marginLoading = ref(false)
const marginLoaded = ref(false)

// ── 加载 ──

const loadMarginData = async () => {
    if (!isLoggedIn.value) return
    marginLoading.value = true
    marginStatus.value = ''
    const server = localStorage.getItem('remote')
    const token = localStorage.getItem('token')
    try {
        const resp = await axios.get(`https://${server}/v0/margin`, {
            params: { mode: 'symbols' },
            headers: { 'Authorization': token || '' }
        })
        const data = resp.data
        marginRows.value = Number(data.rows) || 0
        marginSymbolCount.value = Number(data.symbols) || 0
        marginStartDate.value = data.start_date || ''
        marginLatestDate.value = data.latest_date || ''
        symbolList.value = data.symbol_list || []
        marginPage.value = 1
        selectedSymbols.value = new Set()
        marginStatus.value = symbolList.value.length > 0
            ? `共 ${marginSymbolCount.value} 个标的 / ${marginRows.value} 条明细`
            : ''
    } catch (err: any) {
        marginStatus.value = `查询失败: ${err.response?.data?.message || err.message}`
    } finally {
        marginLoading.value = false
        marginLoaded.value = true
    }
}

// 切换到两融 tab 时自动加载
watch(() => props.active, (active) => {
    if (active && !marginLoaded.value && isLoggedIn.value) {
        loadMarginData()
    }
})

// ── 筛选与排序 ──

const filteredSymbols = computed(() => {
    const q = symbolFilter.value.trim()
    const list = q
        ? symbolList.value.filter((s: any) => symbolMatches(s.symbol, q))
        : symbolList.value
    const key = sortKey.value
    const dir = sortOrder.value === 'asc' ? 1 : -1
    return [...list].sort((a: any, b: any) => {
        const av = a[key]
        const bv = b[key]
        if (av === bv) return 0
        if (av == null) return 1
        if (bv == null) return -1
        if (typeof av === 'number' && typeof bv === 'number') return (av - bv) * dir
        return String(av).localeCompare(String(bv)) * dir
    })
})

const handleSort = (key: typeof sortKey.value) => {
    if (sortKey.value === key) {
        sortOrder.value = sortOrder.value === 'asc' ? 'desc' : 'asc'
    } else {
        sortKey.value = key
        sortOrder.value = 'asc'
    }
    marginPage.value = 1
}

// ── 分页 ──

const pagedSymbols = computed(() => {
    const start = (marginPage.value - 1) * marginPageSize.value
    return filteredSymbols.value.slice(start, start + marginPageSize.value)
})

// ── 下载 ──

const onMarginDownloadDone = (msg: any) => {
    const d = msg.data
    if (d.status !== 'completed' && d.status !== 'failed' && d.status !== 'aborted') return
    sseService.off('margin_download', onMarginDownloadDone)
    marginDownloading.value = false
    loadMarginData()
    if (d.status === 'completed') {
        marginStatus.value = `下载完成：导入 ${Number(d.rows) || 0} 行`
    } else {
        marginStatus.value = `下载失败: ${d.error || d.reason || '未知错误'}`
    }
}

const onDownloadMargin = async () => {
    if (marginDownloading.value) return
    marginDownloading.value = true
    marginStatus.value = '已提交两融明细下载，后台执行中（通常 1~3 分钟）...'
    const server = localStorage.getItem('remote')
    const token = localStorage.getItem('token')

    sseService.on('margin_download', onMarginDownloadDone)

    try {
        const body: any = {}
        if (marginDownloadDate.value) body.date = marginDownloadDate.value
        await axios.post(`https://${server}/v0/margin`, body, {
            headers: { 'Authorization': token || '' }
        })
    } catch (err: any) {
        sseService.off('margin_download', onMarginDownloadDone)
        marginDownloading.value = false
        marginStatus.value = `启动失败: ${err.response?.data?.message || err.message}`
    }
}

// ── 删除 ──

const onDeleteMarginSymbols = async (symbols: string[]) => {
    if (symbols.length === 0) return
    const confirmed = await promptDialogRef.value?.confirm({
        title: '确认删除',
        message: `确定要删除 ${symbols.length} 个标的的全部两融数据吗？此操作不可恢复！`
    })
    if (!confirmed) return
    marginDeleting.value = true
    const server = localStorage.getItem('remote')
    const token = localStorage.getItem('token')
    try {
        for (const symbol of symbols) {
            await axios.delete(`https://${server}/v0/margin`, {
                params: { symbol },
                headers: { 'Authorization': token || '' }
            })
        }
        await loadMarginData()
        marginStatus.value = `已删除 ${symbols.length} 个标的的两融数据`
    } catch (err: any) {
        marginStatus.value = `删除失败: ${err.response?.data?.message || err.message}`
    } finally {
        marginDeleting.value = false
    }
}

const onDeleteAllMargin = async () => {
    const confirmed = await promptDialogRef.value?.confirm({
        title: '确认删除',
        message: '确定要清空所有两融数据吗？此操作不可恢复！'
    })
    if (!confirmed) return
    marginDeleting.value = true
    const server = localStorage.getItem('remote')
    const token = localStorage.getItem('token')
    try {
        await axios.delete(`https://${server}/v0/margin`, {
            params: { all: '1' },
            headers: { 'Authorization': token || '' }
        })
        await loadMarginData()
        marginStatus.value = '所有两融数据已清空'
    } catch (err: any) {
        marginStatus.value = `删除失败: ${err.response?.data?.message || err.message}`
    } finally {
        marginDeleting.value = false
    }
}

// ── 勾选 ──

const isSelected = (symbol: string) => selectedSymbols.value.has(symbol)
const toggleSelect = (symbol: string) => {
    const next = new Set(selectedSymbols.value)
    if (next.has(symbol)) next.delete(symbol)
    else next.add(symbol)
    selectedSymbols.value = next
}
const isAllSelected = computed(() =>
    filteredSymbols.value.length > 0 &&
    filteredSymbols.value.every((s: any) => selectedSymbols.value.has(s.symbol)))
const toggleSelectAll = () => {
    if (isAllSelected.value) {
        selectedSymbols.value = new Set()
    } else {
        selectedSymbols.value = new Set(filteredSymbols.value.map((s: any) => s.symbol))
    }
}

// ── 行点击：打开右侧详情面板的两融明细 ──

const onSymbolRowClick = (item: any) => {
    selectedDetailKey.value = item.symbol
    window.dispatchEvent(new CustomEvent('datacenter-symbol-selected', {
        detail: { symbol: item.symbol, freq: '1d', tab: 'margin' }
    }))
}
</script>

<template>
    <div class="tab-content">
        <div class="section-title">
            <i class="fas fa-money-bill-transfer"></i> 两融数据管理
        </div>

        <!-- 总览 -->
        <div class="margin-overview">
            <div class="margin-card">
                <div class="margin-card-label">标的数</div>
                <div class="margin-card-value">{{ marginSymbolCount.toLocaleString() }}</div>
                <div class="margin-card-hint">两融标的池，非全市场</div>
            </div>
            <div class="margin-card">
                <div class="margin-card-label">明细条数</div>
                <div class="margin-card-value">{{ marginRows.toLocaleString() }}</div>
                <div class="margin-card-hint">标的 × 交易日</div>
            </div>
            <div class="margin-card">
                <div class="margin-card-label">起始日期</div>
                <div class="margin-card-value">{{ marginStartDate || '—' }}</div>
                <div class="margin-card-hint">最早一条明细的交易日</div>
            </div>
            <div class="margin-card">
                <div class="margin-card-label">最新日期</div>
                <div class="margin-card-value">{{ marginLatestDate || '—' }}</div>
                <div class="margin-card-hint">最新一条明细的交易日</div>
            </div>
        </div>

        <!-- 下载区 -->
        <CollapsibleSection v-model:expanded="marginDownloadExpanded" title="数据下载" icon="fas fa-download">
            <div class="download-card">
                <div class="card-title"><i class="fas fa-money-bill-transfer"></i> 下载两融明细</div>
                <div class="input-row">
                    <div class="input-group">
                        <label>交易日（留空取最近已收盘交易日）</label>
                        <input type="date" v-model="marginDownloadDate" />
                    </div>
                </div>
                <div class="button-row">
                    <button class="btn btn-primary" @click="onDownloadMargin" :disabled="marginDownloading || !isLoggedIn">
                        <i class="fas fa-download"></i>
                        {{ marginDownloading ? '下载中...' : '下载数据' }}
                    </button>
                </div>
                <span class="field-hint">抓取沪深两市融资融券明细，通常耗时 1~3 分钟，后台执行。日终由服务端自动刷新。</span>
            </div>
        </CollapsibleSection>

        <!-- 数据管理区 -->
        <div class="manage-section">
            <div class="section-title">
                <i class="fas fa-database"></i> 已导入的两融数据
            </div>

            <!-- 筛选行 -->
            <div class="symbol-search-row">
                <div class="search-item">
                    <span class="search-label">标的代码</span>
                    <input type="text" placeholder="如 600000.SH（留空显示全部）" v-model="symbolFilter" @input="marginPage = 1">
                </div>
                <span class="filter-hint">两融标的池约 3500 只</span>
            </div>

            <!-- 数据表格 -->
            <div v-if="filteredSymbols.length > 0" class="quote-data-table">
                <div class="table-scroll">
                    <table class="data-table">
                        <thead class="sticky-header">
                            <tr>
                                <th class="col-checkbox">
                                    <input type="checkbox" :checked="isAllSelected" @change="toggleSelectAll">
                                </th>
                                <th class="sortable" @click="handleSort('symbol')">
                                    标的代码
                                    <span class="sort-icon" v-if="sortKey === 'symbol'">{{ sortOrder === 'asc' ? '↑' : '↓' }}</span>
                                </th>
                                <th class="sortable" @click="handleSort('start_date')">
                                    起始日期
                                    <span class="sort-icon" v-if="sortKey === 'start_date'">{{ sortOrder === 'asc' ? '↑' : '↓' }}</span>
                                </th>
                                <th class="sortable" @click="handleSort('end_date')">
                                    最新日期
                                    <span class="sort-icon" v-if="sortKey === 'end_date'">{{ sortOrder === 'asc' ? '↑' : '↓' }}</span>
                                </th>
                                <th class="sortable" @click="handleSort('count')">
                                    数据条数
                                    <span class="sort-icon" v-if="sortKey === 'count'">{{ sortOrder === 'asc' ? '↑' : '↓' }}</span>
                                </th>
                                <th>操作</th>
                            </tr>
                        </thead>
                        <tbody>
                            <tr v-for="item in pagedSymbols" :key="item.symbol"
                                :class="{ 'row-selected': selectedDetailKey === item.symbol }">
                                <td class="col-checkbox">
                                    <input type="checkbox" :checked="isSelected(item.symbol)" @change="toggleSelect(item.symbol)">
                                </td>
                                <td class="symbol-code clickable" @click="onSymbolRowClick(item)" :title="`点击查看 ${item.symbol} 的两融明细`">
                                    <SymbolCode :symbol="item.symbol" />
                                </td>
                                <td class="time-range">{{ item.start_date || '-' }}</td>
                                <td class="time-range">{{ item.end_date || '-' }}</td>
                                <td class="symbol-count">{{ Number(item.count || 0).toLocaleString() }}</td>
                                <td class="actions">
                                    <button class="btn-danger btn-xs" @click="onDeleteMarginSymbols([item.symbol])" :disabled="marginDeleting">
                                        <i class="fas fa-trash"></i> 删除
                                    </button>
                                </td>
                            </tr>
                        </tbody>
                    </table>
                </div>

                <!-- 分页 + 操作栏 -->
                <div class="pagination">
                    <div class="pagination-left">
                        <button class="btn-warning btn-sm" @click="onDeleteMarginSymbols(Array.from(selectedSymbols))"
                                :disabled="marginDeleting || selectedSymbols.size === 0">
                            <i class="fas fa-trash"></i>
                            批量删除 ({{ selectedSymbols.size }})
                        </button>
                        <button class="btn-danger btn-sm" @click="onDeleteAllMargin" :disabled="marginDeleting">
                            <i class="fas fa-trash"></i> 清空所有
                        </button>
                    </div>
                    <DataTablePager
                        v-model:page="marginPage"
                        v-model:page-size="marginPageSize"
                        :total="filteredSymbols.length"
                        :total-all="symbolList.length"
                        :loading="marginLoading"
                        show-refresh
                        @refresh="loadMarginData"
                    />
                </div>
            </div>

            <div v-if="marginLoading" class="loading-text">
                <i class="fas fa-spinner fa-spin"></i> 加载中...
            </div>
            <div v-else-if="symbolList.length === 0 && marginLoaded" class="empty-text">
                <i class="fas fa-info-circle"></i> 暂无两融数据，请先下载
            </div>
            <div v-else-if="filteredSymbols.length === 0 && symbolList.length > 0" class="empty-text">
                <i class="fas fa-search"></i> 无匹配的标的，请调整筛选条件
            </div>

            <div v-if="marginStatus" class="status-text" :class="{ 'status-error': marginStatus.includes('失败') }">
                {{ marginStatus }}
            </div>
        </div>

        <PromptDialog ref="promptDialogRef" />
    </div>
</template>

<style scoped>
@import './datacenter.scss';
</style>
