<script setup>
import { computed, onMounted, reactive, ref } from "vue";
import { api, fmtMicros, fmtNumber, fmtTime, statusClass } from "../api.js";
import { toast } from "../store.js";

const users = ref([]);
const selectedId = ref("");
const detail = ref(null);
const ledger = ref([]);
const billing = ref([]);
const tab = ref("overview");
const busy = ref(false);
const error = ref("");
const secretResult = ref(null);

const createForm = reactive({ username: "", role: "user" });
const adjustForm = reactive({ amount: "", note: "", idempotencyKey: "" });
const keyLabel = ref("default");
const quotaForm = reactive({ max_concurrent: 8, max_requests_per_minute: 300 });

const selected = computed(() => detail.value?.user || users.value.find((u) => u.id === selectedId.value));

async function loadUsers() {
  try {
    const res = await api("/admin/api/users");
    users.value = res.users || [];
  } catch (e) {
    error.value = e.message;
    toast(e.message, "error");
  }
}

async function selectUser(id) {
  selectedId.value = id;
  tab.value = "overview";
  secretResult.value = null;
  await loadDetail();
}

async function loadDetail() {
  if (!selectedId.value) return;
  try {
    const [d, l, b] = await Promise.all([
      api(`/admin/api/users/${selectedId.value}`),
      api(`/admin/api/users/${selectedId.value}/ledger?limit=100`),
      api(`/admin/api/users/${selectedId.value}/billing?limit=100`),
    ]);
    detail.value = d;
    ledger.value = l.entries || [];
    billing.value = b.records || [];
    quotaForm.max_concurrent = d.quota?.max_concurrent ?? 8;
    quotaForm.max_requests_per_minute = d.quota?.max_requests_per_minute ?? 300;
  } catch (e) {
    toast(e.message, "error");
  }
}

async function run(action, okMessage) {
  busy.value = true;
  error.value = "";
  try {
    await action();
    if (okMessage) toast(okMessage, "success");
    await loadUsers();
    await loadDetail();
  } catch (e) {
    error.value = e.message;
    toast(e.message, "error");
  } finally {
    busy.value = false;
  }
}

async function createUser() {
  if (!createForm.username.trim()) return;
  busy.value = true;
  try {
    const res = await api("/admin/api/users", {
      method: "POST",
      body: { username: createForm.username.trim(), role: createForm.role },
    });
    secretResult.value = {
      title: `Invite link for ${res.user.username}`,
      value: `${window.location.origin}/admin/invite?token=${res.invite_token}`,
    };
    createForm.username = "";
    toast("User created. Copy the invite link now.", "success");
    await loadUsers();
    await selectUser(res.user.id);
  } catch (e) {
    error.value = e.message;
    toast(e.message, "error");
  } finally {
    busy.value = false;
  }
}

async function regenerateInvite() {
  if (!selectedId.value) return;
  busy.value = true;
  try {
    const res = await api(`/admin/api/users/${selectedId.value}/invites`, { method: "POST", body: {} });
    secretResult.value = {
      title: "New invite link (previous sessions revoked)",
      value: `${window.location.origin}/admin/invite?token=${res.invite_token}`,
    };
    toast("Invite regenerated. Copy it now.", "success");
    await loadUsers();
    await loadDetail();
  } catch (e) {
    toast(e.message, "error");
  } finally {
    busy.value = false;
  }
}

async function adjustWallet() {
  const amount = Number(adjustForm.amount);
  if (!Number.isFinite(amount) || amount === 0) {
    toast("Enter a non-zero amount in currency units (e.g. 10 or -2.5).", "error");
    return;
  }
  const micros = Math.round(amount * 1_000_000);
  const idem = adjustForm.idempotencyKey.trim() || `admin-adjust-${Date.now()}`;
  await run(async () => {
    await api(`/admin/api/users/${selectedId.value}/wallet/adjust`, {
      method: "POST",
      body: { amount_micros: micros, idempotency_key: idem, note: adjustForm.note },
    });
    adjustForm.amount = "";
    adjustForm.note = "";
    adjustForm.idempotencyKey = "";
  }, "Wallet adjusted");
}

async function createApiKey() {
  busy.value = true;
  try {
    const res = await api(`/admin/api/users/${selectedId.value}/api-keys`, {
      method: "POST",
      body: { label: keyLabel.value || "default" },
    });
    secretResult.value = { title: "New gateway API key (shown once)", value: res.key };
    toast("API key created. Copy it now.", "success");
    await loadDetail();
  } catch (e) {
    toast(e.message, "error");
  } finally {
    busy.value = false;
  }
}

async function revokeApiKey(keyId) {
  if (!window.confirm("Revoke this API key? Requests using it will fail immediately.")) return;
  await run(
    () => api(`/admin/api/users/${selectedId.value}/api-keys/${keyId}`, { method: "DELETE" }),
    "API key revoked",
  );
}

async function toggleStatus() {
  const u = selected.value;
  if (!u) return;
  const next = u.status === "disabled" ? "active" : "disabled";
  if (next === "disabled" && !window.confirm(`Disable user ${u.username}?`)) return;
  await run(
    () => api(`/admin/api/users/${u.id}`, { method: "PATCH", body: { status: next } }),
    `User ${next}`,
  );
}

async function saveQuota() {
  await run(
    () =>
      api(`/admin/api/users/${selectedId.value}/quota`, {
        method: "PUT",
        body: {
          max_concurrent: Number(quotaForm.max_concurrent),
          max_requests_per_minute: Number(quotaForm.max_requests_per_minute),
        },
      }),
    "Quota policy saved",
  );
}

async function revokeAdminSessions() {
  await run(
    () => api(`/admin/api/users/${selectedId.value}/sessions/revoke`, { method: "POST", body: {} }),
    "Admin sessions revoked",
  );
}

async function deleteGatewaySessions() {
  if (!window.confirm("Delete all stored gateway sessions for this user?")) return;
  await run(
    () => api(`/admin/api/users/${selectedId.value}/sessions`, { method: "DELETE" }),
    "Gateway sessions deleted",
  );
}

async function copySecret() {
  if (!secretResult.value) return;
  try {
    await navigator.clipboard.writeText(secretResult.value.value);
    toast("Copied to clipboard", "success");
  } catch {
    toast("Clipboard unavailable; select and copy manually.", "error");
  }
}

onMounted(async () => {
  await loadUsers();
  if (users.value.length) await selectUser(users.value[0].id);
});
</script>

<template>
  <div class="grid">
    <div class="card">
      <div class="card-head">
        <div>
          <h2>Users</h2>
          <div class="card-sub">Create accounts, manage wallets, API keys and quota policies</div>
        </div>
        <button class="btn small" :disabled="busy" @click="loadUsers">Refresh</button>
      </div>
      <form class="form-row" @submit.prevent="createUser">
        <div class="field">
          <label>New username</label>
          <input v-model.trim="createForm.username" class="input" placeholder="alice" required />
        </div>
        <div class="field">
          <label>Role</label>
          <select v-model="createForm.role" class="input">
            <option value="user">user</option>
            <option value="admin">admin</option>
          </select>
        </div>
        <div class="field">
          <label>&nbsp;</label>
          <button class="btn primary" type="submit" :disabled="busy">Create + invite</button>
        </div>
      </form>
      <div v-if="secretResult" class="secret-box" style="margin-top: 12px">
        <div>
          <strong>{{ secretResult.title }}</strong>
          <div class="mono" style="margin-top: 4px">{{ secretResult.value }}</div>
        </div>
        <button class="btn small" @click="copySecret">Copy</button>
      </div>
      <div class="table-wrap" style="margin-top: 14px">
        <table>
          <thead>
            <tr>
              <th>Username</th>
              <th>Role</th>
              <th>Status</th>
              <th class="num">Balance</th>
              <th>Created</th>
            </tr>
          </thead>
          <tbody>
            <tr
              v-for="u in users"
              :key="u.id"
              class="clickable"
              :class="{ selected: u.id === selectedId }"
              @click="selectUser(u.id)"
            >
              <td><strong>{{ u.username }}</strong></td>
              <td>{{ u.role }}</td>
              <td><span :class="statusClass(u.status)">{{ u.status }}</span></td>
              <td class="num">{{ fmtMicros(u.wallet?.balance_micros, u.wallet?.currency) }}</td>
              <td class="nowrap">{{ fmtTime(u.created_at) }}</td>
            </tr>
            <tr v-if="!users.length">
              <td colspan="5" class="empty">No users yet.</td>
            </tr>
          </tbody>
        </table>
      </div>
    </div>

    <div v-if="selected" class="card">
      <div class="card-head">
        <div>
          <h2>{{ selected.username }}</h2>
          <div class="card-sub mono">{{ selected.id }}</div>
        </div>
        <div class="btn-row">
          <button class="btn small" :disabled="busy" @click="regenerateInvite">New invite link</button>
          <button class="btn small" :disabled="busy" @click="toggleStatus">
            {{ selected.status === "disabled" ? "Enable user" : "Disable user" }}
          </button>
          <button class="btn small" :disabled="busy" @click="revokeAdminSessions">Revoke web sessions</button>
          <button class="btn small danger" :disabled="busy" @click="deleteGatewaySessions">
            Delete gateway sessions
          </button>
        </div>
      </div>
      <div class="btn-row" style="margin-bottom: 12px">
        <button class="btn small" :class="{ primary: tab === 'overview' }" @click="tab = 'overview'">Overview</button>
        <button class="btn small" :class="{ primary: tab === 'ledger' }" @click="tab = 'ledger'">Ledger</button>
        <button class="btn small" :class="{ primary: tab === 'billing' }" @click="tab = 'billing'">Billing</button>
      </div>

      <div v-if="tab === 'overview'" class="grid">
        <dl class="kv">
          <dt>Status</dt>
          <dd><span :class="statusClass(selected.status)">{{ selected.status }}</span></dd>
          <dt>Role</dt>
          <dd>{{ selected.role }}</dd>
          <dt>Wallet balance</dt>
          <dd>
            <strong>{{ fmtMicros(detail?.wallet?.balance_micros, detail?.wallet?.currency) }}</strong>
          </dd>
          <dt>Invite expires</dt>
          <dd>{{ selected.invite_expires_at ? fmtTime(selected.invite_expires_at) : "-" }}</dd>
        </dl>

        <div class="card" style="box-shadow: none">
          <h3>Adjust wallet</h3>
          <div class="card-sub">Amount in currency units. Positive credits, negative debits. Idempotency key prevents duplicates.</div>
          <form class="form" style="margin-top: 10px" @submit.prevent="adjustWallet">
            <div class="form-row">
              <div class="field">
                <label>Amount (e.g. 10 or -2.5)</label>
                <input v-model="adjustForm.amount" class="input" inputmode="decimal" placeholder="10" required />
              </div>
              <div class="field">
                <label>Idempotency key (optional)</label>
                <input v-model="adjustForm.idempotencyKey" class="input" placeholder="auto-generated if empty" />
              </div>
              <div class="field">
                <label>Note</label>
                <input v-model="adjustForm.note" class="input" placeholder="manual top-up" />
              </div>
            </div>
            <div><button class="btn primary" type="submit" :disabled="busy">Apply adjustment</button></div>
          </form>
        </div>

        <div class="card" style="box-shadow: none">
          <h3>Gateway API keys</h3>
          <div class="form-row" style="margin-top: 10px">
            <div class="field">
              <label>Label</label>
              <input v-model="keyLabel" class="input" placeholder="laptop" />
            </div>
            <div class="field">
              <label>&nbsp;</label>
              <button class="btn" :disabled="busy" @click="createApiKey">Create API key</button>
            </div>
          </div>
          <div class="table-wrap" style="margin-top: 10px">
            <table>
              <thead>
                <tr>
                  <th>Label</th>
                  <th>Prefix</th>
                  <th>Status</th>
                  <th>Last used</th>
                  <th></th>
                </tr>
              </thead>
              <tbody>
                <tr v-for="k in detail?.api_keys || []" :key="k.id">
                  <td>{{ k.label }}</td>
                  <td class="mono">{{ k.prefix }}</td>
                  <td><span :class="statusClass(k.status)">{{ k.status }}</span></td>
                  <td>{{ k.last_used_at ? fmtTime(k.last_used_at) : "-" }}</td>
                  <td>
                    <button v-if="k.status === 'active'" class="btn small danger" @click="revokeApiKey(k.id)">
                      Revoke
                    </button>
                  </td>
                </tr>
                <tr v-if="!(detail?.api_keys || []).length">
                  <td colspan="5" class="empty">No API keys.</td>
                </tr>
              </tbody>
            </table>
          </div>
        </div>

        <div class="card" style="box-shadow: none">
          <h3>Quota policy</h3>
          <div class="card-sub">Per-user concurrency and request-rate limits enforced at admission.</div>
          <div class="form-row" style="margin-top: 10px">
            <div class="field">
              <label>Max concurrent</label>
              <input v-model.number="quotaForm.max_concurrent" type="number" min="1" class="input" />
            </div>
            <div class="field">
              <label>Max requests / minute</label>
              <input v-model.number="quotaForm.max_requests_per_minute" type="number" min="1" class="input" />
            </div>
            <div class="field">
              <label>&nbsp;</label>
              <button class="btn" :disabled="busy" @click="saveQuota">Save quota</button>
            </div>
          </div>
        </div>
      </div>

      <div v-else-if="tab === 'ledger'" class="table-wrap">
        <table>
          <thead>
            <tr>
              <th>Time</th>
              <th>Type</th>
              <th class="num">Amount</th>
              <th class="num">Balance after</th>
              <th>Idempotency key</th>
              <th>Metadata</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="e in ledger" :key="e.id">
              <td class="nowrap">{{ fmtTime(e.created_at) }}</td>
              <td>{{ e.type }}</td>
              <td class="num">{{ fmtMicros(e.amount_micros, e.currency) }}</td>
              <td class="num">{{ fmtMicros(e.balance_after_micros, e.currency) }}</td>
              <td class="mono">{{ e.idempotency_key }}</td>
              <td class="mono">{{ JSON.stringify(e.metadata) }}</td>
            </tr>
            <tr v-if="!ledger.length">
              <td colspan="6" class="empty">No ledger entries.</td>
            </tr>
          </tbody>
        </table>
      </div>

      <div v-else class="table-wrap">
        <table>
          <thead>
            <tr>
              <th>Time</th>
              <th>Request</th>
              <th class="num">Amount</th>
              <th>Status</th>
              <th>Metadata</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="b in billing" :key="b.id">
              <td class="nowrap">{{ fmtTime(b.created_at) }}</td>
              <td class="mono">{{ b.request_id }}</td>
              <td class="num">{{ fmtMicros(b.amount_micros, b.currency) }}</td>
              <td><span :class="statusClass(b.status)">{{ b.status }}</span></td>
              <td class="mono">{{ JSON.stringify(b.metadata) }}</td>
            </tr>
            <tr v-if="!billing.length">
              <td colspan="5" class="empty">No billing records.</td>
            </tr>
          </tbody>
        </table>
      </div>
    </div>
  </div>
</template>
