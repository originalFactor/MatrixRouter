<script setup>
import { onMounted, reactive, ref } from "vue";
import { api, fmtTime, protocolLabel, statusClass } from "../api.js";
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
  if (!window.confirm(`Delete session ${s.id.slice(0, 8)}… and all its messages?`)) return;
  try {
    await api(`/admin/api/sessions/${s.id}`, { method: "DELETE" });
    toast("Session deleted", "success");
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
          <h2>Gateway sessions</h2>
          <div class="card-sub">
            Sessions expire 24h after their last committed turn by default. Deleting a session never deletes billing,
            usage or audit records.
          </div>
        </div>
        <button class="btn small" :disabled="loading" @click="load">Refresh</button>
      </div>
      <div class="toolbar">
        <div class="field">
          <label>User ID</label>
          <input v-model="filters.user_id" class="input" placeholder="optional" />
        </div>
        <div class="field">
          <label>Limit</label>
          <input v-model.number="filters.limit" type="number" min="1" max="500" class="input" />
        </div>
        <button class="btn" @click="load">Apply filters</button>
      </div>
      <div class="table-wrap">
        <table>
          <thead>
            <tr>
              <th>Updated</th>
              <th>Session</th>
              <th>User</th>
              <th>Protocol</th>
              <th>Model</th>
              <th>Title</th>
              <th>Status</th>
              <th>Expires</th>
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
              <td><span :class="statusClass(s.status)">{{ s.status }}</span></td>
              <td class="nowrap">{{ fmtTime(s.expires_at) }}</td>
              <td>
                <button class="btn small danger" @click.stop="remove(s)">Delete</button>
              </td>
            </tr>
            <tr v-if="!sessions.length">
              <td colspan="9" class="empty">No sessions found.</td>
            </tr>
          </tbody>
        </table>
      </div>
    </div>

    <div v-if="detail" class="card">
      <div class="card-head">
        <div>
          <h2>Session messages</h2>
          <div class="card-sub mono">{{ detail.session.id }}</div>
        </div>
        <button class="btn small danger" @click="remove(detail.session)">Delete session</button>
      </div>
      <dl class="kv">
        <dt>User</dt>
        <dd class="mono">{{ detail.session.user_id }}</dd>
        <dt>Protocol / model</dt>
        <dd>{{ protocolLabel(detail.session.protocol) }} · {{ detail.session.model }}</dd>
        <dt>Title</dt>
        <dd>{{ detail.session.title || "-" }}</dd>
        <dt>Created / updated</dt>
        <dd>{{ fmtTime(detail.session.created_at) }} → {{ fmtTime(detail.session.updated_at) }}</dd>
        <dt>Expires</dt>
        <dd>{{ fmtTime(detail.session.expires_at) }}</dd>
      </dl>
      <div class="table-wrap" style="margin-top: 14px">
        <table>
          <thead>
            <tr>
              <th class="num">Seq</th>
              <th>Role</th>
              <th>Source</th>
              <th>Active</th>
              <th>Content</th>
              <th>Created</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="m in detail.messages || []" :key="m.id">
              <td class="num">{{ m.seq }}</td>
              <td>{{ m.role }}</td>
              <td>{{ m.source }}</td>
              <td>{{ m.active ? "yes" : "no (compacted)" }}</td>
              <td><pre class="inline-json">{{ JSON.stringify(m.content, null, 2) }}</pre></td>
              <td class="nowrap">{{ fmtTime(m.created_at) }}</td>
            </tr>
            <tr v-if="!(detail.messages || []).length">
              <td colspan="6" class="empty">No messages in this session.</td>
            </tr>
          </tbody>
        </table>
      </div>
    </div>
  </div>
</template>
