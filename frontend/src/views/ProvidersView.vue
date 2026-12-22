<script setup>
import { onMounted, reactive, ref } from "vue";
import { api, fmtMicros, fmtTime, parseJsonText, protocolLabel, statusClass } from "../api.js";
import { toast } from "../store.js";

const templates = ref([]);
const accounts = ref([]);
const selectedId = ref("");
const detail = ref(null);
const busy = ref(false);

const tplForm = reactive({
  id: "",
  name: "",
  protocol: "openai_chat",
  base_url: "",
  auth_style: "bearer",
  model_mapping: "{}",
  capabilities: '{"stream":true,"tools":true,"vision":false,"models":[]}',
  nonsecret_headers: "{}",
});

const accountForm = reactive({
  id: "",
  template_id: "",
  name: "",
  endpoint: "",
  priority: 100,
  weight: 1,
  status: "active",
  nonsecret_config: "{}",
});

const keyForm = reactive({ name: "default", secret: "", weight: 1 });

async function load() {
  try {
    const [t, a] = await Promise.all([
      api("/admin/api/provider-templates"),
      api("/admin/api/provider-accounts"),
    ]);
    templates.value = t.templates || [];
    accounts.value = a.accounts || [];
    if (!accountForm.template_id && templates.value.length) {
      accountForm.template_id = templates.value[0].id;
    }
    if (selectedId.value) await loadDetail();
  } catch (e) {
    toast(e.message, "error");
  }
}

async function loadDetail() {
  if (!selectedId.value) return;
  try {
    detail.value = await api(`/admin/api/provider-accounts/${selectedId.value}`);
  } catch (e) {
    toast(e.message, "error");
  }
}

async function selectAccount(id) {
  selectedId.value = id;
  await loadDetail();
  const a = detail.value;
  if (!a) return;
  accountForm.id = a.id;
  accountForm.template_id = a.template_id;
  accountForm.name = a.name;
  accountForm.endpoint = a.endpoint || "";
  accountForm.priority = a.priority;
  accountForm.weight = a.weight;
  accountForm.status = a.status;
  accountForm.nonsecret_config = JSON.stringify(a.nonsecret_config || {}, null, 2);
}

function resetTemplateForm() {
  Object.assign(tplForm, {
    id: "",
    name: "",
    protocol: "openai_chat",
    base_url: "",
    auth_style: "bearer",
    model_mapping: "{}",
    capabilities: '{"stream":true,"tools":true,"vision":false,"models":[]}',
    nonsecret_headers: "{}",
  });
}

function editTemplate(t) {
  Object.assign(tplForm, {
    id: t.id,
    name: t.name,
    protocol: t.protocol,
    base_url: t.base_url,
    auth_style: t.auth_style || "bearer",
    model_mapping: JSON.stringify(t.model_mapping || {}, null, 2),
    capabilities: JSON.stringify(t.capabilities || {}, null, 2),
    nonsecret_headers: JSON.stringify(t.nonsecret_headers || {}, null, 2),
  });
}

async function saveTemplate() {
  busy.value = true;
  try {
    const body = {
      name: tplForm.name.trim(),
      protocol: tplForm.protocol,
      base_url: tplForm.base_url.trim(),
      auth_style: tplForm.auth_style,
      model_mapping: parseJsonText(tplForm.model_mapping, {}),
      capabilities: parseJsonText(tplForm.capabilities, {}),
      nonsecret_headers: parseJsonText(tplForm.nonsecret_headers, {}),
    };
    if (!body.name || !body.base_url) throw new Error("Name and base URL are required");
    if (tplForm.id) {
      await api(`/admin/api/provider-templates/${tplForm.id}`, { method: "PATCH", body });
      toast("Provider template updated", "success");
    } else {
      await api("/admin/api/provider-templates", { method: "POST", body });
      toast("Provider template created", "success");
    }
    resetTemplateForm();
    await load();
  } catch (e) {
    toast(e.message, "error");
  } finally {
    busy.value = false;
  }
}

async function deleteTemplate(t) {
  if (!window.confirm(`Delete provider template "${t.name}"?`)) return;
  try {
    await api(`/admin/api/provider-templates/${t.id}`, { method: "DELETE" });
    toast("Provider template deleted", "success");
    if (tplForm.id === t.id) resetTemplateForm();
    await load();
  } catch (e) {
    toast(e.message, "error");
  }
}

function resetAccountForm() {
  Object.assign(accountForm, {
    id: "",
    template_id: templates.value[0]?.id || "",
    name: "",
    endpoint: "",
    priority: 100,
    weight: 1,
    status: "active",
    nonsecret_config: "{}",
  });
}

async function saveAccount() {
  busy.value = true;
  try {
    const body = {
      template_id: accountForm.template_id,
      name: accountForm.name.trim(),
      endpoint: accountForm.endpoint.trim(),
      priority: Number(accountForm.priority),
      weight: Number(accountForm.weight),
      status: accountForm.status,
      nonsecret_config: parseJsonText(accountForm.nonsecret_config, {}),
    };
    if (!body.template_id || !body.name) throw new Error("Template and name are required");
    let res;
    if (accountForm.id) {
      res = await api(`/admin/api/provider-accounts/${accountForm.id}`, { method: "PATCH", body });
      toast("Provider account updated", "success");
    } else {
      res = await api("/admin/api/provider-accounts", { method: "POST", body });
      toast("Provider account created", "success");
      selectedId.value = res.id;
    }
    await load();
    await loadDetail();
  } catch (e) {
    toast(e.message, "error");
  } finally {
    busy.value = false;
  }
}

async function deleteAccount(a) {
  if (!window.confirm(`Delete provider account "${a.name}"?`)) return;
  try {
    await api(`/admin/api/provider-accounts/${a.id}`, { method: "DELETE" });
    toast("Provider account deleted", "success");
    if (selectedId.value === a.id) {
      selectedId.value = "";
      detail.value = null;
      resetAccountForm();
    }
    await load();
  } catch (e) {
    toast(e.message, "error");
  }
}

async function addKey() {
  if (!selectedId.value || !keyForm.secret.trim()) {
    toast("Secret is required", "error");
    return;
  }
  busy.value = true;
  try {
    const res = await api(`/admin/api/provider-accounts/${selectedId.value}/keys`, {
      method: "POST",
      body: { name: keyForm.name || "default", secret: keyForm.secret.trim(), weight: Number(keyForm.weight) },
    });
    keyForm.secret = "";
    toast(`Provider key added (prefix ${res.prefix}); secret is encrypted and never shown again.`, "success");
    await loadDetail();
  } catch (e) {
    toast(e.message, "error");
  } finally {
    busy.value = false;
  }
}

async function setKeyStatus(k, status) {
  try {
    await api(`/admin/api/provider-keys/${k.id}`, { method: "PATCH", body: { status } });
    toast(`Key ${status}`, "success");
    await loadDetail();
  } catch (e) {
    toast(e.message, "error");
  }
}

async function deleteKey(k) {
  if (!window.confirm(`Delete provider key "${k.name}" (${k.prefix})?`)) return;
  try {
    await api(`/admin/api/provider-keys/${k.id}`, { method: "DELETE" });
    toast("Provider key deleted", "success");
    await loadDetail();
  } catch (e) {
    toast(e.message, "error");
  }
}

async function enqueueTask(type) {
  if (!selectedId.value) return;
  try {
    const res = await api(`/admin/api/provider-accounts/${selectedId.value}/tasks`, {
      method: "POST",
      body: { type },
    });
    toast(`Sidecar ${type} task enqueued (${res.task_id.slice(0, 8)}…)`, "success");
  } catch (e) {
    toast(e.message, "error");
  }
}

onMounted(async () => {
  await load();
  if (accounts.value.length && !selectedId.value) await selectAccount(accounts.value[0].id);
});
</script>

<template>
  <div class="grid">
    <div class="card">
      <div class="card-head">
        <div>
          <h2>Provider templates</h2>
          <div class="card-sub">Protocol, base URL, auth style, capabilities and model mapping</div>
        </div>
        <button class="btn small" @click="resetTemplateForm">New template</button>
      </div>
      <div class="table-wrap">
        <table>
          <thead>
            <tr>
              <th>Name</th>
              <th>Protocol</th>
              <th>Base URL</th>
              <th>Auth</th>
              <th>Capabilities</th>
              <th class="num">Version</th>
              <th></th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="t in templates" :key="t.id" :class="{ selected: tplForm.id === t.id }">
              <td><strong>{{ t.name }}</strong></td>
              <td>{{ protocolLabel(t.protocol) }}</td>
              <td class="mono">{{ t.base_url }}</td>
              <td>{{ t.auth_style }}</td>
              <td class="mono">{{ JSON.stringify(t.capabilities) }}</td>
              <td class="num">{{ t.config_version }}</td>
              <td class="nowrap">
                <button class="btn small" @click="editTemplate(t)">Edit</button>
                <button class="btn small danger" @click="deleteTemplate(t)">Delete</button>
              </td>
            </tr>
            <tr v-if="!templates.length">
              <td colspan="7" class="empty">No provider templates yet.</td>
            </tr>
          </tbody>
        </table>
      </div>

      <form class="form" style="margin-top: 14px" @submit.prevent="saveTemplate">
        <h3>{{ tplForm.id ? "Edit template" : "Create template" }}</h3>
        <div class="form-row">
          <div class="field">
            <label>Name</label>
            <input v-model="tplForm.name" class="input" placeholder="primary-openai" required />
          </div>
          <div class="field">
            <label>Protocol</label>
            <select v-model="tplForm.protocol" class="input">
              <option value="openai_chat">OpenAI Chat Completions</option>
              <option value="openai_responses">OpenAI Responses</option>
              <option value="anthropic_messages">Anthropic Messages</option>
            </select>
          </div>
          <div class="field">
            <label>Base URL</label>
            <input v-model="tplForm.base_url" class="input" placeholder="https://api.example.com/v1" required />
          </div>
          <div class="field">
            <label>Auth style</label>
            <select v-model="tplForm.auth_style" class="input">
              <option value="bearer">bearer</option>
              <option value="x-api-key">x-api-key</option>
            </select>
          </div>
        </div>
        <div class="form-row">
          <div class="field">
            <label>Model mapping (JSON)</label>
            <textarea v-model="tplForm.model_mapping" class="input" rows="3"></textarea>
          </div>
          <div class="field">
            <label>Capabilities (JSON; include "models" array for /v1/models)</label>
            <textarea v-model="tplForm.capabilities" class="input" rows="3"></textarea>
          </div>
          <div class="field">
            <label>Nonsecret headers (JSON)</label>
            <textarea v-model="tplForm.nonsecret_headers" class="input" rows="3"></textarea>
          </div>
        </div>
        <div class="btn-row">
          <button class="btn primary" type="submit" :disabled="busy">
            {{ tplForm.id ? "Save template" : "Create template" }}
          </button>
          <button v-if="tplForm.id" class="btn" type="button" @click="resetTemplateForm">Cancel</button>
        </div>
      </form>
    </div>

    <div class="card">
      <div class="card-head">
        <div>
          <h2>Provider accounts &amp; key pool</h2>
          <div class="card-sub">Select an account to manage its encrypted keys, health and sidecar tasks</div>
        </div>
        <button class="btn small" @click="load">Refresh</button>
      </div>
      <div class="table-wrap">
        <table>
          <thead>
            <tr>
              <th>Name</th>
              <th>Template</th>
              <th>Endpoint</th>
              <th class="num">Priority / Weight</th>
              <th>Status</th>
              <th class="num">Balance</th>
              <th>Last check-in</th>
              <th></th>
            </tr>
          </thead>
          <tbody>
            <tr
              v-for="a in accounts"
              :key="a.id"
              class="clickable"
              :class="{ selected: a.id === selectedId }"
              @click="selectAccount(a.id)"
            >
              <td><strong>{{ a.name }}</strong></td>
              <td>{{ a.template_name || a.template_id }}</td>
              <td class="mono">{{ a.endpoint || "-" }}</td>
              <td class="num">{{ a.priority }} / {{ a.weight }}</td>
              <td><span :class="statusClass(a.status)">{{ a.status }}</span></td>
              <td class="num">{{ a.balance_micros == null ? "-" : fmtMicros(a.balance_micros, a.balance_currency) }}</td>
              <td class="nowrap">{{ a.last_checkin_at ? fmtTime(a.last_checkin_at) : "-" }}</td>
              <td>
                <button class="btn small danger" @click.stop="deleteAccount(a)">Delete</button>
              </td>
            </tr>
            <tr v-if="!accounts.length">
              <td colspan="8" class="empty">No provider accounts yet.</td>
            </tr>
          </tbody>
        </table>
      </div>
    </div>

    <div class="card">
      <div class="card-head">
        <div>
          <h2>{{ accountForm.id ? `Account: ${accountForm.name}` : "Create provider account" }}</h2>
          <div class="card-sub">Secrets live only in the encrypted key pool; account config is non-secret JSON</div>
        </div>
        <button v-if="accountForm.id" class="btn small" @click="resetAccountForm">New account</button>
      </div>
      <form class="form" @submit.prevent="saveAccount">
        <div class="form-row">
          <div class="field">
            <label>Template</label>
            <select v-model="accountForm.template_id" class="input">
              <option v-for="t in templates" :key="t.id" :value="t.id">{{ t.name }} ({{ protocolLabel(t.protocol) }})</option>
            </select>
          </div>
          <div class="field">
            <label>Name</label>
            <input v-model="accountForm.name" class="input" placeholder="account-1" required />
          </div>
          <div class="field">
            <label>Endpoint override</label>
            <input v-model="accountForm.endpoint" class="input" placeholder="optional" />
          </div>
          <div class="field">
            <label>Priority</label>
            <input v-model.number="accountForm.priority" type="number" class="input" />
          </div>
          <div class="field">
            <label>Weight</label>
            <input v-model.number="accountForm.weight" type="number" min="1" class="input" />
          </div>
          <div class="field">
            <label>Status</label>
            <select v-model="accountForm.status" class="input">
              <option value="active">active</option>
              <option value="disabled">disabled</option>
            </select>
          </div>
        </div>
        <div class="field">
          <label>Non-secret config (JSON, e.g. sidecar check-in/balance config)</label>
          <textarea v-model="accountForm.nonsecret_config" class="input" rows="5"></textarea>
        </div>
        <div class="btn-row">
          <button class="btn primary" type="submit" :disabled="busy">
            {{ accountForm.id ? "Save account" : "Create account" }}
          </button>
        </div>
      </form>
    </div>

    <div v-if="detail" class="card">
      <div class="card-head">
        <div>
          <h2>Key pool · {{ detail.name }}</h2>
          <div class="card-sub">
            Secret material is encrypted at rest; only a short prefix is exposed. Auth: {{ detail.template?.auth_style || "bearer" }}
          </div>
        </div>
        <div class="btn-row">
          <button class="btn small" @click="enqueueTask('checkin')">Enqueue check-in</button>
          <button class="btn small" @click="enqueueTask('balance')">Enqueue balance query</button>
        </div>
      </div>
      <div class="table-wrap">
        <table>
          <thead>
            <tr>
              <th>Name</th>
              <th>Prefix</th>
              <th>Status</th>
              <th class="num">Weight</th>
              <th class="num">Failures</th>
              <th>Cooldown</th>
              <th>Last used</th>
              <th>Last error</th>
              <th></th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="k in detail.keys || []" :key="k.id">
              <td>{{ k.name }}</td>
              <td class="mono">{{ k.prefix }}</td>
              <td><span :class="statusClass(k.status)">{{ k.status }}</span></td>
              <td class="num">{{ k.weight }}</td>
              <td class="num">{{ k.consecutive_failures }}</td>
              <td class="nowrap">{{ k.cooldown_until && k.cooldown_until > new Date().toISOString() ? fmtTime(k.cooldown_until) : "-" }}</td>
              <td class="nowrap">{{ k.last_used_at ? fmtTime(k.last_used_at) : "-" }}</td>
              <td class="mono small">{{ k.last_error || "-" }}</td>
              <td class="nowrap">
                <button
                  v-if="k.status === 'active'"
                  class="btn small"
                  @click="setKeyStatus(k, 'disabled')"
                >Disable</button>
                <button
                  v-else
                  class="btn small"
                  @click="setKeyStatus(k, 'active')"
                >Enable</button>
                <button class="btn small danger" @click="deleteKey(k)">Delete</button>
              </td>
            </tr>
            <tr v-if="!(detail.keys || []).length">
              <td colspan="9" class="empty">No provider keys yet.</td>
            </tr>
          </tbody>
        </table>
      </div>
      <form class="form-row" style="margin-top: 12px" @submit.prevent="addKey">
        <div class="field">
          <label>Key name</label>
          <input v-model="keyForm.name" class="input" placeholder="default" />
        </div>
        <div class="field">
          <label>Secret (never displayed again)</label>
          <input v-model="keyForm.secret" class="input" type="password" autocomplete="off" placeholder="sk-..." required />
        </div>
        <div class="field">
          <label>Weight</label>
          <input v-model.number="keyForm.weight" type="number" min="1" class="input" />
        </div>
        <div class="field">
          <label>&nbsp;</label>
          <button class="btn primary" type="submit" :disabled="busy">Add encrypted key</button>
        </div>
      </form>
    </div>
  </div>
</template>
