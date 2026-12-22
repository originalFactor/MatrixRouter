<script setup>
import { onMounted, reactive, ref } from "vue";
import { api, fmtTime, protocolLabel, statusClass } from "../api.js";
import { enumLabel, t, yesNo } from "../i18n.js";
import { toast } from "../store.js";

const sessions = ref([]);
const filters = reactive({ user_id: "", limit: 100 });
const selected = ref("");
const detail = ref(null);
const loading = ref(false);

async function load() {
  loading.value = true;
  try {
    const params = new URLSearchParams({ limit: String(filters.limit) });
    if (filters.user_id.trim()) params.set("user_id", filters.user_id.trim());
    const res = await api(`/admin/api/sessions?${params.toString()}`);
    sessions.value = res.sessions || [];
  } catch (e) {
    toast(e.message, "error");
  } finally {
    loading.value = false;
  }
}

async function open(id) {
  selected.value = id;
  try {
    detail.value = await api(`/admin/api/sessions/${id}`);
  } catch (e) {
    toast(e.message, "error");
  }
}

async function remove(s) {
  if (!window.confirm(t("sessions.deleteConfirm", { id: s.id.slice(0, 8) }))) return;
  try {
    await api(`/admin/api/sessions/${s.id}`, { method: "DELETE" });
    toast(t("sessions.deleted"), "success");
    if (selected.value === s.id) {
      selected.value = "";
      detail.value = null;
    }
    await load();
  } catch (e) {
    toast(e.message, "error");
  }
}

onMounted(load);
</script>

<template>
  <div class="grid">
    <div class="card">
      <div class="card-head">
        <div>
          <h2>{{ t("sessions.title") }}</h2>
          <div class="card-sub">{{ t("sessions.subtitle") }}</div>
        </div>
        <button class="btn small" :disabled="loading" @click="load">{{ t("common.refresh") }}</button>
      </div>
      <div class="toolbar">
        <div class="field">
          <label>{{ t("common.userId") }}</label>
          <input v-model="filters.user_id" class="input" :placeholder="t('common.optional')" />
        </div>
        <div class="field">
          <label>{{ t("common.limit") }}</label>
          <input v-model.number="filters.limit" type="number" min="1" max="500" class="input" />
        </div>
        <button class="btn" @click="load">{{ t("requests.applyFilters") }}</button>
      </div>
      <div class="table-wrap">
        <table>
          <thead>
            <tr>
              <th>{{ t("common.updated") }}</th>
              <th>{{ t("sessions.session") }}</th>
              <th>{{ t("common.user") }}</th>
              <th>{{ t("common.protocol") }}</th>
              <th>{{ t("common.model") }}</th>
              <th>{{ t("common.title") }}</th>
              <th>{{ t("common.status") }}</th>
              <th>{{ t("common.expires") }}</th>
              <th></th>
            </tr>
          </thead>
          <tbody>
            <tr
              v-for="s in sessions"
              :key="s.id"
              class="clickable"
              :class="{ selected: selected === s.id }"
              @click="open(s.id)"
            >
              <td class="nowrap">{{ fmtTime(s.updated_at) }}</td>
              <td class="mono">{{ s.id.slice(0, 8) }}…</td>
              <td>{{ s.username || s.user_id.slice(0, 8) + "…" }}</td>
              <td>{{ protocolLabel(s.protocol) }}</td>
              <td>{{ s.model }}</td>
              <td>{{ s.title || "-" }}</td>
              <td><span :class="statusClass(s.status)">{{ enumLabel("status", s.status) }}</span></td>
              <td class="nowrap">{{ fmtTime(s.expires_at) }}</td>
              <td>
                <button class="btn small danger" @click.stop="remove(s)">{{ t("common.delete") }}</button>
              </td>
            </tr>
            <tr v-if="!sessions.length">
              <td colspan="9" class="empty">{{ t("sessions.noSessions") }}</td>
            </tr>
          </tbody>
        </table>
      </div>
    </div>

    <div v-if="detail" class="card">
      <div class="card-head">
        <div>
          <h2>{{ t("sessions.messagesTitle") }}</h2>
          <div class="card-sub mono">{{ detail.session.id }}</div>
        </div>
        <button class="btn small danger" @click="remove(detail.session)">{{ t("sessions.deleteSession") }}</button>
      </div>
      <dl class="kv">
        <dt>{{ t("common.user") }}</dt>
        <dd class="mono">{{ detail.session.user_id }}</dd>
        <dt>{{ t("sessions.protocolModel") }}</dt>
        <dd>{{ protocolLabel(detail.session.protocol) }} · {{ detail.session.model }}</dd>
        <dt>{{ t("common.title") }}</dt>
        <dd>{{ detail.session.title || "-" }}</dd>
        <dt>{{ t("sessions.createdUpdated") }}</dt>
        <dd>{{ fmtTime(detail.session.created_at) }} → {{ fmtTime(detail.session.updated_at) }}</dd>
        <dt>{{ t("common.expires") }}</dt>
        <dd>{{ fmtTime(detail.session.expires_at) }}</dd>
      </dl>
      <div class="table-wrap" style="margin-top: 14px">
        <table>
          <thead>
            <tr>
              <th class="num">{{ t("sessions.seq") }}</th>
              <th>{{ t("sessions.role") }}</th>
              <th>{{ t("sessions.source") }}</th>
              <th>{{ t("sessions.active") }}</th>
              <th>{{ t("sessions.content") }}</th>
              <th>{{ t("common.created") }}</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="m in detail.messages || []" :key="m.id">
              <td class="num">{{ m.seq }}</td>
              <td>{{ m.role }}</td>
              <td>{{ m.source }}</td>
              <td>{{ m.active ? yesNo(true) : t("sessions.compacted") }}</td>
              <td><pre class="inline-json">{{ JSON.stringify(m.content, null, 2) }}</pre></td>
              <td class="nowrap">{{ fmtTime(m.created_at) }}</td>
            </tr>
            <tr v-if="!(detail.messages || []).length">
              <td colspan="6" class="empty">{{ t("sessions.noMessages") }}</td>
            </tr>
          </tbody>
        </table>
      </div>
    </div>
  </div>
</template>
