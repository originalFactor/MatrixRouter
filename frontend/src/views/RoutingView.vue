<script setup>
import { onMounted, reactive, ref } from "vue";
import { api, fmtTime, parseJsonText, statusClass } from "../api.js";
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
    if (!body.name) throw new Error("Name is required");
    if (form.id) {
      await api(`/admin/api/routing-policies/${form.id}`, { method: "PATCH", body });
      toast("Routing policy updated", "success");
    } else {
      await api("/admin/api/routing-policies", { method: "POST", body });
      toast("Routing policy created", "success");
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
  if (!window.confirm(`Delete routing policy "${p.name}"?`)) return;
  try {
    await api(`/admin/api/routing-policies/${p.id}`, { method: "DELETE" });
    toast("Routing policy deleted", "success");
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
          <h2>Routing policies</h2>
          <div class="card-sub">
            Selection precedence: user_model &gt; user &gt; model &gt; global. Strategy: priority_weighted.
          </div>
        </div>
        <button class="btn small" @click="reset">New policy</button>
      </div>
      <div class="table-wrap">
        <table>
          <thead>
            <tr>
              <th>Name</th>
              <th>Scope</th>
              <th>User ID</th>
              <th>Model pattern</th>
              <th>Strategy</th>
              <th class="num">Max attempts</th>
              <th>Enabled</th>
              <th>Updated</th>
              <th></th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="p in policies" :key="p.id" :class="{ selected: form.id === p.id }">
              <td><strong>{{ p.name }}</strong></td>
              <td>{{ p.scope }}</td>
              <td class="mono">{{ p.user_id || "-" }}</td>
              <td class="mono">{{ p.model_pattern }}</td>
              <td>{{ p.strategy }}</td>
              <td class="num">{{ p.max_attempts }}</td>
              <td><span :class="statusClass(p.enabled ? 'active' : 'disabled')">{{ p.enabled ? "yes" : "no" }}</span></td>
              <td class="nowrap">{{ fmtTime(p.updated_at) }}</td>
              <td class="nowrap">
                <button class="btn small" @click="edit(p)">Edit</button>
                <button class="btn small danger" @click="remove(p)">Delete</button>
              </td>
            </tr>
            <tr v-if="!policies.length">
              <td colspan="9" class="empty">No routing policies; the built-in global default applies.</td>
            </tr>
          </tbody>
        </table>
      </div>
    </div>

    <div class="card">
      <h2>{{ form.id ? "Edit routing policy" : "Create routing policy" }}</h2>
      <form class="form" style="margin-top: 12px" @submit.prevent="save">
        <div class="form-row">
          <div class="field">
            <label>Name</label>
            <input v-model="form.name" class="input" placeholder="global-default" required />
          </div>
          <div class="field">
            <label>Scope</label>
            <select v-model="form.scope" class="input">
              <option value="global">global</option>
              <option value="user">user</option>
              <option value="model">model</option>
              <option value="user_model">user_model</option>
            </select>
          </div>
          <div class="field">
            <label>User ID (user / user_model)</label>
            <input v-model="form.user_id" class="input" placeholder="optional" />
          </div>
          <div class="field">
            <label>Model pattern (model / user_model)</label>
            <input v-model="form.model_pattern" class="input" placeholder="gpt-*" />
          </div>
          <div class="field">
            <label>Strategy</label>
            <select v-model="form.strategy" class="input">
              <option value="priority_weighted">priority_weighted</option>
            </select>
          </div>
          <div class="field">
            <label>Max attempts</label>
            <input v-model.number="form.max_attempts" type="number" min="1" max="10" class="input" />
          </div>
        </div>
        <div class="field">
          <label>Config (JSON, optional e.g. capability filters)</label>
          <textarea v-model="form.config" class="input" rows="4"></textarea>
        </div>
        <label class="btn-row small">
          <input v-model="form.enabled" type="checkbox" /> Enabled
        </label>
        <div class="btn-row">
          <button class="btn primary" type="submit" :disabled="busy">
            {{ form.id ? "Save policy" : "Create policy" }}
          </button>
          <button v-if="form.id" class="btn" type="button" @click="reset">Cancel</button>
        </div>
      </form>
    </div>
  </div>
</template>
