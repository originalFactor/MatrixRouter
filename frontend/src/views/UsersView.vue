<script setup>
import { computed, onMounted, reactive, ref } from "vue";
import { api, fmtMicros, fmtNumber, fmtTime, statusClass } from "../api.js";
import { enumLabel, t } from "../i18n.js";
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
      title: t("users.inviteLinkTitle", { username: res.user.username }),
      value: `${window.location.origin}/admin/invite?token=${res.invite_token}`,
    };
    createForm.username = "";
    toast(t("users.userCreated"), "success");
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
      title: t("users.newInviteTitle"),
      value: `${window.location.origin}/admin/invite?token=${res.invite_token}`,
    };
    toast(t("users.inviteRegenerated"), "success");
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
    toast(t("users.invalidAmount"), "error");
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
  }, t("users.walletAdjusted"));
}

async function createApiKey() {
  busy.value = true;
  try {
    const res = await api(`/admin/api/users/${selectedId.value}/api-keys`, {
      method: "POST",
      body: { label: keyLabel.value || "default" },
    });
    secretResult.value = { title: t("users.newKeyTitle"), value: res.key };
    toast(t("users.keyCreated"), "success");
    await loadDetail();
  } catch (e) {
    toast(e.message, "error");
  } finally {
    busy.value = false;
  }
}

async function revokeApiKey(keyId) {
  if (!window.confirm(t("users.revokeKeyConfirm"))) return;
  await run(
    () => api(`/admin/api/users/${selectedId.value}/api-keys/${keyId}`, { method: "DELETE" }),
    t("users.keyRevoked"),
  );
}

async function toggleStatus() {
  const u = selected.value;
  if (!u) return;
  const next = u.status === "disabled" ? "active" : "disabled";
  if (next === "disabled" && !window.confirm(t("users.disableUserConfirm", { username: u.username }))) return;
  await run(
    () => api(`/admin/api/users/${u.id}`, { method: "PATCH", body: { status: next } }),
    t("users.userStatusUpdated", { status: enumLabel("status", next) }),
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
    t("users.quotaSaved"),
  );
}

async function revokeAdminSessions() {
  await run(
    () => api(`/admin/api/users/${selectedId.value}/sessions/revoke`, { method: "POST", body: {} }),
    t("users.adminSessionsRevoked"),
  );
}

async function deleteGatewaySessions() {
  if (!window.confirm(t("users.deleteGatewaySessionsConfirm"))) return;
  await run(
    () => api(`/admin/api/users/${selectedId.value}/sessions`, { method: "DELETE" }),
    t("users.gatewaySessionsDeleted"),
  );
}

async function copySecret() {
  if (!secretResult.value) return;
  try {
    await navigator.clipboard.writeText(secretResult.value.value);
    toast(t("users.copied"), "success");
  } catch {
    toast(t("users.clipboardUnavailable"), "error");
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
          <h2>{{ t("users.title") }}</h2>
          <div class="card-sub">{{ t("users.subtitle") }}</div>
        </div>
        <button class="btn small" :disabled="busy" @click="loadUsers">{{ t("common.refresh") }}</button>
      </div>
      <form class="form-row" @submit.prevent="createUser">
        <div class="field">
          <label>{{ t("users.newUsername") }}</label>
          <input
            v-model.trim="createForm.username"
            class="input"
            :placeholder="t('users.usernamePlaceholder')"
            required
          />
        </div>
        <div class="field">
          <label>{{ t("common.role") }}</label>
          <select v-model="createForm.role" class="input">
            <option value="user">{{ enumLabel("role", "user") }}</option>
            <option value="admin">{{ enumLabel("role", "admin") }}</option>
          </select>
        </div>
        <div class="field">
          <label>&nbsp;</label>
          <button class="btn primary" type="submit" :disabled="busy">{{ t("users.createInvite") }}</button>
        </div>
      </form>
      <div v-if="secretResult" class="secret-box" style="margin-top: 12px">
        <div>
          <strong>{{ secretResult.title }}</strong>
          <div class="mono" style="margin-top: 4px">{{ secretResult.value }}</div>
        </div>
        <button class="btn small" @click="copySecret">{{ t("common.copy") }}</button>
      </div>
      <div class="table-wrap" style="margin-top: 14px">
        <table>
          <thead>
            <tr>
              <th>{{ t("common.username") }}</th>
              <th>{{ t("common.role") }}</th>
              <th>{{ t("common.status") }}</th>
              <th class="num">{{ t("common.balance") }}</th>
              <th>{{ t("common.created") }}</th>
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
              <td>{{ enumLabel("role", u.role) }}</td>
              <td><span :class="statusClass(u.status)">{{ enumLabel("status", u.status) }}</span></td>
              <td class="num">{{ fmtMicros(u.wallet?.balance_micros, u.wallet?.currency) }}</td>
              <td class="nowrap">{{ fmtTime(u.created_at) }}</td>
            </tr>
            <tr v-if="!users.length">
              <td colspan="5" class="empty">{{ t("users.noUsers") }}</td>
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
          <button class="btn small" :disabled="busy" @click="regenerateInvite">{{ t("users.newInviteLink") }}</button>
          <button class="btn small" :disabled="busy" @click="toggleStatus">
            {{ selected.status === "disabled" ? t("users.enableUser") : t("users.disableUser") }}
          </button>
          <button class="btn small" :disabled="busy" @click="revokeAdminSessions">
            {{ t("users.revokeWebSessions") }}
          </button>
          <button class="btn small danger" :disabled="busy" @click="deleteGatewaySessions">
            {{ t("users.deleteGatewaySessions") }}
          </button>
        </div>
      </div>
      <div class="btn-row" style="margin-bottom: 12px">
        <button class="btn small" :class="{ primary: tab === 'overview' }" @click="tab = 'overview'">
          {{ t("users.tab.overview") }}
        </button>
        <button class="btn small" :class="{ primary: tab === 'ledger' }" @click="tab = 'ledger'">
          {{ t("users.tab.ledger") }}
        </button>
        <button class="btn small" :class="{ primary: tab === 'billing' }" @click="tab = 'billing'">
          {{ t("users.tab.billing") }}
        </button>
      </div>

      <div v-if="tab === 'overview'" class="grid">
        <dl class="kv">
          <dt>{{ t("common.status") }}</dt>
          <dd><span :class="statusClass(selected.status)">{{ enumLabel("status", selected.status) }}</span></dd>
          <dt>{{ t("common.role") }}</dt>
          <dd>{{ enumLabel("role", selected.role) }}</dd>
          <dt>{{ t("users.walletBalance") }}</dt>
          <dd>
            <strong>{{ fmtMicros(detail?.wallet?.balance_micros, detail?.wallet?.currency) }}</strong>
          </dd>
          <dt>{{ t("users.inviteExpires") }}</dt>
          <dd>{{ selected.invite_expires_at ? fmtTime(selected.invite_expires_at) : "-" }}</dd>
        </dl>

        <div class="card" style="box-shadow: none">
          <h3>{{ t("users.adjustWallet") }}</h3>
          <div class="card-sub">{{ t("users.adjustSubtitle") }}</div>
          <form class="form" style="margin-top: 10px" @submit.prevent="adjustWallet">
            <div class="form-row">
              <div class="field">
                <label>{{ t("users.amount") }}</label>
                <input
                  v-model="adjustForm.amount"
                  class="input"
                  inputmode="decimal"
                  :placeholder="t('users.amountPlaceholder')"
                  required
                />
              </div>
              <div class="field">
                <label>{{ t("users.idempotencyKeyOptional") }}</label>
                <input
                  v-model="adjustForm.idempotencyKey"
                  class="input"
                  :placeholder="t('users.idempotencyPlaceholder')"
                />
              </div>
              <div class="field">
                <label>{{ t("common.note") }}</label>
                <input v-model="adjustForm.note" class="input" :placeholder="t('users.notePlaceholder')" />
              </div>
            </div>
            <div>
              <button class="btn primary" type="submit" :disabled="busy">{{ t("users.applyAdjustment") }}</button>
            </div>
          </form>
        </div>

        <div class="card" style="box-shadow: none">
          <h3>{{ t("users.gatewayApiKeys") }}</h3>
          <div class="form-row" style="margin-top: 10px">
            <div class="field">
              <label>{{ t("common.label") }}</label>
              <input v-model="keyLabel" class="input" :placeholder="t('users.keyLabelPlaceholder')" />
            </div>
            <div class="field">
              <label>&nbsp;</label>
              <button class="btn" :disabled="busy" @click="createApiKey">{{ t("users.createApiKey") }}</button>
            </div>
          </div>
          <div class="table-wrap" style="margin-top: 10px">
            <table>
              <thead>
                <tr>
                  <th>{{ t("common.label") }}</th>
                  <th>{{ t("common.prefix") }}</th>
                  <th>{{ t("common.status") }}</th>
                  <th>{{ t("common.lastUsed") }}</th>
                  <th></th>
                </tr>
              </thead>
              <tbody>
                <tr v-for="k in detail?.api_keys || []" :key="k.id">
                  <td>{{ k.label }}</td>
                  <td class="mono">{{ k.prefix }}</td>
                  <td><span :class="statusClass(k.status)">{{ enumLabel("status", k.status) }}</span></td>
                  <td>{{ k.last_used_at ? fmtTime(k.last_used_at) : "-" }}</td>
                  <td>
                    <button v-if="k.status === 'active'" class="btn small danger" @click="revokeApiKey(k.id)">
                      {{ t("users.revoke") }}
                    </button>
                  </td>
                </tr>
                <tr v-if="!(detail?.api_keys || []).length">
                  <td colspan="5" class="empty">{{ t("users.noApiKeys") }}</td>
                </tr>
              </tbody>
            </table>
          </div>
        </div>

        <div class="card" style="box-shadow: none">
          <h3>{{ t("users.quotaPolicy") }}</h3>
          <div class="card-sub">{{ t("users.quotaSubtitle") }}</div>
          <div class="form-row" style="margin-top: 10px">
            <div class="field">
              <label>{{ t("users.maxConcurrent") }}</label>
              <input v-model.number="quotaForm.max_concurrent" type="number" min="1" class="input" />
            </div>
            <div class="field">
              <label>{{ t("users.maxRequestsPerMinute") }}</label>
              <input v-model.number="quotaForm.max_requests_per_minute" type="number" min="1" class="input" />
            </div>
            <div class="field">
              <label>&nbsp;</label>
              <button class="btn" :disabled="busy" @click="saveQuota">{{ t("users.saveQuota") }}</button>
            </div>
          </div>
        </div>
      </div>

      <div v-else-if="tab === 'ledger'" class="table-wrap">
        <table>
          <thead>
            <tr>
              <th>{{ t("common.time") }}</th>
              <th>{{ t("common.type") }}</th>
              <th class="num">{{ t("common.amount") }}</th>
              <th class="num">{{ t("common.balanceAfter") }}</th>
              <th>{{ t("common.idempotencyKey") }}</th>
              <th>{{ t("common.metadata") }}</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="e in ledger" :key="e.id">
              <td class="nowrap">{{ fmtTime(e.created_at) }}</td>
              <td>{{ enumLabel("ledgerType", e.type) }}</td>
              <td class="num">{{ fmtMicros(e.amount_micros, e.currency) }}</td>
              <td class="num">{{ fmtMicros(e.balance_after_micros, e.currency) }}</td>
              <td class="mono">{{ e.idempotency_key }}</td>
              <td class="mono">{{ JSON.stringify(e.metadata) }}</td>
            </tr>
            <tr v-if="!ledger.length">
              <td colspan="6" class="empty">{{ t("users.noLedger") }}</td>
            </tr>
          </tbody>
        </table>
      </div>

      <div v-else class="table-wrap">
        <table>
          <thead>
            <tr>
              <th>{{ t("common.time") }}</th>
              <th>{{ t("common.request") }}</th>
              <th class="num">{{ t("common.amount") }}</th>
              <th>{{ t("common.status") }}</th>
              <th>{{ t("common.metadata") }}</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="b in billing" :key="b.id">
              <td class="nowrap">{{ fmtTime(b.created_at) }}</td>
              <td class="mono">{{ b.request_id }}</td>
              <td class="num">{{ fmtMicros(b.amount_micros, b.currency) }}</td>
              <td><span :class="statusClass(b.status)">{{ enumLabel("status", b.status) }}</span></td>
              <td class="mono">{{ JSON.stringify(b.metadata) }}</td>
            </tr>
            <tr v-if="!billing.length">
              <td colspan="5" class="empty">{{ t("users.noBilling") }}</td>
            </tr>
          </tbody>
        </table>
      </div>
    </div>
  </div>
</template>
