<script setup>
import { onMounted, reactive, ref } from "vue";
import { RefreshCwIcon } from "@lucide/vue";
import { api, fmtMicros, fmtTime, parseJsonText, protocolLabel } from "../api.js";
import { enumLabel, t } from "../i18n.js";
import { toast } from "../store.js";
import { confirmDialog } from "../lib/confirm.js";
import { Button } from "@/components/ui/button";
import {
  Card,
  CardAction,
  CardContent,
  CardDescription,
  CardHeader,
  CardTitle,
} from "@/components/ui/card";
import { Input } from "@/components/ui/input";
import { Label } from "@/components/ui/label";
import {
  Select,
  SelectContent,
  SelectItem,
  SelectTrigger,
  SelectValue,
} from "@/components/ui/select";
import {
  Table,
  TableBody,
  TableCell,
  TableEmpty,
  TableHead,
  TableHeader,
  TableRow,
} from "@/components/ui/table";
import { Textarea } from "@/components/ui/textarea";
import StatusBadge from "../components/StatusBadge.vue";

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
  const ok = await confirmDialog({
    title: t("providers.templateDeleteConfirm", { name: tpl.name }),
    confirmText: t("common.delete"),
  });
  if (!ok) return;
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
  const ok = await confirmDialog({
    title: t("providers.accountDeleteConfirm", { name: a.name }),
    confirmText: t("common.delete"),
  });
  if (!ok) return;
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
  const ok = await confirmDialog({
    title: t("providers.keyDeleteConfirm", { name: k.name, prefix: k.prefix }),
    confirmText: t("common.delete"),
  });
  if (!ok) return;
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
  <div class="grid gap-6">
    <Card>
      <CardHeader>
        <CardTitle>{{ t("providers.templates") }}</CardTitle>
        <CardDescription>{{ t("providers.templatesSubtitle") }}</CardDescription>
        <CardAction>
          <Button variant="outline" size="sm" @click="resetTemplateForm">
            {{ t("providers.newTemplate") }}
          </Button>
        </CardAction>
      </CardHeader>
      <CardContent class="grid gap-4">
        <div class="rounded-lg border">
          <Table>
            <TableHeader>
              <TableRow>
                <TableHead>{{ t("common.name") }}</TableHead>
                <TableHead>{{ t("common.protocol") }}</TableHead>
                <TableHead>{{ t("providers.baseUrl") }}</TableHead>
                <TableHead>{{ t("providers.auth") }}</TableHead>
                <TableHead>{{ t("providers.capabilities") }}</TableHead>
                <TableHead class="text-right">{{ t("providers.version") }}</TableHead>
                <TableHead class="text-right"></TableHead>
              </TableRow>
            </TableHeader>
            <TableBody>
              <TableRow
                v-for="tpl in templates"
                :key="tpl.id"
                :class="tplForm.id === tpl.id ? 'bg-muted/70' : ''"
              >
                <TableCell class="font-medium">{{ tpl.name }}</TableCell>
                <TableCell>{{ protocolLabel(tpl.protocol) }}</TableCell>
                <TableCell class="font-mono text-xs">{{ tpl.base_url }}</TableCell>
                <TableCell>{{ tpl.auth_style }}</TableCell>
                <TableCell class="max-w-[260px] truncate font-mono text-xs">
                  {{ JSON.stringify(tpl.capabilities) }}
                </TableCell>
                <TableCell class="text-right tabular-nums">{{ tpl.config_version }}</TableCell>
                <TableCell class="text-right">
                  <div class="flex justify-end gap-2">
                    <Button variant="outline" size="sm" @click="editTemplate(tpl)">
                      {{ t("common.edit") }}
                    </Button>
                    <Button variant="destructive" size="sm" @click="deleteTemplate(tpl)">
                      {{ t("common.delete") }}
                    </Button>
                  </div>
                </TableCell>
              </TableRow>
              <TableEmpty v-if="!templates.length" :colspan="7">
                {{ t("providers.noTemplates") }}
              </TableEmpty>
            </TableBody>
          </Table>
        </div>

        <form class="grid gap-4 rounded-lg border p-4" @submit.prevent="saveTemplate">
          <h3 class="font-medium">
            {{ tplForm.id ? t("providers.editTemplate") : t("providers.createTemplate") }}
          </h3>
          <div class="grid gap-3 md:grid-cols-2 xl:grid-cols-4">
            <div class="grid gap-2">
              <Label for="tpl-name">{{ t("common.name") }}</Label>
              <Input
                id="tpl-name"
                v-model="tplForm.name"
                :placeholder="t('providers.namePlaceholder')"
                required
              />
            </div>
            <div class="grid gap-2">
              <Label for="tpl-protocol">{{ t("common.protocol") }}</Label>
              <Select v-model="tplForm.protocol">
                <SelectTrigger id="tpl-protocol" class="w-full">
                  <SelectValue />
                </SelectTrigger>
                <SelectContent>
                  <SelectItem value="openai_chat">OpenAI Chat Completions</SelectItem>
                  <SelectItem value="openai_responses">OpenAI Responses</SelectItem>
                  <SelectItem value="anthropic_messages">Anthropic Messages</SelectItem>
                </SelectContent>
              </Select>
            </div>
            <div class="grid gap-2">
              <Label for="tpl-base-url">{{ t("providers.baseUrl") }}</Label>
              <Input
                id="tpl-base-url"
                v-model="tplForm.base_url"
                :placeholder="t('providers.baseUrlPlaceholder')"
                required
              />
            </div>
            <div class="grid gap-2">
              <Label for="tpl-auth-style">{{ t("providers.authStyle") }}</Label>
              <Select v-model="tplForm.auth_style">
                <SelectTrigger id="tpl-auth-style" class="w-full">
                  <SelectValue />
                </SelectTrigger>
                <SelectContent>
                  <SelectItem value="bearer">bearer</SelectItem>
                  <SelectItem value="x-api-key">x-api-key</SelectItem>
                </SelectContent>
              </Select>
            </div>
          </div>
          <div class="grid gap-3 lg:grid-cols-3">
            <div class="grid gap-2">
              <Label for="tpl-model-mapping">{{ t("providers.modelMapping") }}</Label>
              <Textarea
                id="tpl-model-mapping"
                v-model="tplForm.model_mapping"
                rows="3"
                class="font-mono text-xs"
              />
            </div>
            <div class="grid gap-2">
              <Label for="tpl-capabilities">{{ t("providers.capabilitiesLabel") }}</Label>
              <Textarea
                id="tpl-capabilities"
                v-model="tplForm.capabilities"
                rows="3"
                class="font-mono text-xs"
              />
            </div>
            <div class="grid gap-2">
              <Label for="tpl-headers">{{ t("providers.nonsecretHeaders") }}</Label>
              <Textarea
                id="tpl-headers"
                v-model="tplForm.nonsecret_headers"
                rows="3"
                class="font-mono text-xs"
              />
            </div>
          </div>
          <div class="flex flex-wrap gap-2">
            <Button type="submit" :disabled="busy">
              {{ tplForm.id ? t("providers.saveTemplate") : t("providers.createTemplateAction") }}
            </Button>
            <Button v-if="tplForm.id" type="button" variant="outline" @click="resetTemplateForm">
              {{ t("common.cancel") }}
            </Button>
          </div>
        </form>
      </CardContent>
    </Card>

    <Card>
      <CardHeader>
        <CardTitle>{{ t("providers.accounts") }}</CardTitle>
        <CardDescription>{{ t("providers.accountsSubtitle") }}</CardDescription>
        <CardAction>
          <Button variant="outline" size="sm" @click="load">
            <RefreshCwIcon />
            {{ t("common.refresh") }}
          </Button>
        </CardAction>
      </CardHeader>
      <CardContent>
        <div class="rounded-lg border">
          <Table>
            <TableHeader>
              <TableRow>
                <TableHead>{{ t("common.name") }}</TableHead>
                <TableHead>{{ t("common.template") }}</TableHead>
                <TableHead>{{ t("common.endpoint") }}</TableHead>
                <TableHead class="text-right">{{ t("providers.priorityWeight") }}</TableHead>
                <TableHead>{{ t("common.status") }}</TableHead>
                <TableHead class="text-right">{{ t("providers.balance") }}</TableHead>
                <TableHead>{{ t("providers.lastCheckin") }}</TableHead>
                <TableHead class="text-right"></TableHead>
              </TableRow>
            </TableHeader>
            <TableBody>
              <TableRow
                v-for="a in accounts"
                :key="a.id"
                class="cursor-pointer"
                :class="a.id === selectedId ? 'bg-muted/70' : ''"
                @click="selectAccount(a.id)"
              >
                <TableCell class="font-medium">{{ a.name }}</TableCell>
                <TableCell>{{ a.template_name || a.template_id }}</TableCell>
                <TableCell class="font-mono text-xs">{{ a.endpoint || "-" }}</TableCell>
                <TableCell class="text-right tabular-nums">{{ a.priority }} / {{ a.weight }}</TableCell>
                <TableCell>
                  <StatusBadge :status="a.status" :label="enumLabel('status', a.status)" />
                </TableCell>
                <TableCell class="text-right tabular-nums">
                  {{ a.balance_micros == null ? "-" : fmtMicros(a.balance_micros, a.balance_currency) }}
                </TableCell>
                <TableCell>{{ a.last_checkin_at ? fmtTime(a.last_checkin_at) : "-" }}</TableCell>
                <TableCell class="text-right">
                  <Button variant="destructive" size="sm" @click.stop="deleteAccount(a)">
                    {{ t("common.delete") }}
                  </Button>
                </TableCell>
              </TableRow>
              <TableEmpty v-if="!accounts.length" :colspan="8">
                {{ t("providers.noAccounts") }}
              </TableEmpty>
            </TableBody>
          </Table>
        </div>
      </CardContent>
    </Card>

    <Card>
      <CardHeader>
        <CardTitle>
          {{
            accountForm.id
              ? t("providers.accountTitle", { name: accountForm.name })
              : t("providers.createAccountTitle")
          }}
        </CardTitle>
        <CardDescription>{{ t("providers.accountSubtitle") }}</CardDescription>
        <CardAction v-if="accountForm.id">
          <Button variant="outline" size="sm" @click="resetAccountForm">
            {{ t("providers.newAccount") }}
          </Button>
        </CardAction>
      </CardHeader>
      <CardContent>
        <form class="grid gap-4" @submit.prevent="saveAccount">
          <div class="grid gap-3 md:grid-cols-2 xl:grid-cols-3">
            <div class="grid gap-2">
              <Label for="acct-template">{{ t("common.template") }}</Label>
              <Select v-model="accountForm.template_id">
                <SelectTrigger id="acct-template" class="w-full">
                  <SelectValue />
                </SelectTrigger>
                <SelectContent>
                  <SelectItem v-for="tpl in templates" :key="tpl.id" :value="tpl.id">
                    {{ tpl.name }} ({{ protocolLabel(tpl.protocol) }})
                  </SelectItem>
                </SelectContent>
              </Select>
            </div>
            <div class="grid gap-2">
              <Label for="acct-name">{{ t("common.name") }}</Label>
              <Input id="acct-name" v-model="accountForm.name" placeholder="account-1" required />
            </div>
            <div class="grid gap-2">
              <Label for="acct-endpoint">{{ t("providers.endpointOverride") }}</Label>
              <Input
                id="acct-endpoint"
                v-model="accountForm.endpoint"
                :placeholder="t('common.optional')"
              />
            </div>
            <div class="grid gap-2">
              <Label for="acct-priority">{{ t("common.priority") }}</Label>
              <Input id="acct-priority" v-model="accountForm.priority" type="number" />
            </div>
            <div class="grid gap-2">
              <Label for="acct-weight">{{ t("common.weight") }}</Label>
              <Input id="acct-weight" v-model="accountForm.weight" type="number" min="1" />
            </div>
            <div class="grid gap-2">
              <Label for="acct-status">{{ t("common.status") }}</Label>
              <Select v-model="accountForm.status">
                <SelectTrigger id="acct-status" class="w-full">
                  <SelectValue />
                </SelectTrigger>
                <SelectContent>
                  <SelectItem value="active">{{ enumLabel("status", "active") }}</SelectItem>
                  <SelectItem value="disabled">{{ enumLabel("status", "disabled") }}</SelectItem>
                </SelectContent>
              </Select>
            </div>
          </div>
          <div class="grid gap-2">
            <Label for="acct-nonsecret">{{ t("providers.nonsecretConfig") }}</Label>
            <Textarea
              id="acct-nonsecret"
              v-model="accountForm.nonsecret_config"
              rows="5"
              class="font-mono text-xs"
            />
          </div>
          <div>
            <Button type="submit" :disabled="busy">
              {{ accountForm.id ? t("providers.saveAccount") : t("providers.createAccount") }}
            </Button>
          </div>
        </form>
      </CardContent>
    </Card>

    <Card v-if="detail">
      <CardHeader>
        <CardTitle>{{ t("providers.keyPoolTitle", { name: detail.name }) }}</CardTitle>
        <CardDescription>
          {{ t("providers.keyPoolSubtitle", { auth: detail.template?.auth_style || "bearer" }) }}
        </CardDescription>
        <CardAction>
          <div class="flex flex-wrap justify-end gap-2">
            <Button variant="outline" size="sm" @click="enqueueTask('checkin')">
              {{ t("providers.enqueueCheckin") }}
            </Button>
            <Button variant="outline" size="sm" @click="enqueueTask('balance')">
              {{ t("providers.enqueueBalance") }}
            </Button>
          </div>
        </CardAction>
      </CardHeader>
      <CardContent class="grid gap-4">
        <div class="rounded-lg border">
          <Table>
            <TableHeader>
              <TableRow>
                <TableHead>{{ t("common.name") }}</TableHead>
                <TableHead>{{ t("common.prefix") }}</TableHead>
                <TableHead>{{ t("common.status") }}</TableHead>
                <TableHead class="text-right">{{ t("common.weight") }}</TableHead>
                <TableHead class="text-right">{{ t("providers.failures") }}</TableHead>
                <TableHead>{{ t("providers.cooldown") }}</TableHead>
                <TableHead>{{ t("common.lastUsed") }}</TableHead>
                <TableHead>{{ t("providers.lastError") }}</TableHead>
                <TableHead class="text-right"></TableHead>
              </TableRow>
            </TableHeader>
            <TableBody>
              <TableRow v-for="k in detail.keys || []" :key="k.id">
                <TableCell>{{ k.name }}</TableCell>
                <TableCell class="font-mono text-xs">{{ k.prefix }}</TableCell>
                <TableCell>
                  <StatusBadge :status="k.status" :label="enumLabel('status', k.status)" />
                </TableCell>
                <TableCell class="text-right tabular-nums">{{ k.weight }}</TableCell>
                <TableCell class="text-right tabular-nums">{{ k.consecutive_failures }}</TableCell>
                <TableCell>
                  {{
                    k.cooldown_until && k.cooldown_until > new Date().toISOString()
                      ? fmtTime(k.cooldown_until)
                      : "-"
                  }}
                </TableCell>
                <TableCell>{{ k.last_used_at ? fmtTime(k.last_used_at) : "-" }}</TableCell>
                <TableCell class="max-w-[240px] truncate font-mono text-xs" :title="k.last_error || ''">
                  {{ k.last_error || "-" }}
                </TableCell>
                <TableCell class="text-right">
                  <div class="flex justify-end gap-2">
                    <Button
                      v-if="k.status === 'active'"
                      variant="outline"
                      size="sm"
                      @click="setKeyStatus(k, 'disabled')"
                    >
                      {{ t("providers.disable") }}
                    </Button>
                    <Button v-else variant="outline" size="sm" @click="setKeyStatus(k, 'active')">
                      {{ t("providers.enable") }}
                    </Button>
                    <Button variant="destructive" size="sm" @click="deleteKey(k)">
                      {{ t("common.delete") }}
                    </Button>
                  </div>
                </TableCell>
              </TableRow>
              <TableEmpty v-if="!(detail.keys || []).length" :colspan="9">
                {{ t("providers.noKeys") }}
              </TableEmpty>
            </TableBody>
          </Table>
        </div>

        <form class="flex flex-wrap items-end gap-3 rounded-lg border p-4" @submit.prevent="addKey">
          <div class="grid min-w-40 gap-2">
            <Label for="key-name">{{ t("providers.keyName") }}</Label>
            <Input id="key-name" v-model="keyForm.name" placeholder="default" />
          </div>
          <div class="grid min-w-56 flex-1 gap-2">
            <Label for="key-secret">{{ t("providers.secret") }}</Label>
            <Input
              id="key-secret"
              v-model="keyForm.secret"
              type="password"
              autocomplete="off"
              placeholder="sk-..."
              required
            />
          </div>
          <div class="grid w-24 gap-2">
            <Label for="key-weight">{{ t("common.weight") }}</Label>
            <Input id="key-weight" v-model="keyForm.weight" type="number" min="1" />
          </div>
          <Button type="submit" :disabled="busy">{{ t("providers.addEncryptedKey") }}</Button>
        </form>
      </CardContent>
    </Card>
  </div>
</template>
