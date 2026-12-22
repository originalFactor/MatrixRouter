<script setup>
import { onMounted, reactive, ref } from "vue";
import { api, fmtTime } from "../api.js";
import { enumLabel, t } from "../i18n.js";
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
    toast(t("audit.entityRequired"), "error");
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
    if (!versions.value.length) toast(t("audit.noVersionsFound"), "info");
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
          <h2>{{ t("audit.events") }}</h2>
          <div class="card-sub">{{ t("audit.eventsSubtitle") }}</div>
        </div>
        <button class="btn small" :disabled="loading" @click="loadAudit">{{ t("common.refresh") }}</button>
      </div>
      <div class="toolbar">
        <div class="field">
          <label>{{ t("audit.actionFilter") }}</label>
          <input v-model="filters.action" class="input" :placeholder="t('audit.actionPlaceholder')" />
        </div>
        <div class="field">
          <label>{{ t("common.limit") }}</label>
          <input v-model.number="filters.limit" type="number" min="1" max="500" class="input" />
        </div>
        <button class="btn" @click="loadAudit">{{ t("common.apply") }}</button>
      </div>
      <div class="table-wrap">
        <table>
          <thead>
            <tr>
              <th>{{ t("common.time") }}</th>
              <th>{{ t("common.actor") }}</th>
              <th>{{ t("common.action") }}</th>
              <th>{{ t("common.object") }}</th>
              <th class="num">{{ t("audit.configVersion") }}</th>
              <th>{{ t("common.detail") }}</th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="e in events" :key="e.id">
              <td class="nowrap">{{ fmtTime(e.created_at) }}</td>
              <td class="small">
                {{ enumLabel("role", e.actor_type) }}<span v-if="e.actor_id" class="mono"> · {{ e.actor_id }}</span>
              </td>
              <td><strong>{{ e.action }}</strong></td>
              <td class="mono small">{{ e.object_type }} · {{ e.object_id }}</td>
              <td class="num">{{ e.config_version ?? "-" }}</td>
              <td><pre class="inline-json" style="max-height: 120px">{{ JSON.stringify(e.detail, null, 2) }}</pre></td>
            </tr>
            <tr v-if="!events.length">
              <td colspan="6" class="empty">{{ t("audit.noEvents") }}</td>
            </tr>
          </tbody>
        </table>
      </div>
    </div>

    <div class="card">
      <div class="card-head">
        <div>
          <h2>{{ t("audit.versionHistory") }}</h2>
          <div class="card-sub">{{ t("audit.versionSubtitle") }}</div>
        </div>
      </div>
      <div class="toolbar">
        <div class="field">
          <label>{{ t("audit.entityType") }}</label>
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
          <label>{{ t("audit.entityId") }}</label>
          <input v-model="versionQuery.entity_id" class="input" :placeholder="t('audit.entityIdPlaceholder')" />
        </div>
        <button class="btn" :disabled="versionLoading" @click="loadVersions">{{ t("audit.loadVersions") }}</button>
      </div>
      <div class="table-wrap">
        <table>
          <thead>
            <tr>
              <th class="num">{{ t("audit.version") }}</th>
              <th>{{ t("common.created") }}</th>
              <th>{{ t("common.actor") }}</th>
              <th>{{ t("common.note") }}</th>
              <th>{{ t("audit.snapshot") }}</th>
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
              <td colspan="5" class="empty">{{ t("audit.noVersions") }}</td>
            </tr>
          </tbody>
        </table>
      </div>
    </div>
  </div>
</template>
