<script setup>
import { onMounted, onUnmounted, reactive, ref } from "vue";
import { api, fmtTime, statusClass } from "../api.js";
import { enumLabel, t } from "../i18n.js";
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

async function cancel(task) {
  if (!window.confirm(t("sidecar.cancelConfirm", { id: task.id.slice(0, 8) }))) return;
  try {
    await api(`/admin/api/sidecar/tasks/${task.id}/cancel`, { method: "POST", body: {} });
    toast(t("sidecar.taskCancelled"), "success");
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
        <div class="label">{{ t("sidecar.api") }}</div>
        <div class="value">{{ enabled ? t("sidecar.enabled") : t("sidecar.disabled") }}</div>
        <div class="hint">{{ t("sidecar.loopbackHint") }}</div>
      </div>
      <div class="stat">
        <div class="label">{{ t("sidecar.heartbeat") }}</div>
        <div class="value">
          <span :class="state?.stale ? 'badge bad' : 'badge good'">
            {{ state?.stale ? t("sidecar.stale") : t("sidecar.healthy") }}
          </span>
        </div>
        <div class="hint">
          {{ state?.last_heartbeat_at ? fmtTime(state.last_heartbeat_at) : t("sidecar.noHeartbeat") }}
        </div>
      </div>
      <div class="stat">
        <div class="label">{{ t("sidecar.queuedTasks") }}</div>
        <div class="value">{{ state?.queued_tasks ?? 0 }}</div>
        <div class="hint">{{ t("sidecar.heartbeatHint") }}</div>
      </div>
      <div class="stat">
        <div class="label">{{ t("sidecar.lastClaim") }}</div>
        <div class="value" style="font-size: 15px">{{ state?.last_claim_at ? fmtTime(state.last_claim_at) : "-" }}</div>
        <div class="hint">{{ t("sidecar.version", { version: state?.version || "-" }) }}</div>
      </div>
    </div>

    <div class="card">
      <div class="card-head">
        <div>
          <h2>{{ t("sidecar.tasks") }}</h2>
          <div class="card-sub">{{ t("sidecar.tasksSubtitle") }}</div>
        </div>
        <button class="btn small" :disabled="loading" @click="load">{{ t("common.refresh") }}</button>
      </div>
      <div class="toolbar">
        <div class="field">
          <label>{{ t("common.status") }}</label>
          <select v-model="filters.status" class="input">
            <option value="">{{ t("common.all") }}</option>
            <option value="pending">{{ enumLabel("status", "pending") }}</option>
            <option value="leased">{{ enumLabel("status", "leased") }}</option>
            <option value="completed">{{ enumLabel("status", "completed") }}</option>
            <option value="failed">{{ enumLabel("status", "failed") }}</option>
            <option value="cancelled">{{ enumLabel("status", "cancelled") }}</option>
          </select>
        </div>
        <div class="field">
          <label>{{ t("common.limit") }}</label>
          <input v-model.number="filters.limit" type="number" min="1" max="500" class="input" />
        </div>
        <button class="btn" @click="load">{{ t("common.apply") }}</button>
      </div>
      <div class="table-wrap">
        <table>
          <thead>
            <tr>
              <th>{{ t("sidecar.task") }}</th>
              <th>{{ t("sidecar.type") }}</th>
              <th>{{ t("common.status") }}</th>
              <th>{{ t("sidecar.account") }}</th>
              <th class="num">{{ t("sidecar.attempts") }}</th>
              <th>{{ t("sidecar.lastError") }}</th>
              <th>{{ t("sidecar.scheduled") }}</th>
              <th>{{ t("common.updated") }}</th>
              <th>{{ t("sidecar.completed") }}</th>
              <th></th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="task in tasks" :key="task.id">
              <td class="mono">{{ task.id.slice(0, 8) }}…</td>
              <td>{{ enumLabel("taskType", task.task_type) }}</td>
              <td><span :class="statusClass(task.status)">{{ enumLabel("status", task.status) }}</span></td>
              <td class="mono">{{ task.account_id.slice(0, 8) }}…</td>
              <td class="num">{{ task.attempts }} / {{ task.max_attempts }}</td>
              <td class="small">{{ task.last_error || "-" }}</td>
              <td class="nowrap">{{ fmtTime(task.scheduled_at) }}</td>
              <td class="nowrap">{{ fmtTime(task.updated_at) }}</td>
              <td class="nowrap">{{ task.completed_at ? fmtTime(task.completed_at) : "-" }}</td>
              <td>
                <button
                  v-if="['pending', 'leased'].includes(task.status)"
                  class="btn small danger"
                  @click="cancel(task)"
                >{{ t("common.cancel") }}</button>
              </td>
            </tr>
            <tr v-if="!tasks.length">
              <td colspan="10" class="empty">{{ t("sidecar.noTasks") }}</td>
            </tr>
          </tbody>
        </table>
      </div>
    </div>
  </div>
</template>
