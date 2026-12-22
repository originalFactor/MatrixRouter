<script setup>
import { onMounted, reactive, ref } from "vue";
import { api, fmtTime } from "../api.js";
import { toast } from "../store.js";

const events = ref([]);
const filters = reactive({ action: "", limit: 200 });
const loading = ref(false);

const versionQuery = reactive({ entity_type: "", entity_id: "" });
const versions = ref([]);
const versionLoading = ref(false);

async function loadAudit() {
  loading.value = true;
  try {
    const params = new URLSearchParams({ limit: String(filters.limit) });
    if (filters.action.trim()) params.set("action", filters.action.trim());
    const res = await api(`/admin/api/audit?${params.toString()}`);
    events.value = res.events || [];
  } catch (e) {
    toast(e.message, "error");
  } finally {
    loading.value = false;
  }
}

async function loadVersions() {
  if (!versionQuery.entity_type.trim() || !versionQuery.entity_id.trim()) {
    toast("Enter both entity type and entity ID (e.g. provider_account, <account-id>).", "error");
    return;
  }
  versionLoading.value = true;
  try {
    const params = new URLSearchParams({
      entity_type: versionQuery.entity_type.trim(),
      entity_id: versionQuery.entity_id.trim(),
    });
    const res = await api(`/admin/api/config-versions?${params.toString()}`);
    versions.value = res.versions || [];
    if (!versions.value.length) toast("No config versions found for that entity.", "info");
  } catch (e) {
    toast(e.message, "error");
  } finally {
    versionLoading.value = false;
  }
}

onMounted(loadAudit);
</script>

<template>
  <div class="grid">
    <div class="card">
      <div class="card-head">
        <div>
          <h2>Audit events</h2>
          <div class="card-sub">
            Authentication, wallet, key and configuration changes. Secrets and full API keys are never written to audit
            details.
          </div>
        </div>
        <button class="btn small" :disabled="loading" @click="loadAudit">Refresh</button>
      </div>
      <div class="toolbar">
        <div class="field">
          <label>Action filter</label>
          <input v-model="filters.action" class="input" placeholder="e.g. wallet_adjusted" />
        </div>
        <div class="field">
          <label>Limit</label>
          <input v-model.number="filters.limit" type="number" min="1" max="500" class="input" />
        </div>
        <button class="btn" @click="loadAudit">Apply</button>
      </div>
      <div class="table-wrap">
        <table>
          <thead>
            <tr>
              <th>Time</th>
              <th>Actor</th>
              <th>Action</th>
              <th>Object</th>
              <th class="num">Config ver.</th>
              <th>Detail</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="e in events" :key="e.id">
              <td class="nowrap">{{ fmtTime(e.created_at) }}</td>
              <td class="small">{{ e.actor_type }}<span v-if="e.actor_id" class="mono"> · {{ e.actor_id }}</span></td>
              <td><strong>{{ e.action }}</strong></td>
              <td class="mono small">{{ e.object_type }} · {{ e.object_id }}</td>
              <td class="num">{{ e.config_version ?? "-" }}</td>
              <td><pre class="inline-json" style="max-height: 120px">{{ JSON.stringify(e.detail, null, 2) }}</pre></td>
            </tr>
            <tr v-if="!events.length">
              <td colspan="6" class="empty">No audit events match.</td>
            </tr>
          </tbody>
        </table>
      </div>
    </div>

    <div class="card">
      <div class="card-head">
        <div>
          <h2>Configuration version history</h2>
          <div class="card-sub">
            Snapshots for provider templates, provider accounts, routing policies, price versions and quota policies.
          </div>
        </div>
      </div>
      <div class="toolbar">
        <div class="field">
          <label>Entity type</label>
          <input
            v-model="versionQuery.entity_type"
            class="input"
            placeholder="provider_account"
            list="entity-types"
          />
          <datalist id="entity-types">
            <option value="provider_template"></option>
            <option value="provider_account"></option>
            <option value="routing_policy"></option>
            <option value="price_version"></option>
            <option value="quota_policy"></option>
          </datalist>
        </div>
        <div class="field">
          <label>Entity ID</label>
          <input v-model="versionQuery.entity_id" class="input" placeholder="uuid" />
        </div>
        <button class="btn" :disabled="versionLoading" @click="loadVersions">Load versions</button>
      </div>
      <div class="table-wrap">
        <table>
          <thead>
            <tr>
              <th class="num">Version</th>
              <th>Created</th>
              <th>Actor</th>
              <th>Note</th>
              <th>Snapshot</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="v in versions" :key="v.id">
              <td class="num">{{ v.config_version }}</td>
              <td class="nowrap">{{ fmtTime(v.created_at) }}</td>
              <td class="mono small">{{ v.actor_id }}</td>
              <td>{{ v.note || "-" }}</td>
              <td><pre class="inline-json">{{ JSON.stringify(v.snapshot, null, 2) }}</pre></td>
            </tr>
            <tr v-if="!versions.length">
              <td colspan="5" class="empty">Enter an entity to inspect its configuration snapshots.</td>
            </tr>
          </tbody>
        </table>
      </div>
    </div>
  </div>
</template>
