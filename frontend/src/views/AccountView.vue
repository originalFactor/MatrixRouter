<script setup>
import { onMounted, ref } from "vue";
import { api, fmtMicros, fmtNumber, fmtTime, protocolLabel, statusClass } from "../api.js";
import { enumLabel, t } from "../i18n.js";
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
    toast(t("account.keyCreated"), "success");
    await load();
  } catch (e) {
    toast(e.message, "error");
  } finally {
    busy.value = false;
  }
}

async function revokeKey(k) {
  if (!window.confirm(t("account.revokeConfirm"))) return;
  try {
    await api(`/admin/api/me/api-keys/${k.id}`, { method: "DELETE" });
    toast(t("account.keyRevoked"), "success");
    await load();
  } catch (e) {
    toast(e.message, "error");
  }
}

async function deleteSession(s) {
  if (!window.confirm(t("account.deleteSessionConfirm"))) return;
  try {
    await api(`/admin/api/me/sessions/${s.id}`, { method: "DELETE" });
    toast(t("account.sessionDeleted"), "success");
    await load();
  } catch (e) {
    toast(e.message, "error");
  }
}

async function copySecret() {
  try {
    await navigator.clipboard.writeText(secretResult.value);
    toast(t("account.copied"), "success");
  } catch {
    toast(t("account.clipboardUnavailable"), "error");
  }
}

onMounted(load);
</script>

<template>
  <div v-if="me" class="grid">
    <div class="grid stats">
      <div class="stat">
        <div class="label">{{ t("common.account") }}</div>
        <div class="value" style="font-size: 18px">{{ me.user.username }}</div>
        <div class="hint">
          {{ enumLabel("role", me.user.role) }} ·
          <span :class="statusClass(me.user.status)">{{ enumLabel("status", me.user.status) }}</span>
        </div>
      </div>
      <div class="stat">
        <div class="label">{{ t("account.walletBalance") }}</div>
        <div class="value">{{ fmtMicros(me.wallet?.balance_micros, me.wallet?.currency) }}</div>
        <div class="hint">{{ t("account.prepaidHint") }}</div>
      </div>
      <div class="stat">
        <div class="label">{{ t("account.apiKeys") }}</div>
        <div class="value">{{ keys.filter((k) => k.status === "active").length }}</div>
        <div class="hint">{{ t("account.activeKeysHint") }}</div>
      </div>
      <div class="stat">
        <div class="label">{{ t("account.sessions") }}</div>
        <div class="value">{{ sessions.length }}</div>
        <div class="hint">{{ t("account.sessionsHint") }}</div>
      </div>
    </div>

    <div class="card">
      <div class="card-head">
        <div>
          <h2>{{ t("account.myApiKeys") }}</h2>
          <div class="card-sub">{{ t("account.keysUsageHint") }}</div>
        </div>
        <button class="btn small" @click="load">{{ t("common.refresh") }}</button>
      </div>
      <div class="form-row" style="margin-bottom: 10px">
        <div class="field">
          <label>{{ t("account.newKeyLabel") }}</label>
          <input v-model="keyLabel" class="input" :placeholder="t('account.keyLabelPlaceholder')" />
        </div>
        <div class="field">
          <label>&nbsp;</label>
          <button class="btn primary" :disabled="busy" @click="createKey">{{ t("account.createApiKey") }}</button>
        </div>
      </div>
      <div v-if="secretResult" class="secret-box">
        <div>
          <strong>{{ t("account.newKeyShownOnce") }}</strong>
          <div class="mono" style="margin-top: 4px">{{ secretResult }}</div>
        </div>
        <button class="btn small" @click="copySecret">{{ t("common.copy") }}</button>
      </div>
      <div class="table-wrap" style="margin-top: 10px">
        <table>
          <thead>
            <tr>
              <th>{{ t("common.label") }}</th>
              <th>{{ t("common.prefix") }}</th>
              <th>{{ t("common.status") }}</th>
              <th>{{ t("common.created") }}</th>
              <th>{{ t("common.lastUsed") }}</th>
              <th></th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="k in keys" :key="k.id">
              <td>{{ k.label }}</td>
              <td class="mono">{{ k.prefix }}</td>
              <td><span :class="statusClass(k.status)">{{ enumLabel("status", k.status) }}</span></td>
              <td class="nowrap">{{ fmtTime(k.created_at) }}</td>
              <td class="nowrap">{{ k.last_used_at ? fmtTime(k.last_used_at) : "-" }}</td>
              <td>
                <button v-if="k.status === 'active'" class="btn small danger" @click="revokeKey(k)">
                  {{ t("account.revoke") }}
                </button>
              </td>
            </tr>
            <tr v-if="!keys.length">
              <td colspan="6" class="empty">{{ t("account.noKeys") }}</td>
            </tr>
          </tbody>
        </table>
      </div>
    </div>

    <div class="card">
      <div class="btn-row" style="margin-bottom: 12px">
        <button class="btn small" :class="{ primary: tab === 'ledger' }" @click="tab = 'ledger'">
          {{ t("account.tab.ledger") }}
        </button>
        <button class="btn small" :class="{ primary: tab === 'billing' }" @click="tab = 'billing'">
          {{ t("account.tab.billing") }}
        </button>
        <button class="btn small" :class="{ primary: tab === 'usage' }" @click="tab = 'usage'">
          {{ t("account.tab.usage") }}
        </button>
        <button class="btn small" :class="{ primary: tab === 'requests' }" @click="tab = 'requests'">
          {{ t("account.tab.requests") }}
        </button>
        <button class="btn small" :class="{ primary: tab === 'sessions' }" @click="tab = 'sessions'">
          {{ t("account.tab.sessions") }}
        </button>
      </div>

      <div v-if="tab === 'ledger'" class="table-wrap">
        <table>
          <thead>
            <tr>
              <th>{{ t("common.time") }}</th>
              <th>{{ t("common.type") }}</th>
              <th class="num">{{ t("common.amount") }}</th>
              <th class="num">{{ t("common.balanceAfter") }}</th>
              <th>{{ t("common.request") }}</th>
              <th>{{ t("common.idempotencyKey") }}</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="e in ledger" :key="e.id">
              <td class="nowrap">{{ fmtTime(e.created_at) }}</td>
              <td>{{ enumLabel("ledgerType", e.type) }}</td>
              <td class="num">{{ fmtMicros(e.amount_micros, e.currency) }}</td>
              <td class="num">{{ fmtMicros(e.balance_after_micros, e.currency) }}</td>
              <td class="mono small">{{ e.request_id || "-" }}</td>
              <td class="mono small">{{ e.idempotency_key }}</td>
            </tr>
            <tr v-if="!ledger.length"><td colspan="6" class="empty">{{ t("account.noLedger") }}</td></tr>
          </tbody>
        </table>
      </div>

      <div v-else-if="tab === 'billing'" class="table-wrap">
        <table>
          <thead>
            <tr>
              <th>{{ t("common.time") }}</th>
              <th>{{ t("common.request") }}</th>
              <th class="num">{{ t("common.amount") }}</th>
              <th>{{ t("common.status") }}</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="b in billing" :key="b.id">
              <td class="nowrap">{{ fmtTime(b.created_at) }}</td>
              <td class="mono small">{{ b.request_id }}</td>
              <td class="num">{{ fmtMicros(b.amount_micros, b.currency) }}</td>
              <td><span :class="statusClass(b.status)">{{ enumLabel("status", b.status) }}</span></td>
            </tr>
            <tr v-if="!billing.length"><td colspan="4" class="empty">{{ t("account.noBilling") }}</td></tr>
          </tbody>
        </table>
      </div>

      <div v-else-if="tab === 'usage'" class="table-wrap">
        <table>
          <thead>
            <tr>
              <th>{{ t("common.time") }}</th>
              <th>{{ t("common.request") }}</th>
              <th>{{ t("common.source") }}</th>
              <th class="num">{{ t("account.prompt") }}</th>
              <th class="num">{{ t("account.completion") }}</th>
              <th class="num">{{ t("account.total") }}</th>
              <th class="num">{{ t("account.providerCost") }}</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="u in usage" :key="u.id">
              <td class="nowrap">{{ fmtTime(u.created_at) }}</td>
              <td class="mono small">{{ u.request_id }}</td>
              <td>{{ enumLabel("usageSource", u.usage_source) }}</td>
              <td class="num">{{ fmtNumber(u.prompt_tokens) }}</td>
              <td class="num">{{ fmtNumber(u.completion_tokens) }}</td>
              <td class="num">{{ fmtNumber(u.total_tokens) }}</td>
              <td class="num">{{ fmtMicros(u.provider_cost_micros, u.currency) }}</td>
            </tr>
            <tr v-if="!usage.length"><td colspan="7" class="empty">{{ t("account.noUsage") }}</td></tr>
          </tbody>
        </table>
      </div>

      <div v-else-if="tab === 'requests'" class="table-wrap">
        <table>
          <thead>
            <tr>
              <th>{{ t("common.time") }}</th>
              <th>{{ t("common.request") }}</th>
              <th>{{ t("common.model") }}</th>
              <th>{{ t("common.protocol") }}</th>
              <th>{{ t("common.status") }}</th>
              <th>{{ t("account.finish") }}</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="r in requests" :key="r.id">
              <td class="nowrap">{{ fmtTime(r.created_at) }}</td>
              <td class="mono small">{{ r.id.slice(0, 8) }}…</td>
              <td>{{ r.model }}</td>
              <td>{{ protocolLabel(r.protocol) }}</td>
              <td><span :class="statusClass(r.status)">{{ enumLabel("status", r.status) }}</span></td>
              <td>{{ r.finish_reason || "-" }}</td>
            </tr>
            <tr v-if="!requests.length"><td colspan="6" class="empty">{{ t("account.noRequests") }}</td></tr>
          </tbody>
        </table>
      </div>

      <div v-else class="table-wrap">
        <table>
          <thead>
            <tr>
              <th>{{ t("common.updated") }}</th>
              <th>{{ t("account.session") }}</th>
              <th>{{ t("common.protocol") }}</th>
              <th>{{ t("common.model") }}</th>
              <th>{{ t("common.title") }}</th>
              <th>{{ t("common.expires") }}</th>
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
              <td><button class="btn small danger" @click="deleteSession(s)">{{ t("common.delete") }}</button></td>
            </tr>
            <tr v-if="!sessions.length"><td colspan="7" class="empty">{{ t("account.noSessionsStored") }}</td></tr>
          </tbody>
        </table>
      </div>
    </div>
  </div>
  <div v-else class="empty">{{ t("account.loading") }}</div>
</template>
