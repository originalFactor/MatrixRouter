<script setup>
import { onMounted, reactive, ref } from "vue";
import { api, fmtMicros, fmtNumber, fmtTime, protocolLabel, statusClass } from "../api.js";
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
          <h2>Requests</h2>
          <div class="card-sub">Gateway request records with attempts, usage and billing detail</div>
        </div>
        <button class="btn small" :disabled="loading" @click="load">Refresh</button>
      </div>
      <div class="toolbar">
        <div class="field">
          <label>Status</label>
          <select v-model="filters.status" class="input">
            <option value="">all</option>
            <option value="pending">pending</option>
            <option value="succeeded">succeeded</option>
            <option value="failed">failed</option>
            <option value="cancelled">cancelled</option>
            <option value="partial">partial</option>
          </select>
        </div>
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
              <th>Created</th>
              <th>Request</th>
              <th>User</th>
              <th>Model</th>
              <th>Protocol</th>
              <th>Status</th>
              <th>HTTP</th>
              <th>Finish</th>
              <th>Committed</th>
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
              <td><span :class="statusClass(r.status)">{{ r.status }}</span></td>
              <td class="num">{{ r.client_status_code || "-" }}</td>
              <td>{{ r.finish_reason || "-" }}</td>
              <td>{{ r.committed ? "yes" : "no" }}</td>
            </tr>
            <tr v-if="!requests.length">
              <td colspan="9" class="empty">No requests match the filters.</td>
            </tr>
          </tbody>
        </table>
      </div>
    </div>

    <div v-if="detail" class="card">
      <div class="card-head">
        <div>
          <h2>Request detail</h2>
          <div class="card-sub mono">{{ detail.request.id }}</div>
        </div>
        <span :class="statusClass(detail.request.status)">{{ detail.request.status }}</span>
      </div>
      <dl class="kv">
        <dt>User / credential</dt>
        <dd class="mono">{{ detail.request.user_id }} / {{ detail.request.credential_id }}</dd>
        <dt>Session</dt>
        <dd class="mono">{{ detail.request.session_id || "-" }}</dd>
        <dt>Model</dt>
        <dd>{{ detail.request.model }} ({{ protocolLabel(detail.request.protocol) }} → {{ protocolLabel(detail.request.upstream_protocol) }})</dd>
        <dt>Stream</dt>
        <dd>{{ detail.request.is_stream ? "yes" : "no" }}</dd>
        <dt>Trace ID</dt>
        <dd class="mono">{{ detail.request.trace_id }}</dd>
        <dt>Route policy</dt>
        <dd class="mono">{{ detail.request.route_policy_id || "-" }}</dd>
        <dt>Price version</dt>
        <dd class="mono">{{ detail.request.price_version_id || "-" }}</dd>
        <dt>Provider</dt>
        <dd class="mono">
          template {{ detail.request.provider_template_id || "-" }} · account {{ detail.request.provider_account_id || "-" }} · key {{ detail.request.provider_key_id || "-" }}
        </dd>
        <dt>Error</dt>
        <dd>
          <span v-if="detail.request.error_category" class="badge bad">{{ detail.request.error_category }}</span>
          {{ detail.request.error_message || "-" }}
        </dd>
        <dt>Started / finished</dt>
        <dd>{{ fmtTime(detail.request.started_at) }} → {{ fmtTime(detail.request.finished_at) }}</dd>
      </dl>

      <h3 style="margin-top: 16px">Attempts</h3>
      <div class="table-wrap" style="margin-top: 8px">
        <table>
          <thead>
            <tr>
              <th class="num">#</th>
              <th>Status</th>
              <th>Provider</th>
              <th>Model</th>
              <th>Upstream</th>
              <th class="num">HTTP</th>
              <th>Error</th>
              <th>Committed</th>
              <th>Started</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="a in detail.attempts || []" :key="a.id">
              <td class="num">{{ a.attempt_no }}</td>
              <td><span :class="statusClass(a.status)">{{ a.status }}</span></td>
              <td class="mono">{{ (a.provider_account_id || "-").slice(0, 8) }} / {{ (a.provider_key_id || "-").slice(0, 8) }}</td>
              <td>{{ a.model }}</td>
              <td>{{ protocolLabel(a.upstream_protocol) }}</td>
              <td class="num">{{ a.http_status || "-" }}</td>
              <td class="small">{{ a.error_category }} {{ a.error_message }}</td>
              <td>{{ a.committed ? "yes" : "no" }}</td>
              <td class="nowrap">{{ fmtTime(a.started_at) }}</td>
            </tr>
            <tr v-if="!(detail.attempts || []).length">
              <td colspan="9" class="empty">No attempts recorded.</td>
            </tr>
          </tbody>
        </table>
      </div>

      <div class="grid two" style="margin-top: 16px">
        <div>
          <h3>Usage</h3>
          <dl v-if="detail.usage" class="kv" style="margin-top: 8px">
            <dt>Source</dt>
            <dd>{{ detail.usage.usage_source }}</dd>
            <dt>Tokens</dt>
            <dd>
              prompt {{ fmtNumber(detail.usage.prompt_tokens) }} · completion
              {{ fmtNumber(detail.usage.completion_tokens) }} · total {{ fmtNumber(detail.usage.total_tokens) }}
            </dd>
            <dt>Cache / reasoning</dt>
            <dd>
              read {{ fmtNumber(detail.usage.cache_read_tokens) }} · write
              {{ fmtNumber(detail.usage.cache_write_tokens) }} · reasoning {{ fmtNumber(detail.usage.reasoning_tokens) }}
            </dd>
            <dt>Provider cost</dt>
            <dd>{{ fmtMicros(detail.usage.provider_cost_micros) }}</dd>
            <dt>Price version</dt>
            <dd class="mono">{{ detail.usage.price_version_id || "-" }}</dd>
          </dl>
          <div v-else class="empty">No usage record.</div>
        </div>
        <div>
          <h3>Billing</h3>
          <dl v-if="detail.billing" class="kv" style="margin-top: 8px">
            <dt>Status</dt>
            <dd><span :class="statusClass(detail.billing.status)">{{ detail.billing.status }}</span></dd>
            <dt>Amount</dt>
            <dd><strong>{{ fmtMicros(detail.billing.amount_micros, detail.billing.currency) }}</strong></dd>
            <dt>Price version</dt>
            <dd class="mono">{{ detail.billing.price_version_id || "-" }}</dd>
            <dt>Created</dt>
            <dd>{{ fmtTime(detail.billing.created_at) }}</dd>
          </dl>
          <div v-else class="empty">No billing record.</div>
        </div>
      </div>

      <details style="margin-top: 16px">
        <summary class="muted small">Raw request / usage JSON</summary>
        <pre class="inline-json" style="margin-top: 8px">{{ JSON.stringify(detail, null, 2) }}</pre>
      </details>
    </div>
  </div>
</template>
