<script setup lang="ts">
import ConfigFieldRenderer from '@/ConfigFieldRenderer.vue';
import { useConfigStore } from '@/stores/config';

const store = useConfigStore();
const config = store.config;
</script>

<template>
  <div id="intel-quicksync-encoder" class="config-page">
    <header class="section-header">
      <h3 class="text-sm font-medium">{{ $t('config.qsv_section_title') }}</h3>
    </header>

    <ConfigFieldRenderer setting-key="qsv_preset" v-model="config.qsv_preset" class="mb-4" />

    <ConfigFieldRenderer setting-key="qsv_coder" v-model="config.qsv_coder" class="mb-4" />

    <ConfigFieldRenderer setting-key="qsv_slow_hevc" v-model="config.qsv_slow_hevc" class="mb-4" />

    <ConfigFieldRenderer
      setting-key="qsv_rate_control"
      v-model="config.qsv_rate_control"
      class="mb-4"
    />

    <ConfigFieldRenderer
      setting-key="qsv_qvbr_quality"
      v-model="config.qsv_qvbr_quality"
      kind="number"
      class="mb-4"
    />

    <ConfigFieldRenderer
      setting-key="qsv_lookahead_depth"
      v-model="config.qsv_lookahead_depth"
      kind="number"
      class="mb-4"
    />

    <ConfigFieldRenderer
      setting-key="qsv_ltr_frames"
      v-model="config.qsv_ltr_frames"
      kind="number"
      class="mb-4"
    />

    <ConfigFieldRenderer
      setting-key="qsv_async_depth"
      v-model="config.qsv_async_depth"
      kind="number"
      class="mb-4"
    />

    <ConfigFieldRenderer
      setting-key="qsv_max_frame_size_mode"
      v-model="config.qsv_max_frame_size_mode"
      kind="number"
      class="mb-4"
    />

    <ConfigFieldRenderer
      setting-key="qsv_win_brc"
      v-model="config.qsv_win_brc"
      kind="number"
      class="mb-0"
    />
  </div>
</template>

<style scoped>
.section-header {
  @apply mb-4;
}
</style>
