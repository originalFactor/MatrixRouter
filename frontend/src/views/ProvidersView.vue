<script setup>
import { onMounted, reactive, ref } from "vue";
import { api, fmtMicros, fmtTime, parseJsonText, protocolLabel, statusClass } from "../api.js";
import { enumLabel, t } from "../i18n.js";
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
    const [tplRes, acctRes] = await Promise.all([
      api("/admin/api/provider-templates"),
      api("/admin/api/provider-accounts"),
    ]);
    templates.value = tplRes.templates || [];
    accounts.value = acctRes.accounts || [];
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

function editTemplate(tpl) {
  Object.assign(tplForm, {
    id: tpl.id,
    name: tpl.name,
    protocol: tpl.protocol,
    base_url: tpl.base_url,
    auth_style: tpl.auth_style || "bearer",
    model_mapping: JSON.stringify(tpl.model_mapping || {}, null, 2),
    capabilities: JSON.stringify(tpl.capabilities || {}, null, 2),
    nonsecret_headers: JSON.stringify(tpl.nonsecret_headers || {}, null, 2),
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
    if (!body.name || !body.base_url) throw new Error(t("providers.templateRequired"));
    if (tplForm.id) {
      await api(`/admin/api/provider-templates/${tplForm.id}`, { method: "PATCH", body });
      toast(t("providers.templateUpdated"), "success");
    } else {
      await api("/admin/api/provider-templates", { method: "POST", body });
      toast(t("providers.templateCreated"), "success");
    }
    resetTemplateForm();
    await load();
  } catch (e) {
    toast(e.message, "error");
  } finally {
    busy.value = false;
  }
}

async function deleteTemplate(tpl) {
  if (!window.confirm(t("providers.templateDeleteConfirm", { name: tpl.name }))) return;
  try {
    await api(`/admin/api/provider-templates/${tpl.id}`, { method: "DELETE" });
    toast(t("providers.templateDeleted"), "success");
    if (tplForm.id === tpl.id) resetTemplateForm();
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
    if (!body.template_id || !body.name) throw new Error(t("providers.templateAndNameRequired"));
    let res;
    if (accountForm.id) {
      res = await api(`/admin/api/provider-accounts/${accountForm.id}`, { method: "PATCH", body });
      toast(t("providers.accountUpdated"), "success");
    } else {
      res = await api("/admin/api/provider-accounts", { method: "POST", body });
      toast(t("providers.accountCreated"), "success");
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
  if (!window.confirm(t("providers.accountDeleteConfirm", { name: a.name }))) return;
  try {
    await api(`/admin/api/provider-accounts/${a.id}`, { method: "DELETE" });
    toast(t("providers.accountDeleted"), "success");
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
    toast(t("providers.secretRequired"), "error");
    return;
  }
  busy.value = true;
  try {
    const res = await api(`/admin/api/provider-accounts/${selectedId.value}/keys`, {
      method: "POST",
      body: { name: keyForm.name || "default", secret: keyForm.secret.trim(), weight: Number(keyForm.weight) },
    });
    keyForm.secret = "";
    toast(t("providers.keyAdded", { prefix: res.prefix }), "success");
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
    toast(t("providers.keyStatusChanged", { status: enumLabel("status", status) }), "success");
    await loadDetail();
  } catch (e) {
    toast(e.message, "error");
  }
}

async function deleteKey(k) {
  if (!window.confirm(t("providers.keyDeleteConfirm", { name: k.name, prefix: k.prefix }))) return;
  try {
    await api(`/admin/api/provider-keys/${k.id}`, { method: "DELETE" });
    toast(t("providers.keyDeleted"), "success");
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
    toast(
      t("providers.taskEnqueued", {
        type: enumLabel("taskType", type),
        id: res.task_id.slice(0, 8),
      }),
      "success",
    );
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
          <h2>{{ t("providers.templates") }}</h2>
          <div class="card-sub">{{ t("providers.templatesSubtitle") }}</div>
        </div>
        <button class="btn small" @click="resetTemplateForm">{{ t("providers.newTemplate") }}</button>
      </div>
      <div class="table-wrap">
        <table>
          <thead>
            <tr>
              <th>{{ t("common.name") }}</th>
              <th>{{ t("common.protocol") }}</th>
              <th>{{ t("providers.baseUrl") }}</th>
              <th>{{ t("providers.auth") }}</th>
              <th>{{ t("providers.capabilities") }}</th>
              <th class="num">{{ t("providers.version") }}</th>
              <th></th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="tpl in templates" :key="tpl.id" :class="{ selected: tplForm.id === tpl.id }">
              <td><strong>{{ tpl.name }}</strong></td>
              <td>{{ protocolLabel(tpl.protocol) }}</td>
              <td class="mono">{{ tpl.base_url }}</td>
              <td>{{ tpl.auth_style }}</td>
              <td class="mono">{{ JSON.stringify(tpl.capabilities) }}</td>
              <td class="num">{{ tpl.config_version }}</td>
              <td class="nowrap">
                <button class="btn small" @click="editTemplate(tpl)">{{ t("common.edit") }}</button>
                <button class="btn small danger" @click="deleteTemplate(tpl)">{{ t("common.delete") }}</button>
              </td>
            </tr>
            <tr v-if="!templates.length">
              <td colspan="7" class="empty">{{ t("providers.noTemplates") }}</td>
            </tr>
          </tbody>
        </table>
      </div>

      <form class="form" style="margin-top: 14px" @submit.prevent="saveTemplate">
        <h3>{{ tplForm.id ? t("providers.editTemplate") : t("providers.createTemplate") }}</h3>
        <div class="form-row">
          <div class="field">
            <label>{{ t("common.name") }}</label>
            <input v-model="tplForm.name" class="input" :placeholder="t('providers.namePlaceholder')" required />
          </div>
          <div class="field">
            <label>{{ t("common.protocol") }}</label>
            <select v-model="tplForm.protocol" class="input">
              <option value="openai_chat">OpenAI Chat Completions</option>
              <option value="openai_responses">OpenAI Responses</option>
              <option value="anthropic_messages">Anthropic Messages</option>
            </select>
          </div>
          <div class="field">
            <label>{{ t("providers.baseUrl") }}</label>
            <input
              v-model="tplForm.base_url"
              class="input"
              :placeholder="t('providers.baseUrlPlaceholder')"
              required
            />
          </div>
          <div class="field">
            <label>{{ t("providers.authStyle") }}</label>
            <select v-model="tplForm.auth_style" class="input">
              <option value="bearer">bearer</option>
              <option value="x-api-key">x-api-key</option>
            </select>
          </div>
        </div>
        <div class="form-row">
          <div class="field">
            <label>{{ t("providers.modelMapping") }}</label>
            <textarea v-model="tplForm.model_mapping" class="input" rows="3"></textarea>
          </div>
          <div class="field">
            <label>{{ t("providers.capabilitiesLabel") }}</label>
            <textarea v-model="tplForm.capabilities" class="input" rows="3"></textarea>
          </div>
          <div class="field">
            <label>{{ t("providers.nonsecretHeaders") }}</label>
            <textarea v-model="tplForm.nonsecret_headers" class="input" rows="3"></textarea>
          </div>
        </div>
        <div class="btn-row">
          <button class="btn primary" type="submit" :disabled="busy">
            {{ tplForm.id ? t("providers.saveTemplate") : t("providers.createTemplateAction") }}
          </button>
          <button v-if="tplForm.id" class="btn" type="button" @click="resetTemplateForm">
            {{ t("common.cancel") }}
          </button>
        </div>
      </form>
    </div>

    <div class="card">
      <div class="card-head">
        <div>
          <h2>{{ t("providers.accounts") }}</h2>
          <div class="card-sub">{{ t("providers.accountsSubtitle") }}</div>
        </div>
        <button class="btn small" @click="load">{{ t("common.refresh") }}</button>
      </div>
      <div class="table-wrap">
        <table>
          <thead>
            <tr>
              <th>{{ t("common.name") }}</th>
              <th>{{ t("common.template") }}</th>
              <th>{{ t("common.endpoint") }}</th>
              <th class="num">{{ t("providers.priorityWeight") }}</th>
              <th>{{ t("common.status") }}</th>
              <th class="num">{{ t("providers.balance") }}</th>
              <th>{{ t("providers.lastCheckin") }}</th>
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
              <td><span :class="statusClass(a.status)">{{ enumLabel("status", a.status) }}</span></td>
              <td class="num">{{ a.balance_micros == null ? "-" : fmtMicros(a.balance_micros, a.balance_currency) }}</td>
              <td class="nowrap">{{ a.last_checkin_at ? fmtTime(a.last_checkin_at) : "-" }}</td>
              <td>
                <button class="btn small danger" @click.stop="deleteAccount(a)">{{ t("common.delete") }}</button>
              </td>
            </tr>
            <tr v-if="!accounts.length">
              <td colspan="8" class="empty">{{ t("providers.noAccounts") }}</td>
            </tr>
          </tbody>
        </table>
      </div>
    </div>

    <div class="card">
      <div class="card-head">
        <div>
          <h2>{{ accountForm.id ? t("providers.accountTitle", { name: accountForm.name }) : t("providers.createAccountTitle") }}</h2>
          <div class="card-sub">{{ t("providers.accountSubtitle") }}</div>
        </div>
        <button v-if="accountForm.id" class="btn small" @click="resetAccountForm">{{ t("providers.newAccount") }}</button>
      </div>
      <form class="form" @submit.prevent="saveAccount">
        <div class="form-row">
          <div class="field">
            <label>{{ t("common.template") }}</label>
            <select v-model="accountForm.template_id" class="input">
              <option v-for="tpl in templates" :key="tpl.id" :value="tpl.id">
                {{ tpl.name }} ({{ protocolLabel(tpl.protocol) }})
              </option>
            </select>
          </div>
          <div class="field">
            <label>{{ t("common.name") }}</label>
            <input v-model="accountForm.name" class="input" placeholder="account-1" required />
          </div>
          <div class="field">
            <label>{{ t("providers.endpointOverride") }}</label>
            <input v-model="accountForm.endpoint" class="input" :placeholder="t('common.optional')" />
          </div>
          <div class="field">
            <label>{{ t("common.priority") }}</label>
            <input v-model.number="accountForm.priority" type="number" class="input" />
          </div>
          <div class="field">
            <label>{{ t("common.weight") }}</label>
            <input v-model.number="accountForm.weight" type="number" min="1" class="input" />
          </div>
          <div class="field">
            <label>{{ t("common.status") }}</label>
            <select v-model="accountForm.status" class="input">
              <option value="active">{{ enumLabel("status", "active") }}</option>
              <option value="disabled">{{ enumLabel("status", "disabled") }}</option>
            </select>
          </div>
        </div>
        <div class="field">
          <label>{{ t("providers.nonsecretConfig") }}</label>
          <textarea v-model="accountForm.nonsecret_config" class="input" rows="5"></textarea>
        </div>
        <div class="btn-row">
          <button class="btn primary" type="submit" :disabled="busy">
            {{ accountForm.id ? t("providers.saveAccount") : t("providers.createAccount") }}
          </button>
        </div>
      </form>
    </div>

    <div v-if="detail" class="card">
      <div class="card-head">
        <div>
          <h2>{{ t("providers.keyPoolTitle", { name: detail.name }) }}</h2>
          <div class="card-sub">
            {{ t("providers.keyPoolSubtitle", { auth: detail.template?.auth_style || "bearer" }) }}
          </div>
        </div>
        <div class="btn-row">
          <button class="btn small" @click="enqueueTask('checkin')">{{ t("providers.enqueueCheckin") }}</button>
          <button class="btn small" @click="enqueueTask('balance')">{{ t("providers.enqueueBalance") }}</button>
        </div>
      </div>
      <div class="table-wrap">
        <table>
          <thead>
            <tr>
              <th>{{ t("common.name") }}</th>
              <th>{{ t("common.prefix") }}</th>
              <th>{{ t("common.status") }}</th>
              <th class="num">{{ t("common.weight") }}</th>
              <th class="num">{{ t("providers.failures") }}</th>
              <th>{{ t("providers.cooldown") }}</th>
              <th>{{ t("common.lastUsed") }}</th>
              <th>{{ t("providers.lastError") }}</th>
              <th></th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="k in detail.keys || []" :key="k.id">
              <td>{{ k.name }}</td>
              <td class="mono">{{ k.prefix }}</td>
              <td><span :class="statusClass(k.status)">{{ enumLabel("status", k.status) }}</span></td>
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
                >{{ t("providers.disable") }}</button>
                <button
                  v-else
                  class="btn small"
                  @click="setKeyStatus(k, 'active')"
                >{{ t("providers.enable") }}</button>
                <button class="btn small danger" @click="deleteKey(k)">{{ t("common.delete") }}</button>
              </td>
            </tr>
            <tr v-if="!(detail.keys || []).length">
              <td colspan="9" class="empty">{{ t("providers.noKeys") }}</td>
            </tr>
          </tbody>
        </table>
      </div>
      <form class="form-row" style="margin-top: 12px" @submit.prevent="addKey">
        <div class="field">
          <label>{{ t("providers.keyName") }}</label>
          <input v-model="keyForm.name" class="input" placeholder="default" />
        </div>
        <div class="field">
          <label>{{ t("providers.secret") }}</label>
          <input v-model="keyForm.secret" class="input" type="password" autocomplete="off" placeholder="sk-..." required />
        </div>
        <div class="field">
          <label>{{ t("common.weight") }}</label>
          <input v-model.number="keyForm.weight" type="number" min="1" class="input" />
        </div>
        <div class="field">
          <label>&nbsp;</label>
          <button class="btn primary" type="submit" :disabled="busy">{{ t("providers.addEncryptedKey") }}</button>
        </div>
      </form>
    </div>
  </div>
</template>
