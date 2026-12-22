<script setup>
import { onMounted, ref } from "vue";
import { api, fmtTime, statusClass } from "../api.js";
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
          <h2>Plugins</h2>
          <div class="card-sub">
            Native plugins loaded at startup with ABI v1 negotiation, capability grants and per-hook timeouts. Capability
            grants are not a security sandbox.
          </div>
        </div>
        <button class="btn small" :disabled="loading" @click="load">Refresh</button>
      </div>
      <div class="table-wrap">
        <table>
          <thead>
            <tr>
              <th>Plugin</th>
              <th>Status</th>
              <th>Fail policy</th>
              <th>Requested capabilities</th>
              <th>Granted capabilities</th>
              <th class="num">Hook calls</th>
              <th class="num">Errors</th>
              <th class="num">Slow</th>
              <th class="num">Active</th>
              <th>Loaded at</th>
              <th>Error</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="p in plugins" :key="p.id">
              <td>
                <strong>{{ p.display_name || p.id }}</strong>
                <div class="muted small mono">{{ p.id }} v{{ p.version }}</div>
                <div class="muted small mono">{{ p.path }}</div>
              </td>
              <td><span :class="statusClass(p.status === 'loaded' ? 'active' : 'failed')">{{ p.status }}</span></td>
              <td>{{ p.fail_policy || "-" }}</td>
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
              <td colspan="11" class="empty">
                No plugins loaded. Enable plugins in the gateway config and place signed plugin libraries in the
                configured paths.
              </td>
            </tr>
          </tbody>
        </table>
      </div>
    </div>
    <div class="card">
      <h2>Plugin details</h2>
      <div class="card-sub">Raw runtime state, metrics and error information for each configured plugin.</div>
      <pre class="inline-json" style="margin-top: 10px">{{ JSON.stringify(plugins, null, 2) }}</pre>
    </div>
  </div>
</template>
