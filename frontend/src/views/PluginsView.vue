<script setup>
import { onMounted, ref } from "vue";
import { api, fmtTime, statusClass } from "../api.js";
import { enumLabel, t } from "../i18n.js";
import { toast } from "../store.js";

const plugins = ref([]);
const loading = ref(false);

async function load() {
  loading.value = true;
  try {
    const res = await api("/admin/api/plugins");
    plugins.value = res.plugins || [];
  } catch (e) {
    toast(e.message, "error");
  } finally {
    loading.value = false;
  }
}

onMounted(load);
</script>

<template>
  <div class="grid">
    <div class="card">
      <div class="card-head">
        <div>
          <h2>{{ t("plugins.title") }}</h2>
          <div class="card-sub">{{ t("plugins.subtitle") }}</div>
        </div>
        <button class="btn small" :disabled="loading" @click="load">{{ t("common.refresh") }}</button>
      </div>
      <div class="table-wrap">
        <table>
          <thead>
            <tr>
              <th>{{ t("plugins.plugin") }}</th>
              <th>{{ t("common.status") }}</th>
              <th>{{ t("plugins.failPolicy") }}</th>
              <th>{{ t("plugins.requestedCaps") }}</th>
              <th>{{ t("plugins.grantedCaps") }}</th>
              <th class="num">{{ t("plugins.hookCalls") }}</th>
              <th class="num">{{ t("plugins.errors") }}</th>
              <th class="num">{{ t("plugins.slow") }}</th>
              <th class="num">{{ t("plugins.active") }}</th>
              <th>{{ t("plugins.loadedAt") }}</th>
              <th>{{ t("common.error") }}</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="p in plugins" :key="p.id">
              <td>
                <strong>{{ p.display_name || p.id }}</strong>
                <div class="muted small mono">{{ p.id }} v{{ p.version }}</div>
                <div class="muted small mono">{{ p.path }}</div>
              </td>
              <td>
                <span :class="statusClass(p.status === 'loaded' ? 'active' : 'failed')">
                  {{ enumLabel("status", p.status) }}
                </span>
              </td>
              <td>{{ enumLabel("failPolicy", p.fail_policy) }}</td>
              <td class="mono small">{{ (p.requested_capabilities || []).join(", ") || "-" }}</td>
              <td class="mono small">{{ (p.granted_capabilities || []).join(", ") || "-" }}</td>
              <td class="num">{{ p.hook_calls }}</td>
              <td class="num">{{ p.hook_errors }}</td>
              <td class="num">{{ p.slow_calls }}</td>
              <td class="num">{{ p.active_calls }}</td>
              <td class="nowrap">{{ p.loaded_at ? fmtTime(p.loaded_at) : "-" }}</td>
              <td class="small">{{ p.error || "-" }}</td>
            </tr>
            <tr v-if="!plugins.length">
              <td colspan="11" class="empty">{{ t("plugins.empty") }}</td>
            </tr>
          </tbody>
        </table>
      </div>
    </div>
    <div class="card">
      <h2>{{ t("plugins.details") }}</h2>
      <div class="card-sub">{{ t("plugins.detailsSubtitle") }}</div>
      <pre class="inline-json" style="margin-top: 10px">{{ JSON.stringify(plugins, null, 2) }}</pre>
    </div>
  </div>
</template>
