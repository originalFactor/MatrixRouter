<script setup>
import { onMounted, reactive, ref } from "vue";
import { api, fmtMicros, fmtNumber, fmtTime, protocolLabel, statusClass } from "../api.js";
import { enumLabel, t, yesNo } from "../i18n.js";
import { toast } from "../store.js";

const requests = ref([]);
const filters = reactive({ status: "", user_id: "", limit: 100 });
const selected = ref(null);
const detail = ref(null);
const loading = ref(false);

async function load() {
  loading.value = true;
  try {
    const params = new URLSearchParams({ limit: String(filters.limit) });
    if (filters.status) params.set("status", filters.status);
    if (filters.user_id.trim()) params.set("user_id", filters.user_id.trim());
    const res = await api(`/admin/api/requests?${params.toString()}`);
    requests.value = res.requests || [];
  } catch (e) {
    toast(e.message, "error");
  } finally {
    loading.value = false;
  }
}

async function open(id) {
  selected.value = id;
  try {
    detail.value = await api(`/admin/api/requests/${id}`);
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
          <h2>{{ t("requests.title") }}</h2>
          <div class="card-sub">{{ t("requests.subtitle") }}</div>
        </div>
        <button class="btn small" :disabled="loading" @click="load">{{ t("common.refresh") }}</button>
      </div>
      <div class="toolbar">
        <div class="field">
          <label>{{ t("common.status") }}</label>
          <select v-model="filters.status" class="input">
            <option value="">{{ t("common.all") }}</option>
            <option value="pending">{{ enumLabel("status", "pending") }}</option>
            <option value="succeeded">{{ enumLabel("status", "succeeded") }}</option>
            <option value="failed">{{ enumLabel("status", "failed") }}</option>
            <option value="cancelled">{{ enumLabel("status", "cancelled") }}</option>
            <option value="partial">{{ enumLabel("status", "partial") }}</option>
          </select>
        </div>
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
              <th>{{ t("requests.created") }}</th>
              <th>{{ t("common.request") }}</th>
              <th>{{ t("common.user") }}</th>
              <th>{{ t("common.model") }}</th>
              <th>{{ t("common.protocol") }}</th>
              <th>{{ t("common.status") }}</th>
              <th>{{ t("common.http") }}</th>
              <th>{{ t("requests.finish") }}</th>
              <th>{{ t("requests.committed") }}</th>
            </tr>
          </thead>
          <tbody>
            <tr
              v-for="r in requests"
              :key="r.id"
              class="clickable"
              :class="{ selected: selected === r.id }"
              @click="open(r.id)"
            >
              <td class="nowrap">{{ fmtTime(r.created_at) }}</td>
              <td class="mono">{{ r.id.slice(0, 8) }}…</td>
              <td class="mono">{{ r.user_id.slice(0, 8) }}…</td>
              <td>{{ r.model }}</td>
              <td>
                {{ protocolLabel(r.protocol) }}
                <span v-if="r.upstream_protocol && r.upstream_protocol !== r.protocol" class="muted small">
                  → {{ protocolLabel(r.upstream_protocol) }}
                </span>
              </td>
              <td><span :class="statusClass(r.status)">{{ enumLabel("status", r.status) }}</span></td>
              <td class="num">{{ r.client_status_code || "-" }}</td>
              <td>{{ r.finish_reason || "-" }}</td>
              <td>{{ yesNo(r.committed) }}</td>
            </tr>
            <tr v-if="!requests.length">
              <td colspan="9" class="empty">{{ t("requests.noMatch") }}</td>
            </tr>
          </tbody>
        </table>
      </div>
    </div>

    <div v-if="detail" class="card">
      <div class="card-head">
        <div>
          <h2>{{ t("requests.detailTitle") }}</h2>
          <div class="card-sub mono">{{ detail.request.id }}</div>
        </div>
        <span :class="statusClass(detail.request.status)">{{ enumLabel("status", detail.request.status) }}</span>
      </div>
      <dl class="kv">
        <dt>{{ t("requests.userCredential") }}</dt>
        <dd class="mono">{{ detail.request.user_id }} / {{ detail.request.credential_id }}</dd>
        <dt>{{ t("requests.session") }}</dt>
        <dd class="mono">{{ detail.request.session_id || "-" }}</dd>
        <dt>{{ t("common.model") }}</dt>
        <dd>{{ detail.request.model }} ({{ protocolLabel(detail.request.protocol) }} → {{ protocolLabel(detail.request.upstream_protocol) }})</dd>
        <dt>{{ t("requests.stream") }}</dt>
        <dd>{{ yesNo(detail.request.is_stream) }}</dd>
        <dt>{{ t("requests.traceId") }}</dt>
        <dd class="mono">{{ detail.request.trace_id }}</dd>
        <dt>{{ t("requests.routePolicy") }}</dt>
        <dd class="mono">{{ detail.request.route_policy_id || "-" }}</dd>
        <dt>{{ t("requests.priceVersion") }}</dt>
        <dd class="mono">{{ detail.request.price_version_id || "-" }}</dd>
        <dt>{{ t("common.provider") }}</dt>
        <dd class="mono">
          {{ t("requests.providerSummary", {
            template: detail.request.provider_template_id || "-",
            account: detail.request.provider_account_id || "-",
            key: detail.request.provider_key_id || "-",
          }) }}
        </dd>
        <dt>{{ t("common.error") }}</dt>
        <dd>
          <span v-if="detail.request.error_category" class="badge bad">{{ detail.request.error_category }}</span>
          {{ detail.request.error_message || "-" }}
        </dd>
        <dt>{{ t("requests.startedFinished") }}</dt>
        <dd>{{ fmtTime(detail.request.started_at) }} → {{ fmtTime(detail.request.finished_at) }}</dd>
      </dl>

      <h3 style="margin-top: 16px">{{ t("requests.attempts") }}</h3>
      <div class="table-wrap" style="margin-top: 8px">
        <table>
          <thead>
            <tr>
              <th class="num">#</th>
              <th>{{ t("common.status") }}</th>
              <th>{{ t("common.provider") }}</th>
              <th>{{ t("common.model") }}</th>
              <th>{{ t("common.upstream") }}</th>
              <th class="num">{{ t("common.http") }}</th>
              <th>{{ t("common.error") }}</th>
              <th>{{ t("requests.committed") }}</th>
              <th>{{ t("common.started") }}</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="a in detail.attempts || []" :key="a.id">
              <td class="num">{{ a.attempt_no }}</td>
              <td><span :class="statusClass(a.status)">{{ enumLabel("status", a.status) }}</span></td>
              <td class="mono">{{ (a.provider_account_id || "-").slice(0, 8) }} / {{ (a.provider_key_id || "-").slice(0, 8) }}</td>
              <td>{{ a.model }}</td>
              <td>{{ protocolLabel(a.upstream_protocol) }}</td>
              <td class="num">{{ a.http_status || "-" }}</td>
              <td class="small">{{ a.error_category }} {{ a.error_message }}</td>
              <td>{{ yesNo(a.committed) }}</td>
              <td class="nowrap">{{ fmtTime(a.started_at) }}</td>
            </tr>
            <tr v-if="!(detail.attempts || []).length">
              <td colspan="9" class="empty">{{ t("requests.noAttempts") }}</td>
            </tr>
          </tbody>
        </table>
      </div>

      <div class="grid two" style="margin-top: 16px">
        <div>
          <h3>{{ t("requests.usageTitle") }}</h3>
          <dl v-if="detail.usage" class="kv" style="margin-top: 8px">
            <dt>{{ t("common.source") }}</dt>
            <dd>{{ enumLabel("usageSource", detail.usage.usage_source) }}</dd>
            <dt>{{ t("requests.tokens") }}</dt>
            <dd>
              {{ t("requests.tokensSummary", {
                prompt: fmtNumber(detail.usage.prompt_tokens),
                completion: fmtNumber(detail.usage.completion_tokens),
                total: fmtNumber(detail.usage.total_tokens),
              }) }}
            </dd>
            <dt>{{ t("requests.cacheReasoning") }}</dt>
            <dd>
              {{ t("requests.cacheReasoningSummary", {
                read: fmtNumber(detail.usage.cache_read_tokens),
                write: fmtNumber(detail.usage.cache_write_tokens),
                reasoning: fmtNumber(detail.usage.reasoning_tokens),
              }) }}
            </dd>
            <dt>{{ t("requests.providerCost") }}</dt>
            <dd>{{ fmtMicros(detail.usage.provider_cost_micros) }}</dd>
            <dt>{{ t("requests.priceVersion") }}</dt>
            <dd class="mono">{{ detail.usage.price_version_id || "-" }}</dd>
          </dl>
          <div v-else class="empty">{{ t("requests.noUsage") }}</div>
        </div>
        <div>
          <h3>{{ t("requests.billingTitle") }}</h3>
          <dl v-if="detail.billing" class="kv" style="margin-top: 8px">
            <dt>{{ t("common.status") }}</dt>
            <dd><span :class="statusClass(detail.billing.status)">{{ enumLabel("status", detail.billing.status) }}</span></dd>
            <dt>{{ t("common.amount") }}</dt>
            <dd><strong>{{ fmtMicros(detail.billing.amount_micros, detail.billing.currency) }}</strong></dd>
            <dt>{{ t("requests.priceVersion") }}</dt>
            <dd class="mono">{{ detail.billing.price_version_id || "-" }}</dd>
            <dt>{{ t("common.created") }}</dt>
            <dd>{{ fmtTime(detail.billing.created_at) }}</dd>
          </dl>
          <div v-else class="empty">{{ t("requests.noBilling") }}</div>
        </div>
      </div>

      <details style="margin-top: 16px">
        <summary class="muted small">{{ t("requests.rawJson") }}</summary>
        <pre class="inline-json" style="margin-top: 8px">{{ JSON.stringify(detail, null, 2) }}</pre>
      </details>
    </div>
  </div>
</template>
