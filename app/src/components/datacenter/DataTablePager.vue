<script setup lang="ts">
import { ref, computed, watch } from 'vue'

const props = withDefaults(defineProps<{
  page: number
  pageSize: number
  total: number
  totalAll?: number
  loading?: boolean
  unit?: string
  showRefresh?: boolean
  showFirstLast?: boolean
  showPageSize?: boolean
  showJump?: boolean
}>(), {
  totalAll: undefined,
  loading: false,
  unit: '条',
  showRefresh: false,
  showFirstLast: true,
  showPageSize: true,
  showJump: true,
})

const emit = defineEmits<{
  (e: 'update:page', v: number): void
  (e: 'update:pageSize', v: number): void
  (e: 'refresh'): void
}>()

const totalPages = computed(() => Math.max(1, Math.ceil(props.total / props.pageSize)))

const jumpPage = ref(props.page)
watch(() => props.page, (v) => { jumpPage.value = v })

const go = (p: number) => {
    const target = Math.max(1, Math.min(p, totalPages.value))
    jumpPage.value = target
    emit('update:page', target)
}

const onPageSizeChange = (e: Event) => {
    emit('update:pageSize', Number((e.target as HTMLSelectElement).value))
    emit('update:page', 1)
}

const onJump = () => {
    go(jumpPage.value || 1)
}
</script>

<template>
    <div class="pagination-center">
        <button v-if="showRefresh" class="page-btn" @click="emit('refresh')" :disabled="loading" title="刷新数据">
            <i class="fas fa-sync-alt" :class="{ 'fa-spin': loading }"></i>
        </button>
        <button v-if="showFirstLast" class="page-btn" :disabled="page === 1" @click="go(1)" title="首页">
            <i class="fas fa-angle-double-left"></i>
        </button>
        <button class="page-btn" :disabled="page === 1" @click="go(page - 1)" title="上一页">
            <i class="fas fa-angle-left"></i>
        </button>
        <span class="page-info">
            第 {{ page }} / {{ totalPages }} 页（共 {{ total }}{{ unit }}{{ totalAll != null ? `，总计 ${totalAll} ${unit}` : '' }}）
        </span>
        <button class="page-btn" :disabled="page === totalPages" @click="go(page + 1)" title="下一页">
            <i class="fas fa-angle-right"></i>
        </button>
        <button v-if="showFirstLast" class="page-btn" :disabled="page === totalPages" @click="go(totalPages)" title="末页">
            <i class="fas fa-angle-double-right"></i>
        </button>
        <select v-if="showPageSize" class="page-size-select" :value="pageSize" @change="onPageSizeChange">
            <option :value="10">10 条/页</option>
            <option :value="20">20 条/页</option>
            <option :value="50">50 条/页</option>
            <option :value="100">100 条/页</option>
        </select>
        <span v-if="showJump" class="page-jump">
            跳至 <input type="number" class="page-jump-input" min="1" :max="totalPages"
                        v-model.number="jumpPage" @keyup.enter="onJump"> 页
        </span>
    </div>
</template>

<style scoped>
@import './datacenter.scss';
</style>
