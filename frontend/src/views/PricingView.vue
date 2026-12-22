<script setup>
import { onMounted, reactive, ref } from "vue";
import { api, fmtTime } from "../api.js";
import { toast } from "../store.js";

const versions = ref([]);
const busy = ref(false);

const FIELDS = [
  { key: "input_per_million_micros", label: "Input / 1M tokens (micros)" },
  { key: "output_per_million_micros", label: "Output / 1M tokens (micros)" },
  { key: "cache_read_per_million_micros", label: "Cache read / 1M tokens (micros)" },
  { key: "cache_write_per_million_micros", label: "Cache write / 1M tokens (micros)" },
  { key: "provider_input_per_million_micros", label: "Provider cost input / 1M (micros)" },
  { key: "provider_output_per_million_micros", label: "Provider cost output / 1M (micros)" },
  { key: "provider_cache_read_per_million_micros", label: "Provider cost cache read / 1M (micros)" },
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
    if (!body.model_pattern) throw new Error("Model pattern is required");
    if (form.id) {
      await api(`/admin/api/price-versions/${form.id}`, { method: "PATCH", body });
      toast("Price version updated", "success");
    } else {
      await api("/admin/api/price-versions", { method: "POST", body });
      toast("Price version created", "success");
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
  if (!window.confirm(`Delete price version for "${p.model_pattern}"?`)) return;
  try {
    await api(`/admin/api/price-versions/${p.id}`, { method: "DELETE" });
    toast("Price version deleted", "success");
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
          <h2>Price versions</h2>
          <div class="card-sub">
            Amounts are integer micros per 1,000,000 tokens (1 USD = 1,000,000 micros). Effective windows are
            evaluated at request admission.
          </div>
        </div>
        <button class="btn small" @click="reset">New price version</button>
      </div>
      <div class="table-wrap">
        <table>
          <thead>
            <tr>
              <th>Model pattern</th>
              <th>Provider</th>
              <th class="num">Input</th>
              <th class="num">Output</th>
              <th class="num">Cache read</th>
              <th class="num">Cache write</th>
              <th class="num">Prov. input</th>
              <th class="num">Prov. output</th>
              <th>Effective from</th>
              <th>Effective to</th>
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
              <td class="nowrap">{{ p.effective_to ? fmtTime(p.effective_to) : "open" }}</td>
              <td class="nowrap">
                <button class="btn small" @click="edit(p)">Edit</button>
                <button class="btn small danger" @click="remove(p)">Delete</button>
              </td>
            </tr>
            <tr v-if="!versions.length">
              <td colspan="11" class="empty">No price versions configured; requests will be rejected as unpriced.</td>
            </tr>
          </tbody>
        </table>
      </div>
    </div>

    <div class="card">
      <h2>{{ form.id ? "Edit price version" : "Create price version" }}</h2>
      <form class="form" style="margin-top: 12px" @submit.prevent="save">
        <div class="form-row">
          <div class="field">
            <label>Model pattern (glob or exact)</label>
            <input v-model="form.model_pattern" class="input" placeholder="gpt-4o-mini" required />
          </div>
          <div class="field">
            <label>Provider (optional exact match)</label>
            <input v-model="form.provider" class="input" placeholder="provider name (blank = any)" />
          </div>
          <div class="field">
            <label>Currency</label>
            <input v-model="form.currency" class="input" placeholder="USD" />
          </div>
          <div class="field">
            <label>Effective from</label>
            <input v-model="form.effective_from" type="datetime-local" class="input" />
          </div>
          <div class="field">
            <label>Effective to (optional)</label>
            <input v-model="form.effective_to" type="datetime-local" class="input" />
          </div>
        </div>
        <div class="form-row">
          <div v-for="f in FIELDS" :key="f.key" class="field">
            <label>{{ f.label }}</label>
            <input v-model.number="form[f.key]" type="number" min="0" step="1" class="input" />
          </div>
        </div>
        <div class="btn-row">
          <button class="btn primary" type="submit" :disabled="busy">
            {{ form.id ? "Save price version" : "Create price version" }}
          </button>
          <button v-if="form.id" class="btn" type="button" @click="reset">Cancel</button>
        </div>
      </form>
    </div>
  </div>
</template>
