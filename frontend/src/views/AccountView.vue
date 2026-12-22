<script setup>
import { onMounted, ref } from "vue";
import { api, fmtMicros, fmtNumber, fmtTime, protocolLabel, statusClass } from "../api.js";
import { toast } from "../store.js";

const me = ref(null);
const keys = ref([]);
const ledger = ref([]);
const billing = ref([]);
const usage = ref([]);
const requests = ref([]);
const sessions = ref([]);
const tab = ref("keys");
const keyLabel = ref("default");
const secretResult = ref("");
const busy = ref(false);

async function load() {
  try {
    const [m, k, l, b, u, r, s] = await Promise.all([
      api("/admin/api/me"),
      api("/admin/api/me/api-keys"),
      api("/admin/api/me/ledger?limit=100"),
      api("/admin/api/me/billing?limit=100"),
      api("/admin/api/me/usage?limit=100"),
      api("/admin/api/me/requests?limit=50"),
      api("/admin/api/me/sessions?limit=50"),
    ]);
    me.value = m;
    keys.value = k.keys || [];
    ledger.value = l.entries || [];
    billing.value = b.records || [];
    usage.value = u.records || [];
    requests.value = r.requests || [];
    sessions.value = s.sessions || [];
  } catch (e) {
    toast(e.message, "error");
  }
}

async function createKey() {
  busy.value = true;
  try {
    const res = await api("/admin/api/me/api-keys", {
      method: "POST",
      body: { label: keyLabel.value || "default" },
    });
    secretResult.value = res.key;
    toast("API key created. Copy it now; it will not be shown again.", "success");
    await load();
  } catch (e) {
    toast(e.message, "error");
  } finally {
    busy.value = false;
  }
}

async function revokeKey(k) {
  if (!window.confirm("Revoke this API key?")) return;
  try {
    await api(`/admin/api/me/api-keys/${k.id}`, { method: "DELETE" });
    toast("API key revoked", "success");
    await load();
  } catch (e) {
    toast(e.message, "error");
  }
}

async function deleteSession(s) {
  if (!window.confirm("Delete this conversation session and its stored messages?")) return;
  try {
    await api(`/admin/api/me/sessions/${s.id}`, { method: "DELETE" });
    toast("Session deleted", "success");
    await load();
  } catch (e) {
    toast(e.message, "error");
  }
}

async function copySecret() {
  try {
    await navigator.clipboard.writeText(secretResult.value);
    toast("Copied", "success");
  } catch {
    toast("Clipboard unavailable; select and copy manually.", "error");
  }
}

onMounted(load);
</script>

<template>
  <div v-if="me" class="grid">
    <div class="grid stats">
      <div class="stat">
        <div class="label">Account</div>
        <div class="value" style="font-size: 18px">{{ me.user.username }}</div>
        <div class="hint">{{ me.user.role }} · <span :class="statusClass(me.user.status)">{{ me.user.status }}</span></div>
      </div>
      <div class="stat">
        <div class="label">Wallet balance</div>
        <div class="value">{{ fmtMicros(me.wallet?.balance_micros, me.wallet?.currency) }}</div>
        <div class="hint">prepaid balance; requests reserve funds before upstream calls</div>
      </div>
      <div class="stat">
        <div class="label">API keys</div>
        <div class="value">{{ keys.filter((k) => k.status === "active").length }}</div>
        <div class="hint">active gateway credentials</div>
      </div>
      <div class="stat">
        <div class="label">Sessions</div>
        <div class="value">{{ sessions.length }}</div>
        <div class="hint">stored gateway conversations</div>
      </div>
    </div>

    <div class="card">
      <div class="card-head">
        <div>
          <h2>My API keys</h2>
          <div class="card-sub">Use these keys with <code>/v1/chat/completions</code>, <code>/v1/responses</code> and <code>/v1/messages</code>.</div>
        </div>
        <button class="btn small" @click="load">Refresh</button>
      </div>
      <div class="form-row" style="margin-bottom: 10px">
        <div class="field">
          <label>New key label</label>
          <input v-model="keyLabel" class="input" placeholder="laptop" />
        </div>
        <div class="field">
          <label>&nbsp;</label>
          <button class="btn primary" :disabled="busy" @click="createKey">Create API key</button>
        </div>
      </div>
      <div v-if="secretResult" class="secret-box">
        <div>
          <strong>New API key (shown once)</strong>
          <div class="mono" style="margin-top: 4px">{{ secretResult }}</div>
        </div>
        <button class="btn small" @click="copySecret">Copy</button>
      </div>
      <div class="table-wrap" style="margin-top: 10px">
        <table>
          <thead>
            <tr>
              <th>Label</th>
              <th>Prefix</th>
              <th>Status</th>
              <th>Created</th>
              <th>Last used</th>
              <th></th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="k in keys" :key="k.id">
              <td>{{ k.label }}</td>
              <td class="mono">{{ k.prefix }}</td>
              <td><span :class="statusClass(k.status)">{{ k.status }}</span></td>
              <td class="nowrap">{{ fmtTime(k.created_at) }}</td>
              <td class="nowrap">{{ k.last_used_at ? fmtTime(k.last_used_at) : "-" }}</td>
              <td>
                <button v-if="k.status === 'active'" class="btn small danger" @click="revokeKey(k)">Revoke</button>
              </td>
            </tr>
            <tr v-if="!keys.length">
              <td colspan="6" class="empty">No API keys yet.</td>
            </tr>
          </tbody>
        </table>
      </div>
    </div>

    <div class="card">
      <div class="btn-row" style="margin-bottom: 12px">
        <button class="btn small" :class="{ primary: tab === 'ledger' }" @click="tab = 'ledger'">Ledger</button>
        <button class="btn small" :class="{ primary: tab === 'billing' }" @click="tab = 'billing'">Billing</button>
        <button class="btn small" :class="{ primary: tab === 'usage' }" @click="tab = 'usage'">Usage</button>
        <button class="btn small" :class="{ primary: tab === 'requests' }" @click="tab = 'requests'">Requests</button>
        <button class="btn small" :class="{ primary: tab === 'sessions' }" @click="tab = 'sessions'">Sessions</button>
      </div>

      <div v-if="tab === 'ledger'" class="table-wrap">
        <table>
          <thead>
            <tr>
              <th>Time</th>
              <th>Type</th>
              <th class="num">Amount</th>
              <th class="num">Balance after</th>
              <th>Request</th>
              <th>Idempotency key</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="e in ledger" :key="e.id">
              <td class="nowrap">{{ fmtTime(e.created_at) }}</td>
              <td>{{ e.type }}</td>
              <td class="num">{{ fmtMicros(e.amount_micros, e.currency) }}</td>
              <td class="num">{{ fmtMicros(e.balance_after_micros, e.currency) }}</td>
              <td class="mono small">{{ e.request_id || "-" }}</td>
              <td class="mono small">{{ e.idempotency_key }}</td>
            </tr>
            <tr v-if="!ledger.length"><td colspan="6" class="empty">No ledger entries.</td></tr>
          </tbody>
        </table>
      </div>

      <div v-else-if="tab === 'billing'" class="table-wrap">
        <table>
          <thead>
            <tr>
              <th>Time</th>
              <th>Request</th>
              <th class="num">Amount</th>
              <th>Status</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="b in billing" :key="b.id">
              <td class="nowrap">{{ fmtTime(b.created_at) }}</td>
              <td class="mono small">{{ b.request_id }}</td>
              <td class="num">{{ fmtMicros(b.amount_micros, b.currency) }}</td>
              <td><span :class="statusClass(b.status)">{{ b.status }}</span></td>
            </tr>
            <tr v-if="!billing.length"><td colspan="4" class="empty">No billing records.</td></tr>
          </tbody>
        </table>
      </div>

      <div v-else-if="tab === 'usage'" class="table-wrap">
        <table>
          <thead>
            <tr>
              <th>Time</th>
              <th>Request</th>
              <th>Source</th>
              <th class="num">Prompt</th>
              <th class="num">Completion</th>
              <th class="num">Total</th>
              <th class="num">Provider cost</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="u in usage" :key="u.id">
              <td class="nowrap">{{ fmtTime(u.created_at) }}</td>
              <td class="mono small">{{ u.request_id }}</td>
              <td>{{ u.usage_source }}</td>
              <td class="num">{{ fmtNumber(u.prompt_tokens) }}</td>
              <td class="num">{{ fmtNumber(u.completion_tokens) }}</td>
              <td class="num">{{ fmtNumber(u.total_tokens) }}</td>
              <td class="num">{{ fmtMicros(u.provider_cost_micros, u.currency) }}</td>
            </tr>
            <tr v-if="!usage.length"><td colspan="7" class="empty">No usage records.</td></tr>
          </tbody>
        </table>
      </div>

      <div v-else-if="tab === 'requests'" class="table-wrap">
        <table>
          <thead>
            <tr>
              <th>Time</th>
              <th>Request</th>
              <th>Model</th>
              <th>Protocol</th>
              <th>Status</th>
              <th>Finish</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="r in requests" :key="r.id">
              <td class="nowrap">{{ fmtTime(r.created_at) }}</td>
              <td class="mono small">{{ r.id.slice(0, 8) }}…</td>
              <td>{{ r.model }}</td>
              <td>{{ protocolLabel(r.protocol) }}</td>
              <td><span :class="statusClass(r.status)">{{ r.status }}</span></td>
              <td>{{ r.finish_reason || "-" }}</td>
            </tr>
            <tr v-if="!requests.length"><td colspan="6" class="empty">No requests yet.</td></tr>
          </tbody>
        </table>
      </div>

      <div v-else class="table-wrap">
        <table>
          <thead>
            <tr>
              <th>Updated</th>
              <th>Session</th>
              <th>Protocol</th>
              <th>Model</th>
              <th>Title</th>
              <th>Expires</th>
              <th></th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="s in sessions" :key="s.id">
              <td class="nowrap">{{ fmtTime(s.updated_at) }}</td>
              <td class="mono small">{{ s.id.slice(0, 8) }}…</td>
              <td>{{ protocolLabel(s.protocol) }}</td>
              <td>{{ s.model }}</td>
              <td>{{ s.title || "-" }}</td>
              <td class="nowrap">{{ fmtTime(s.expires_at) }}</td>
              <td><button class="btn small danger" @click="deleteSession(s)">Delete</button></td>
            </tr>
            <tr v-if="!sessions.length"><td colspan="7" class="empty">No sessions stored.</td></tr>
          </tbody>
        </table>
      </div>
    </div>
  </div>
  <div v-else class="empty">Loading account…</div>
</template>
