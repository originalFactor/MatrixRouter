<script setup>
import { onMounted, reactive, ref } from "vue";
import { api, fmtTime, parseJsonText, statusClass } from "../api.js";
import { enumLabel, t, yesNo } from "../i18n.js";
import { toast } from "../store.js";

const policies = ref([]);
const busy = ref(false);
const form = reactive({
  id: "",
  name: "",
  scope: "global",
  user_id: "",
  model_pattern: "*",
  strategy: "priority_weighted",
  max_attempts: 3,
  config: "{}",
  enabled: true,
});

async function load() {
  try {
    const res = await api("/admin/api/routing-policies");
    policies.value = res.policies || [];
  } catch (e) {
    toast(e.message, "error");
  }
}

function reset() {
  Object.assign(form, {
    id: "",
    name: "",
    scope: "global",
    user_id: "",
    model_pattern: "*",
    strategy: "priority_weighted",
    max_attempts: 3,
    config: "{}",
    enabled: true,
  });
}

function edit(p) {
  Object.assign(form, {
    id: p.id,
    name: p.name,
    scope: p.scope,
    user_id: p.user_id || "",
    model_pattern: p.model_pattern || "*",
    strategy: p.strategy,
    max_attempts: p.max_attempts,
    config: JSON.stringify(p.config || {}, null, 2),
    enabled: p.enabled,
  });
}

async function save() {
  busy.value = true;
  try {
    const body = {
      name: form.name.trim(),
      scope: form.scope,
      user_id: form.scope === "user" || form.scope === "user_model" ? form.user_id.trim() : "",
      model_pattern: form.scope === "model" || form.scope === "user_model" ? form.model_pattern.trim() : "*",
      strategy: form.strategy,
      max_attempts: Number(form.max_attempts),
      config: parseJsonText(form.config, {}),
      enabled: Boolean(form.enabled),
    };
    if (!body.name) throw new Error(t("routing.nameRequired"));
    if (form.id) {
      await api(`/admin/api/routing-policies/${form.id}`, { method: "PATCH", body });
      toast(t("routing.updated"), "success");
    } else {
      await api("/admin/api/routing-policies", { method: "POST", body });
      toast(t("routing.created"), "success");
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
  if (!window.confirm(t("routing.deleteConfirm", { name: p.name }))) return;
  try {
    await api(`/admin/api/routing-policies/${p.id}`, { method: "DELETE" });
    toast(t("routing.deleted"), "success");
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
          <h2>{{ t("routing.title") }}</h2>
          <div class="card-sub">{{ t("routing.subtitle") }}</div>
        </div>
        <button class="btn small" @click="reset">{{ t("routing.newPolicy") }}</button>
      </div>
      <div class="table-wrap">
        <table>
          <thead>
            <tr>
              <th>{{ t("common.name") }}</th>
              <th>{{ t("routing.scope") }}</th>
              <th>{{ t("common.userId") }}</th>
              <th>{{ t("routing.modelPattern") }}</th>
              <th>{{ t("routing.strategy") }}</th>
              <th class="num">{{ t("routing.maxAttempts") }}</th>
              <th>{{ t("common.enabled") }}</th>
              <th>{{ t("common.updated") }}</th>
              <th></th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="p in policies" :key="p.id" :class="{ selected: form.id === p.id }">
              <td><strong>{{ p.name }}</strong></td>
              <td>{{ enumLabel("scope", p.scope) }}</td>
              <td class="mono">{{ p.user_id || "-" }}</td>
              <td class="mono">{{ p.model_pattern }}</td>
              <td>{{ enumLabel("strategy", p.strategy) }}</td>
              <td class="num">{{ p.max_attempts }}</td>
              <td>
                <span :class="statusClass(p.enabled ? 'active' : 'disabled')">{{ yesNo(p.enabled) }}</span>
              </td>
              <td class="nowrap">{{ fmtTime(p.updated_at) }}</td>
              <td class="nowrap">
                <button class="btn small" @click="edit(p)">{{ t("common.edit") }}</button>
                <button class="btn small danger" @click="remove(p)">{{ t("common.delete") }}</button>
              </td>
            </tr>
            <tr v-if="!policies.length">
              <td colspan="9" class="empty">{{ t("routing.noPolicies") }}</td>
            </tr>
          </tbody>
        </table>
      </div>
    </div>

    <div class="card">
      <h2>{{ form.id ? t("routing.editTitle") : t("routing.createTitle") }}</h2>
      <form class="form" style="margin-top: 12px" @submit.prevent="save">
        <div class="form-row">
          <div class="field">
            <label>{{ t("common.name") }}</label>
            <input v-model="form.name" class="input" :placeholder="t('routing.namePlaceholder')" required />
          </div>
          <div class="field">
            <label>{{ t("routing.scope") }}</label>
            <select v-model="form.scope" class="input">
              <option value="global">{{ enumLabel("scope", "global") }}</option>
              <option value="user">{{ enumLabel("scope", "user") }}</option>
              <option value="model">{{ enumLabel("scope", "model") }}</option>
              <option value="user_model">{{ enumLabel("scope", "user_model") }}</option>
            </select>
          </div>
          <div class="field">
            <label>{{ t("routing.userIdLabel") }}</label>
            <input v-model="form.user_id" class="input" :placeholder="t('common.optional')" />
          </div>
          <div class="field">
            <label>{{ t("routing.modelPatternLabel") }}</label>
            <input
              v-model="form.model_pattern"
              class="input"
              :placeholder="t('routing.modelPatternPlaceholder')"
            />
          </div>
          <div class="field">
            <label>{{ t("routing.strategy") }}</label>
            <select v-model="form.strategy" class="input">
              <option value="priority_weighted">{{ enumLabel("strategy", "priority_weighted") }}</option>
            </select>
          </div>
          <div class="field">
            <label>{{ t("routing.maxAttempts") }}</label>
            <input v-model.number="form.max_attempts" type="number" min="1" max="10" class="input" />
          </div>
        </div>
        <div class="field">
          <label>{{ t("routing.configLabel") }}</label>
          <textarea v-model="form.config" class="input" rows="4"></textarea>
        </div>
        <label class="btn-row small">
          <input v-model="form.enabled" type="checkbox" /> {{ t("common.enabled") }}
        </label>
        <div class="btn-row">
          <button class="btn primary" type="submit" :disabled="busy">
            {{ form.id ? t("routing.savePolicy") : t("routing.createPolicy") }}
          </button>
          <button v-if="form.id" class="btn" type="button" @click="reset">{{ t("common.cancel") }}</button>
        </div>
      </form>
    </div>
  </div>
</template>
