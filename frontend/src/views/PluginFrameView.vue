<script setup lang="ts">
import { computed, onMounted, onUnmounted, ref } from "vue";
import { pluginIdFromPath, PLUGIN_NAVS } from "../store";

const pluginId = computed(() => pluginIdFromPath());
const entry = computed(() => `/plugins/${encodeURIComponent(pluginId.value)}/index.html`);
const frame = ref<HTMLIFrameElement>();

function allowedPluginRequest(url: unknown): url is string {
  if (typeof url !== "string" || !url.startsWith("/")) return false;
  return url.startsWith("/p-telegram/api/") ||
    url === "/api/plugins/telegram/config" ||
    url === "/api/plugins/telegram/config/status";
}

async function handlePluginMessage(event: MessageEvent): Promise<void> {
  if (pluginId.value !== "telegram" ||
      (event.source !== frame.value?.contentWindow && event.origin !== "null")) return;
  const message = event.data;
  if (!message || message.type !== "mr-plugin-fetch" || typeof message.id !== "string" ||
      !allowedPluginRequest(message.url)) return;
  try {
    const response = await fetch(message.url, {
      method: typeof message.method === "string" ? message.method : "GET",
      headers: message.headers && typeof message.headers === "object" ? message.headers : {},
      body: typeof message.body === "string" && message.body ? message.body : undefined,
      credentials: "same-origin",
    });
    const body = await response.text();
    (event.source as WindowProxy).postMessage({
      type: "mr-plugin-fetch-result", id: message.id, status: response.status, body,
    }, "*");
  } catch {
    (event.source as WindowProxy).postMessage({
      type: "mr-plugin-fetch-result", id: message.id, status: 502,
      body: JSON.stringify({ error: { code: "host_request_failed", message: "Host request failed" } }),
    }, "*");
  }
}

onMounted(() => window.addEventListener("message", handlePluginMessage));
onUnmounted(() => window.removeEventListener("message", handlePluginMessage));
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
      ref="frame"
      :src="entry"
      :title="nav?.navLabel || pluginId"
      sandbox="allow-scripts allow-forms"
      class="h-[75vh] w-full rounded-lg border bg-background"
    ></iframe>
  </div>
</template>
