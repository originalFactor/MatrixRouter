<script setup>
import { onMounted, onUnmounted, reactive, ref } from "vue";
import { api, fmtTime, statusClass } from "../api.js";
import { toast } from "../store.js";

const tasks = ref([]);
const state = ref(null);
const enabled = ref(false);
const filters = reactive({ status: "", limit: 200 });
const loading = ref(false);
let timer = null;

async function load() {
  loading.value = true;
  try {
    const params = new URLSearchParams({ limit: String(filters.limit) });
    if (filters.status) params.set("status", filters.status);
    const res = await api(`/admin/api/sidecar/tasks?${params.toString()}`);
    tasks.value = res.tasks || [];
    state.value = res.state || null;
    enabled.value = Boolean(res.enabled);
  } catch (e) {
    toast(e.message, "error");
  } finally {
    loading.value = false;
  }
}

async function cancel(t) {
  if (!window.confirm(`Cancel sidecar task ${t.id.slice(0, 8)}…?`)) return;
  try {
    await api(`/admin/api/sidecar/tasks/${t.id}/cancel`, { method: "POST", body: {} });
    toast("Task cancelled", "success");
    await load();
  } catch (e) {
    toast(e.message, "error");
  }
}

onMounted(() => {
  load();
  timer = window.setInterval(load, 5000);
});
onUnmounted(() => {
  if (timer) window.clearInterval(timer);
});
</script>

<template>
  <div class="grid">
    <div class="grid stats">
      <div class="stat">
        <div class="label">Sidecar API</div>
        <div class="value">{{ enabled ? "Enabled" : "Disabled" }}</div>
        <div class="hint">loopback-only /internal/sidecar/*</div>
      </div>
      <div class="stat">
        <div class="label">Heartbeat</div>
        <div class="value">
          <span :class="state?.stale ? 'badge bad' : 'badge good'">{{ state?.stale ? "Stale" : "Healthy" }}</span>
        </div>
        <div class="hint">{{ state?.last_heartbeat_at ? fmtTime(state.last_heartbeat_at) : "no heartbeat yet" }}</div>
      </div>
      <div class="stat">
        <div class="label">Queued tasks</div>
        <div class="value">{{ state?.queued_tasks ?? 0 }}</div>
        <div class="hint">reported by sidecar heartbeat</div>
      </div>
      <div class="stat">
        <div class="label">Last claim</div>
        <div class="value" style="font-size: 15px">{{ state?.last_claim_at ? fmtTime(state.last_claim_at) : "-" }}</div>
        <div class="hint">sidecar version: {{ state?.version || "-" }}</div>
      </div>
    </div>

    <div class="card">
      <div class="card-head">
        <div>
          <h2>Sidecar tasks</h2>
          <div class="card-sub">
            Tasks are claimed by the sidecar over the authenticated loopback API; check-in and balance results update
            account health atomically. Auto-refresh every 5s.
          </div>
        </div>
        <button class="btn small" :disabled="loading" @click="load">Refresh</button>
      </div>
      <div class="toolbar">
        <div class="field">
          <label>Status</label>
          <select v-model="filters.status" class="input">
            <option value="">all</option>
            <option value="pending">pending</option>
            <option value="leased">leased</option>
            <option value="completed">completed</option>
            <option value="failed">failed</option>
            <option value="cancelled">cancelled</option>
          </select>
        </div>
        <div class="field">
          <label>Limit</label>
          <input v-model.number="filters.limit" type="number" min="1" max="500" class="input" />
        </div>
        <button class="btn" @click="load">Apply</button>
      </div>
      <div class="table-wrap">
        <table>
          <thead>
            <tr>
              <th>Task</th>
              <th>Type</th>
              <th>Status</th>
              <th>Account</th>
              <th class="num">Attempts</th>
              <th>Last error</th>
              <th>Scheduled</th>
              <th>Updated</th>
              <th>Completed</th>
              <th></th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="t in tasks" :key="t.id">
              <td class="mono">{{ t.id.slice(0, 8) }}…</td>
              <td>{{ t.task_type }}</td>
              <td><span :class="statusClass(t.status)">{{ t.status }}</span></td>
              <td class="mono">{{ t.account_id.slice(0, 8) }}…</td>
              <td class="num">{{ t.attempts }} / {{ t.max_attempts }}</td>
              <td class="small">{{ t.last_error || "-" }}</td>
              <td class="nowrap">{{ fmtTime(t.scheduled_at) }}</td>
              <td class="nowrap">{{ fmtTime(t.updated_at) }}</td>
              <td class="nowrap">{{ t.completed_at ? fmtTime(t.completed_at) : "-" }}</td>
              <td>
                <button
                  v-if="['pending', 'leased'].includes(t.status)"
                  class="btn small danger"
                  @click="cancel(t)"
                >Cancel</button>
              </td>
            </tr>
            <tr v-if="!tasks.length">
              <td colspan="10" class="empty">No sidecar tasks.</td>
            </tr>
          </tbody>
        </table>
      </div>
    </div>
  </div>
</template>
