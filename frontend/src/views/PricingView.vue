<script setup>
import { onMounted, reactive, ref } from "vue";
import { api, fmtTime } from "../api.js";
import { t } from "../i18n.js";
import { toast } from "../store.js";

const versions = ref([]);
const busy = ref(false);

const FIELDS = [
  { key: "input_per_million_micros", labelKey: "pricing.field.inputPerMillion" },
  { key: "output_per_million_micros", labelKey: "pricing.field.outputPerMillion" },
  { key: "cache_read_per_million_micros", labelKey: "pricing.field.cacheReadPerMillion" },
  { key: "cache_write_per_million_micros", labelKey: "pricing.field.cacheWritePerMillion" },
  { key: "provider_input_per_million_micros", labelKey: "pricing.field.providerInputPerMillion" },
  { key: "provider_output_per_million_micros", labelKey: "pricing.field.providerOutputPerMillion" },
  { key: "provider_cache_read_per_million_micros", labelKey: "pricing.field.providerCacheReadPerMillion" },
];

function emptyForm() {
  return {
    id: "",
    model_pattern: "",
    provider: "",
    currency: "USD",
    effective_from: "",
    effective_to: "",
    input_per_million_micros: 0,
    output_per_million_micros: 0,
    cache_read_per_million_micros: 0,
    cache_write_per_million_micros: 0,
    provider_input_per_million_micros: 0,
    provider_output_per_million_micros: 0,
    provider_cache_read_per_million_micros: 0,
  };
}

const form = reactive(emptyForm());

async function load() {
  try {
    const res = await api("/admin/api/price-versions");
    versions.value = res.price_versions || [];
  } catch (e) {
    toast(e.message, "error");
  }
}

function reset() {
  Object.assign(form, emptyForm());
}

function edit(p) {
  Object.assign(form, emptyForm(), {
    ...p,
    provider: p.provider || "",
    effective_to: p.effective_to || "",
  });
}

async function save() {
  busy.value = true;
  try {
    const body = {
      model_pattern: form.model_pattern.trim(),
      provider: form.provider.trim(),
      currency: form.currency.trim() || "USD",
      effective_from: form.effective_from ? new Date(form.effective_from).toISOString() : new Date().toISOString(),
      effective_to: form.effective_to ? new Date(form.effective_to).toISOString() : "",
    };
    for (const f of FIELDS) body[f.key] = Math.round(Number(form[f.key]) || 0);
    if (!body.model_pattern) throw new Error(t("pricing.modelPatternRequired"));
    if (form.id) {
      await api(`/admin/api/price-versions/${form.id}`, { method: "PATCH", body });
      toast(t("pricing.updated"), "success");
    } else {
      await api("/admin/api/price-versions", { method: "POST", body });
      toast(t("pricing.created"), "success");
    }
    reset();
    await load();
  } catch (e) {
    toast(e.message, "error");
  } finally {
    busy.value = false;
  }
}

async function remove(p) {
  if (!window.confirm(t("pricing.deleteConfirm", { pattern: p.model_pattern }))) return;
  try {
    await api(`/admin/api/price-versions/${p.id}`, { method: "DELETE" });
    toast(t("pricing.deleted"), "success");
    if (form.id === p.id) reset();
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
          <h2>{{ t("pricing.title") }}</h2>
          <div class="card-sub">{{ t("pricing.subtitle") }}</div>
        </div>
        <button class="btn small" @click="reset">{{ t("pricing.new") }}</button>
      </div>
      <div class="table-wrap">
        <table>
          <thead>
            <tr>
              <th>{{ t("pricing.modelPattern") }}</th>
              <th>{{ t("pricing.provider") }}</th>
              <th class="num">{{ t("pricing.input") }}</th>
              <th class="num">{{ t("pricing.output") }}</th>
              <th class="num">{{ t("pricing.cacheRead") }}</th>
              <th class="num">{{ t("pricing.cacheWrite") }}</th>
              <th class="num">{{ t("pricing.provInput") }}</th>
              <th class="num">{{ t("pricing.provOutput") }}</th>
              <th>{{ t("pricing.effectiveFrom") }}</th>
              <th>{{ t("pricing.effectiveTo") }}</th>
              <th></th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="p in versions" :key="p.id" :class="{ selected: form.id === p.id }">
              <td class="mono"><strong>{{ p.model_pattern }}</strong></td>
              <td>{{ p.provider || "*" }}</td>
              <td class="num">{{ p.input_per_million_micros }}</td>
              <td class="num">{{ p.output_per_million_micros }}</td>
              <td class="num">{{ p.cache_read_per_million_micros }}</td>
              <td class="num">{{ p.cache_write_per_million_micros }}</td>
              <td class="num">{{ p.provider_input_per_million_micros }}</td>
              <td class="num">{{ p.provider_output_per_million_micros }}</td>
              <td class="nowrap">{{ fmtTime(p.effective_from) }}</td>
              <td class="nowrap">{{ p.effective_to ? fmtTime(p.effective_to) : t("pricing.open") }}</td>
              <td class="nowrap">
                <button class="btn small" @click="edit(p)">{{ t("common.edit") }}</button>
                <button class="btn small danger" @click="remove(p)">{{ t("common.delete") }}</button>
              </td>
            </tr>
            <tr v-if="!versions.length">
              <td colspan="11" class="empty">{{ t("pricing.empty") }}</td>
            </tr>
          </tbody>
        </table>
      </div>
    </div>

    <div class="card">
      <h2>{{ form.id ? t("pricing.editTitle") : t("pricing.createTitle") }}</h2>
      <form class="form" style="margin-top: 12px" @submit.prevent="save">
        <div class="form-row">
          <div class="field">
            <label>{{ t("pricing.modelPatternLabel") }}</label>
            <input
              v-model="form.model_pattern"
              class="input"
              :placeholder="t('pricing.modelPatternPlaceholder')"
              required
            />
          </div>
          <div class="field">
            <label>{{ t("pricing.providerLabel") }}</label>
            <input
              v-model="form.provider"
              class="input"
              :placeholder="t('pricing.providerPlaceholder')"
            />
          </div>
          <div class="field">
            <label>{{ t("pricing.currency") }}</label>
            <input v-model="form.currency" class="input" placeholder="USD" />
          </div>
          <div class="field">
            <label>{{ t("pricing.effectiveFrom") }}</label>
            <input v-model="form.effective_from" type="datetime-local" class="input" />
          </div>
          <div class="field">
            <label>{{ t("pricing.effectiveToOptional") }}</label>
            <input v-model="form.effective_to" type="datetime-local" class="input" />
          </div>
        </div>
        <div class="form-row">
          <div v-for="f in FIELDS" :key="f.key" class="field">
            <label>{{ t(f.labelKey) }}</label>
            <input v-model.number="form[f.key]" type="number" min="0" step="1" class="input" />
          </div>
        </div>
        <div class="btn-row">
          <button class="btn primary" type="submit" :disabled="busy">
            {{ form.id ? t("pricing.save") : t("pricing.create") }}
          </button>
          <button v-if="form.id" class="btn" type="button" @click="reset">{{ t("common.cancel") }}</button>
        </div>
      </form>
    </div>
  </div>
</template>
