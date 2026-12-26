<script setup lang="ts">
withDefaults(defineProps<{
  title: string
  icon?: string
  expanded?: boolean
}>(), {
  icon: '',
  expanded: true,
})

const emit = defineEmits<{
  (e: 'update:expanded', v: boolean): void
}>()
</script>

<template>
    <div class="download-section">
        <div class="section-header" @click="emit('update:expanded', !expanded)">
            <div class="section-title">
                <i :class="icon"></i> {{ title }}
            </div>
            <i class="fas chevron-icon" :class="expanded ? 'fa-chevron-up' : 'fa-chevron-down'"></i>
        </div>
        <div v-show="expanded" class="download-body">
            <slot />
        </div>
    </div>
</template>

<style scoped>
@import './datacenter.scss';
</style>
