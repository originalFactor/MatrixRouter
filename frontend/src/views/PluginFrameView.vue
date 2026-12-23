<script setup>
import { computed } from "vue";
import { pluginIdFromPath, PLUGIN_NAVS } from "../store.js";

const pluginId = computed(() => pluginIdFromPath());
const entry = computed(() => `/plugins/${encodeURIComponent(pluginId.value)}/index.html`);
const nav = computed(() =>
  PLUGIN_NAVS.find((f) => f.plugin_id === pluginId.value),
);
</script>

<template>
  <div class="flex h-full min-h-[70vh] flex-col gap-3">
    <div class="flex items-center justify-between">
      <h2 class="text-base font-semibold">{{ nav?.navLabel || pluginId }}</h2>
      <span class="font-mono text-xs text-muted-foreground">{{ entry }}</span>
    </div>
    <iframe
      :src="entry"
      :title="nav?.navLabel || pluginId"
      sandbox="allow-scripts allow-forms allow-same-origin"
      class="h-[75vh] w-full rounded-lg border bg-background"
    ></iframe>
  </div>
</template>
