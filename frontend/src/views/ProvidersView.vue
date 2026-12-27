<script setup lang="ts">
import { inheritedConfig } from "../lib/providerDefaults";
import { computed, onMounted, reactive, ref } from "vue";
import { Loader2Icon, RadioTowerIcon, RefreshCwIcon } from "@lucide/vue";
import { api, fmtMicros, fmtTime, protocolLabel } from "../api";
import type { ProviderAccount, ProviderKey, ProviderDefaults, ProviderTemplate, ProviderTemplateList } from "../types/api";
import { enumLabel, t } from "../i18n";
import { revealConfigError } from "../lib/configMenu";
import { toast } from "../store";
import { confirmDialog } from "../lib/confirm";
import {
  createJsonField,
  firstError,
  layerConfigCodec,
  modelsCodec,
  modelMappingCodec,
  taskConfigCodec,
  type TaskType,
  validateUrlValue,
  type JsonFieldController,
  type JsonObject,
  type LayerConfigForm,
  type ModelMappingRow,
  type TaskConfigForm,
  type TaskForms,
} from "../lib/jsonForms";
import { Badge } from "@/components/ui/badge";
import { Button } from "@/components/ui/button";
import {
  Card,
  CardAction,
  CardContent,
  CardDescription,
  CardHeader,
  CardTitle,
} from "@/components/ui/card";
import { Checkbox } from "@/components/ui/checkbox";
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
import AdvancedJsonField from "../components/AdvancedJsonField.vue";
import LayerConfigFields from "../components/LayerConfigFields.vue";
import StatusBadge from "../components/StatusBadge.vue";
import TagListEditor from "../components/TagListEditor.vue";
import TaskConfigFields from "../components/TaskConfigFields.vue";

const PROTOCOL_CHOICES: string[] = ["chat", "responses", "messages"];

const templates = ref<ProviderTemplate[]>([]);
const defaults = ref<ProviderDefaults>({});
const accounts = ref<ProviderAccount[]>([]);
const selectedId = ref("");
const detail = ref<ProviderAccount | null>(null);
const busy = ref(false);
const markers = ref<CapabilityMarker[]>([]);
const clearingMarker = ref("");
const telegramAccounts = ref<Array<{ id: string; label: string }>>([]);
const telegramStatusError = ref("");

interface CapabilityMarker {
  id: string;
  provider_account_id: string;
  provider_name: string;
  key_prefix: string;
  model: string;
  protocol: string;
  feature: string;
  marked_at: string;
  expires_at: string;
  probe_until: string | null;
  last_error: string;
  expired: boolean;
}

interface AccountForm {
  id: string;
  template_ids: string[];
  name: string;
  base_urls: string[];
  models: JsonFieldController<string[], string[]>;
  mapping: JsonFieldController<ModelMappingRow[], JsonObject>;
  task_config: JsonFieldController<TaskConfigForm, JsonObject>;
  config: JsonFieldController<LayerConfigForm, JsonObject>;
  priority: number;
  weight: number;
  status: string;
}

function blankAccountForm(): AccountForm {
  return {
    id: "",
    template_ids: [],
    name: "",
    base_urls: [],
    mapping: createJsonField(modelMappingCodec, {}),
    models: createJsonField(modelsCodec, []),
    task_config: createJsonField(taskConfigCodec, {}),
    config: createJsonField(layerConfigCodec, {}),
    priority: 100,
    weight: 1,
    status: "active",
  };
}

const accountForm = reactive<AccountForm>(blankAccountForm());
const inherited = computed(() =>
  inheritedConfig(defaults.value, templates.value, accountForm.template_ids),
);
const providerOptions = computed(() =>
  accounts.value.map((account) => account.name).filter((name, index, values) => values.indexOf(name) === index),
);

interface KeyForm {
  id: string;
  name: string;
  secret: string;
  weight: number;
  protocols: string[];
  models: JsonFieldController<string[], string[]>;
  auth_style: string;
  taskCredentials: Record<TaskType, Record<string, string | null>>;
  configuredTaskCredentials: Record<string, string[]>;
}

function blankKeyForm(): KeyForm {
  return {
    id: "",
    name: "default",
    secret: "",
    weight: 1,
    protocols: [],
    models: createJsonField(modelsCodec, []),
    auth_style: "bearer",
    taskCredentials: { checkin: {}, balance: {} },
    configuredTaskCredentials: { checkin: [], balance: [] },
  };
}

const keyForm = reactive<KeyForm>(blankKeyForm());

function toggleOrdered(list: string[], value: string, checked: boolean): string[] {
  if (checked) return list.includes(value) ? list : [...list, value];
  return list.filter((item) => item !== value);
}

function moveOrdered(list: string[], index: number, delta: number): string[] {
  const next = [...list];
  const target = index + delta;
  if (index < 0 || target < 0 || target >= next.length) return next;
  [next[index], next[target]] = [next[target], next[index]];
  return next;
}

function baseUrlError(value: string): string | null {
  return validateUrlValue(value);
}

function validateBaseUrls(urls: string[]): string | null {
  for (const url of urls) {
    const err = validateUrlValue(url);
    if (err) return err;
  }
  return null;
}

function protocolsText(list: string[] | undefined): string {
  if (!list?.length) return t("providers.defaultProtocols");
  return list.map((p) => protocolLabel(p)).join(", ");
}

function modelsSummary(models?: string[]): string {
  const effective = detail.value?.models?.length ? detail.value.models : models;
  return effective?.length ? effective.join(", ") : t("providers.autoModels");
}

function protocolHealth(k: ProviderKey): Array<[string, string]> {
  return Object.entries(k.protocol_health || {});
}

function resetAccountForm(): void {
  Object.assign(accountForm, blankAccountForm());
  accountForm.template_ids = [];
}

function resetKeyForm(): void {
  Object.assign(keyForm, blankKeyForm());
  keyForm.protocols = [];
}

function keyTaskFields(type: TaskType) {
  const pluginId = accountForm.task_config.form[type].pluginId;
  return taskForms.value[type]?.[pluginId]?.fields || [];
}

function keyTaskEnumOptions(field: { options?: Array<string | { value: string; label?: string }> }) {
  return (field.options || []).map((option) =>
    typeof option === "string" ? { value: option, label: option } : {
      value: option.value,
      label: option.label || option.value,
    },
  );
}

const KEY_TASK_TYPES: TaskType[] = ["checkin", "balance"];

const taskForms = ref<TaskForms>({});

async function loadTelegramStatus(): Promise<void> {
  telegramAccounts.value = [];
  telegramStatusError.value = "";
  try {
    const res = await api<unknown>("/p-telegram/api/status");
    if (res && typeof res === "object" && !Array.isArray(res) &&
        (res as Record<string, unknown>).ok === false) {
      telegramStatusError.value = t("providers.task.telegramUnavailable");
      return;
    }
    const values = Array.isArray(res)
      ? res
      : res && typeof res === "object" && Array.isArray((res as Record<string, unknown>).accounts)
        ? (res as Record<string, unknown>).accounts as unknown[]
        : [];
    telegramAccounts.value = values.flatMap((value) => {
      if (typeof value === "string" && value.trim()) return [{ id: value, label: value }];
      if (!value || typeof value !== "object") return [];
      const item = value as Record<string, unknown>;
      const id = typeof item.id === "string" ? item.id : typeof item.account === "string" ? item.account : "";
      if (!id) return [];
      const label = typeof item.name === "string" ? item.name : typeof item.username === "string" ? item.username : id;
      return [{ id, label }];
    });
  } catch (e: any) {
    telegramStatusError.value = e?.code === "plugin_api_denied"
      ? t("providers.task.telegramPluginApiDenied")
      : t("providers.task.telegramUnavailable");
  }
}

async function load(): Promise<void> {
  try {
    const [tplRes, acctRes, markerRes] = await Promise.all([
      api<ProviderTemplateList>("/api/provider-templates"),
      api<{ accounts?: ProviderAccount[]; task_forms?: TaskForms }>("/api/provider-accounts"),
      api<{ markers?: CapabilityMarker[] }>("/api/capability-markers"),
    ]);
    defaults.value = tplRes.defaults ?? {};
    templates.value = (tplRes.templates || []).filter((tpl) => tpl.id !== "default");
    accounts.value = acctRes.accounts || [];
    taskForms.value = acctRes.task_forms || {};
    markers.value = markerRes.markers || [];
    if (selectedId.value) await loadDetail();
  } catch (e: any) {
    toast(e.message, "error");
  }
  await loadTelegramStatus();
}

async function clearMarker(id: string): Promise<void> {
  clearingMarker.value = id;
  try {
    await api(`/api/capability-markers/${encodeURIComponent(id)}`, { method: "DELETE" });
    toast(t("settings.markersCleared"), "success");
    const res = await api<{ markers?: CapabilityMarker[] }>("/api/capability-markers");
    markers.value = res.markers || [];
  } catch (e: any) {
    toast(e.message, "error");
  } finally {
    clearingMarker.value = "";
  }
}

async function loadDetail(): Promise<void> {
  if (!selectedId.value) return;
  try {
    detail.value = await api<ProviderAccount>(`/api/provider-accounts/${selectedId.value}`);
  } catch (e: any) {
    toast(e.message, "error");
  }
}

async function selectAccount(id: string): Promise<void> {
  selectedId.value = id;
  await loadDetail();
  const a = detail.value;
  if (!a) return;
  const templateIds = a.template_ids?.length
    ? [...a.template_ids]
    : a.template_id
      ? [a.template_id]
      : [];
  const baseUrls = a.base_urls?.length ? a.base_urls : a.endpoint ? [a.endpoint] : [];
  accountForm.id = a.id;
  accountForm.template_ids = templateIds;
  accountForm.name = a.name;
  accountForm.base_urls = [...baseUrls];
  accountForm.mapping.load(a.model_mapping || {});
  accountForm.models.load(a.models || []);
  accountForm.task_config.load(a.task_config || a.nonsecret_config || {});
  accountForm.config.load(a.config || {});
  accountForm.weight = a.weight;
  accountForm.priority = a.priority ?? 100;
  accountForm.status = a.status;
  resetKeyForm();
}

async function saveAccount(event: Event): Promise<void> {
  const fieldError = firstError([
    accountForm.mapping.validate(),
    accountForm.models.validate(),
    accountForm.task_config.validate(),
    accountForm.config.validate(),
  ]);
  if (fieldError) {
    void revealConfigError(event);
    toast(fieldError, "error");
    return;
  }
  const trimmedUrls = accountForm.base_urls.map((u) => u.trim());
  if (!accountForm.name.trim() || !trimmedUrls.length) {
    toast(t("providers.baseUrlsRequired"), "error");
    return;
  }
  const urlError = validateBaseUrls(trimmedUrls);
  if (urlError) {
    toast(urlError, "error");
    return;
  }
  busy.value = true;
  try {
    const models = accountForm.models.serialize();
    const taskConfig = accountForm.task_config.serialize();
    const config = accountForm.config.serialize();
    const body = {
      template_ids: [...accountForm.template_ids],
      name: accountForm.name.trim(),
      base_urls: trimmedUrls,
      model_mapping: accountForm.mapping.serialize(),
      models,
      task_config: taskConfig,
      config,
      weight: Number(accountForm.weight),
      priority: Number(accountForm.priority),
      status: accountForm.status,
    };
    let res: { id: string };
    if (accountForm.id) {
      res = await api<{ id: string }>(`/api/provider-accounts/${accountForm.id}`, {
        method: "PATCH",
        body,
      });
      toast(t("providers.accountUpdated"), "success");
    } else {
      res = await api<{ id: string }>("/api/provider-accounts", { method: "POST", body });
      toast(t("providers.accountCreated"), "success");
      selectedId.value = res.id;
    }
    await load();
    await loadDetail();
    if (detail.value) await selectAccount(detail.value.id);
  } catch (e: any) {
    toast(e.message, "error");
  } finally {
    busy.value = false;
  }
}

async function deleteAccount(a: ProviderAccount): Promise<void> {
  const ok = await confirmDialog({
    title: t("providers.accountDeleteConfirm", { name: a.name }),
    confirmText: t("common.delete"),
  });
  if (!ok) return;
  try {
    await api(`/api/provider-accounts/${a.id}`, { method: "DELETE" });
    toast(t("providers.accountDeleted"), "success");
    if (selectedId.value === a.id) {
      selectedId.value = "";
      detail.value = null;
      resetAccountForm();
      resetKeyForm();
    }
    await load();
  } catch (e: any) {
    toast(e.message, "error");
  }
}

function editKey(k: ProviderKey): void {
  keyForm.id = k.id;
  keyForm.name = k.name;
  keyForm.secret = "";
  keyForm.weight = k.weight;
  keyForm.protocols = [...(k.protocols || [])];
  keyForm.models.load(k.models || []);
  keyForm.auth_style = k.auth_style || "bearer";
  keyForm.taskCredentials = {
    checkin: { ...(k.task_credential_bindings?.checkin || {}) },
    balance: { ...(k.task_credential_bindings?.balance || {}) },
  };
  keyForm.configuredTaskCredentials = {
    checkin: k.configured_task_credentials?.checkin || [],
    balance: k.configured_task_credentials?.balance || [],
  };
}

async function saveKey(): Promise<void> {
  if (!selectedId.value) return;
  if (!keyForm.id && !keyForm.secret.trim()) {
    toast(t("providers.secretRequired"), "error");
    return;
  }
  const fieldError = detail.value?.models?.length ? null : firstError([keyForm.models.validate()]);
  if (fieldError) {
    toast(fieldError, "error");
    return;
  }
  busy.value = true;
  try {
    const payload: Record<string, unknown> = {
      name: keyForm.name.trim() || "default",
      weight: Number(keyForm.weight),
      protocols: [...keyForm.protocols],
      ...(detail.value?.models?.length ? {} : { models: keyForm.models.serialize() }),
      auth_style: keyForm.auth_style,
    };
    const taskConfig: Record<string, unknown> = {};
    for (const type of ["checkin", "balance"] as const) {
      const current = keyForm.taskCredentials[type] || {};
      const configured = new Set(keyForm.configuredTaskCredentials[type] || []);
      const credentials: Record<string, string | null> = {};
      for (const name of configured) {
        credentials[name] = current[name]?.trim() ? current[name]!.trim() : null;
      }
      for (const [name, value] of Object.entries(current)) {
        if (!configured.has(name) && value?.trim()) credentials[name] = value.trim();
      }
      if (Object.keys(credentials).length) taskConfig[type] = { credentials };
    }
    if (Object.keys(taskConfig).length) payload.task_config = taskConfig;
    if (keyForm.id) {
      await api(`/api/provider-keys/${keyForm.id}`, { method: "PATCH", body: payload });
      toast(t("providers.keyUpdated"), "success");
    } else {
      payload.secret = keyForm.secret.trim();
      const res = await api<{ prefix: string }>(
        `/api/provider-accounts/${selectedId.value}/keys`,
        { method: "POST", body: payload },
      );
      toast(t("providers.keyAdded", { prefix: res.prefix }), "success");
    }
    resetKeyForm();
    await loadDetail();
  } catch (e: any) {
    toast(e.message, "error");
  } finally {
    busy.value = false;
  }
}

async function setKeyStatus(k: { id: string }, status: string): Promise<void> {
  try {
    await api(`/api/provider-keys/${k.id}`, { method: "PATCH", body: { status } });
    toast(t("providers.keyStatusChanged", { status: enumLabel("status", status) }), "success");
    await loadDetail();
  } catch (e: any) {
    toast(e.message, "error");
  }
}

async function deleteKey(k: { id: string; name: string; prefix: string }): Promise<void> {
  const ok = await confirmDialog({
    title: t("providers.keyDeleteConfirm", { name: k.name, prefix: k.prefix }),
    confirmText: t("common.delete"),
  });
  if (!ok) return;
  try {
    await api(`/api/provider-keys/${k.id}`, { method: "DELETE" });
    toast(t("providers.keyDeleted"), "success");
    if (keyForm.id === k.id) resetKeyForm();
    await loadDetail();
  } catch (e: any) {
    toast(e.message, "error");
  }
}

async function enqueueTask(type: TaskType): Promise<void> {
  if (busy.value || !accountForm.id || accountForm.id !== selectedId.value) return;
  busy.value = true;
  try {
    const res = await api<{ task_id: string }>(`/api/provider-accounts/${selectedId.value}/tasks`, {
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
  } catch (e: any) {
    toast(e.message, "error");
  } finally {
    busy.value = false;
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
                <TableHead>{{ t("providers.template") }}</TableHead>
                <TableHead>{{ t("providers.baseUrl") }}</TableHead>
                <TableHead class="text-right">{{ t("common.weight") }}</TableHead>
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
                <TableCell>
                  {{
                    a.template_names && a.template_names.length
                      ? a.template_names.join(", ")
                      : a.template_name || "-"
                  }}
                </TableCell>
                <TableCell class="max-w-[240px] truncate font-mono text-xs">
                  {{ (a.base_urls || []).join(", ") || a.endpoint || "-" }}
                </TableCell>
                <TableCell class="text-right tabular-nums">{{ a.weight }}</TableCell>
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
              <Label for="acct-name">{{ t("common.name") }}</Label>
              <Input id="acct-name" v-model="accountForm.name" placeholder="account-1" required />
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
            <div class="grid gap-2">
              <Label for="acct-priority">{{ t("common.priority") }}</Label>
              <Input id="acct-priority" v-model="accountForm.priority" type="number" min="0" />
            </div>
            <div class="grid gap-2">
              <Label for="acct-weight">{{ t("common.weight") }}</Label>
              <Input id="acct-weight" v-model="accountForm.weight" type="number" min="1" />
            </div>
          </div>

          <div class="grid gap-3">
            <div class="grid gap-2">
              <Label>{{ t("providers.templatesOrdered") }}</Label>
              <div class="grid gap-1 rounded-lg border p-3">
                <div
                  v-for="tpl in templates"
                  :key="tpl.id"
                  class="flex items-center gap-2 py-0.5"
                >
                  <Checkbox
                    :model-value="accountForm.template_ids.includes(tpl.id)"
                    @update:model-value="
                      (v) =>
                        (accountForm.template_ids = toggleOrdered(
                          accountForm.template_ids,
                          tpl.id,
                          !!v,
                        ))
                    "
                  />
                  <span class="text-sm">{{ tpl.name }}</span>
                  <template v-if="accountForm.template_ids.includes(tpl.id)">
                    <Badge variant="secondary">
                      #{{ accountForm.template_ids.indexOf(tpl.id) + 1 }}
                    </Badge>
                    <Button
                      type="button"
                      variant="ghost"
                      size="sm"
                      class="h-6 px-2"
                      :disabled="accountForm.template_ids.indexOf(tpl.id) === 0"
                      :title="t('providers.moveUp')"
                      @click="
                        accountForm.template_ids = moveOrdered(
                          accountForm.template_ids,
                          accountForm.template_ids.indexOf(tpl.id),
                          -1,
                        )
                      "
                    >
                      ↑
                    </Button>
                    <Button
                      type="button"
                      variant="ghost"
                      size="sm"
                      class="h-6 px-2"
                      :disabled="
                        accountForm.template_ids.indexOf(tpl.id) ===
                        accountForm.template_ids.length - 1
                      "
                      :title="t('providers.moveDown')"
                      @click="
                        accountForm.template_ids = moveOrdered(
                          accountForm.template_ids,
                          accountForm.template_ids.indexOf(tpl.id),
                          1,
                        )
                      "
                    >
                      ↓
                    </Button>
                  </template>
                </div>
                <p v-if="!templates.length" class="text-xs text-muted-foreground">
                  {{ t("providers.noTemplates") }}
                </p>
              </div>
              <p class="text-xs text-muted-foreground">{{ t("providers.templatesOrderedHint") }}</p>
            </div>

          </div>

          <div class="grid gap-3 lg:grid-cols-2">
            <div class="grid gap-2">
              <Label for="acct-base-urls">{{ t("providers.baseUrlsOrdered") }}</Label>
              <TagListEditor
                id="acct-base-urls"
                v-model="accountForm.base_urls"
                :placeholder="t('providers.baseUrlPlaceholder')"
                :validate-item="baseUrlError"
              />
              <p class="text-xs text-muted-foreground">{{ t("providers.baseUrlsHint") }}</p>
            </div>
            <div class="grid gap-2">
              <AdvancedJsonField
                :controller="accountForm.models"
                :label="t('providers.modelsLabel')"
                :hint="t('providers.modelsHint')"
                :rows="8"
              >
                <TagListEditor v-model="accountForm.models.form" :placeholder="t('providers.modelsAddPlaceholder')" />
              </AdvancedJsonField>
            </div>
          </div>

          <AdvancedJsonField
            :controller="accountForm.mapping"
            :label="t('providers.modelMapping')"
            :hint="t('providers.modelMappingHint')"
          >
            <div class="grid gap-2">
              <div
                v-for="(row, index) in accountForm.mapping.form"
                :key="index"
                class="grid gap-2 md:grid-cols-[1fr_1fr_8rem_auto]"
              >
                <Input v-model="row.name" :placeholder="t('providers.modelMappingKey')" :aria-label="t('providers.modelMappingKey')" />
                <Input v-model="row.upstream" :placeholder="t('providers.modelMappingValue')" :aria-label="t('providers.modelMappingValue')" />
                <Select v-model="row.mode">
                  <SelectTrigger class="w-full" :aria-label="t('providers.modelMapping')"><SelectValue /></SelectTrigger>
                  <SelectContent>
                    <SelectItem value="alias">{{ t("providers.alias") }}</SelectItem>
                    <SelectItem value="replace">{{ t("providers.replace") }}</SelectItem>
                  </SelectContent>
                </Select>
                <Button type="button" variant="outline" @click="accountForm.mapping.form.splice(index, 1)">
                  {{ t("common.delete") }}
                </Button>
              </div>
              <Button
                type="button"
                variant="outline"
                class="justify-self-start"
                @click="accountForm.mapping.form.push({ name: '', upstream: '', mode: 'alias' })"
              >
                {{ t("providers.modelsAddMapped") }}
              </Button>
            </div>
          </AdvancedJsonField>

          <div class="grid gap-4">
            <div class="grid gap-3">
              <h3 class="font-medium">{{ t("providers.taskConfig") }}</h3>
              <TaskConfigFields
                :form="accountForm.task_config.form"
                :plugins="taskForms"
                :saved="accountForm.id && detail?.id === accountForm.id ? detail.task_config : undefined"
                :busy="busy || accountForm.id !== selectedId"
                @enqueue="enqueueTask"
                id-prefix="acct-task"
              />
            </div>
            <div class="rounded-lg border p-3">
              <AdvancedJsonField
                :controller="accountForm.config"
                :label="t('providers.layerConfigLabel')"
                :hint="t('providers.layerConfigHint')"
                :rows="12"
              >
                <LayerConfigFields
                  :form="accountForm.config.form"
                  :inherited="inherited"
                  :provider-options="providerOptions"
                  id-prefix="acct-config"
                />
              </AdvancedJsonField>
            </div>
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
        <CardTitle class="flex items-center gap-2">
          <RadioTowerIcon class="size-4" />
          {{ t("settings.markersTitle") }}
        </CardTitle>
        <CardDescription>{{ t("settings.markersSubtitle") }}</CardDescription>
      </CardHeader>
      <CardContent>
        <div class="rounded-lg border">
          <Table>
            <TableHeader>
              <TableRow>
                <TableHead>{{ t("settings.markersKey") }}</TableHead>
                <TableHead>{{ t("settings.markersModel") }}</TableHead>
                <TableHead>{{ t("settings.markersProtocol") }}</TableHead>
                <TableHead>{{ t("settings.markersFeature") }}</TableHead>
                <TableHead>{{ t("settings.markersMarkedAt") }}</TableHead>
                <TableHead>{{ t("settings.markersExpiresAt") }}</TableHead>
                <TableHead class="text-right"></TableHead>
              </TableRow>
            </TableHeader>
            <TableBody>
              <TableRow
                v-for="marker in markers.filter((item) => item.provider_account_id === detail?.id)"
                :key="marker.id"
              >
                <TableCell class="font-mono text-xs">{{ marker.key_prefix || "-" }}</TableCell>
                <TableCell class="font-mono text-xs">{{ marker.model }}</TableCell>
                <TableCell class="font-mono text-xs">{{ marker.protocol }}</TableCell>
                <TableCell class="font-mono text-xs">{{ marker.feature }}</TableCell>
                <TableCell class="text-xs tabular-nums">{{ marker.marked_at }}</TableCell>
                <TableCell class="text-xs tabular-nums">
                  <span>{{ marker.expires_at }}</span>
                  <span v-if="marker.expired" class="ml-1 text-destructive">
                    ({{ t("settings.markersExpired") }})
                  </span>
                </TableCell>
                <TableCell class="text-right">
                  <Button
                    variant="outline"
                    size="sm"
                    :disabled="clearingMarker === marker.id"
                    @click="clearMarker(marker.id)"
                  >
                    <Loader2Icon v-if="clearingMarker === marker.id" class="animate-spin" />
                    {{ t("settings.markersClear") }}
                  </Button>
                </TableCell>
              </TableRow>
              <TableEmpty v-if="!markers.some((item) => item.provider_account_id === detail?.id)" :colspan="7">
                {{ t("settings.markersEmpty") }}
              </TableEmpty>
            </TableBody>
          </Table>
        </div>
      </CardContent>
    </Card>

    <Card v-if="detail">
      <CardHeader>
        <CardTitle>{{ t("providers.keyPoolTitle", { name: detail.name }) }}</CardTitle>
        <CardDescription>{{ t("providers.keyPoolSubtitle") }}</CardDescription>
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
                <TableHead>{{ t("providers.protocolsColumn") }}</TableHead>
                <TableHead>{{ t("providers.modelsColumn") }}</TableHead>
                <TableHead class="text-right">{{ t("providers.failures") }}</TableHead>
                <TableHead>{{ t("providers.cooldown") }}</TableHead>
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
                <TableCell class="min-w-[140px] whitespace-normal text-xs">
                  <div>{{ protocolsText(k.protocols) }}</div>
                  <div v-if="protocolHealth(k).length" class="mt-1 flex flex-wrap gap-1">
                    <Badge
                      v-for="[proto, until] in protocolHealth(k)"
                      :key="proto"
                      variant="destructive"
                      :title="
                        t('providers.protocolUnavailable', {
                          protocol: protocolLabel(proto),
                          time: fmtTime(until),
                        })
                      "
                    >
                      {{ protocolLabel(proto) }}
                    </Badge>
                  </div>
                  <div v-if="k.auth_style" class="mt-1 text-muted-foreground">
                    {{ k.auth_style }}
                  </div>
                </TableCell>
                <TableCell
                  class="max-w-[180px] truncate text-xs"
                  :title="modelsSummary(k.models)"
                >
                  {{ modelsSummary(k.models) }}
                </TableCell>
                <TableCell class="text-right tabular-nums">{{ k.consecutive_failures }}</TableCell>
                <TableCell>
                  {{
                    k.cooldown_until && k.cooldown_until > new Date().toISOString()
                      ? fmtTime(k.cooldown_until)
                      : "-"
                  }}
                </TableCell>
                <TableCell class="max-w-[240px] truncate font-mono text-xs" :title="k.last_error || ''">
                  {{ k.last_error || "-" }}
                </TableCell>
                <TableCell class="text-right">
                  <div class="flex justify-end gap-2">
                    <Button variant="outline" size="sm" @click="editKey(k)">
                      {{ t("providers.editKey") }}
                    </Button>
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
              <TableEmpty v-if="!(detail.keys || []).length" :colspan="10">
                {{ t("providers.noKeys") }}
              </TableEmpty>
            </TableBody>
          </Table>
        </div>

        <form class="grid gap-4 rounded-lg border p-4" @submit.prevent="saveKey">
          <div class="flex flex-wrap items-center justify-between gap-2">
            <h3 class="font-medium">
              {{ keyForm.id ? t("providers.keyEditTitle") : t("providers.addKeyTitle") }}
            </h3>
            <span v-if="keyForm.id" class="text-xs text-muted-foreground">
              {{ t("providers.keySecretEditHint") }}
            </span>
          </div>
          <div class="grid gap-3 md:grid-cols-2 xl:grid-cols-4">
            <div class="grid gap-2">
              <Label for="key-name">{{ t("providers.keyName") }}</Label>
              <Input id="key-name" v-model="keyForm.name" placeholder="default" />
            </div>
            <div v-if="!keyForm.id" class="grid gap-2">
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
            <div class="grid gap-2">
              <Label for="key-weight">{{ t("common.weight") }}</Label>
              <Input id="key-weight" v-model="keyForm.weight" type="number" min="1" />
            </div>
            <div class="grid gap-2">
              <Label for="key-auth-style">{{ t("providers.keyAuthStyle") }}</Label>
              <Select v-model="keyForm.auth_style">
                <SelectTrigger id="key-auth-style" class="w-full">
                  <SelectValue />
                </SelectTrigger>
                <SelectContent>
                  <SelectItem value="bearer">bearer</SelectItem>
                  <SelectItem value="x-api-key">x-api-key</SelectItem>
                </SelectContent>
              </Select>
            </div>
          </div>
          <div class="grid gap-3 lg:grid-cols-2">
            <div class="grid gap-2">
              <Label>{{ t("providers.keyProtocols") }}</Label>
              <div class="grid gap-1 rounded-lg border p-3">
                <div
                  v-for="p in PROTOCOL_CHOICES"
                  :key="p"
                  class="flex items-center gap-2 py-0.5"
                >
                  <Checkbox
                    :model-value="keyForm.protocols.includes(p)"
                    @update:model-value="
                      (v) => (keyForm.protocols = toggleOrdered(keyForm.protocols, p, !!v))
                    "
                  />
                  <span class="text-sm">{{ protocolLabel(p) }}</span>
                  <template v-if="keyForm.protocols.includes(p)">
                    <Badge variant="secondary">
                      #{{ keyForm.protocols.indexOf(p) + 1 }}
                    </Badge>
                    <Button
                      type="button"
                      variant="ghost"
                      size="sm"
                      class="h-6 px-2"
                      :disabled="keyForm.protocols.indexOf(p) === 0"
                      :title="t('providers.moveUp')"
                      @click="
                        keyForm.protocols = moveOrdered(
                          keyForm.protocols,
                          keyForm.protocols.indexOf(p),
                          -1,
                        )
                      "
                    >
                      ↑
                    </Button>
                    <Button
                      type="button"
                      variant="ghost"
                      size="sm"
                      class="h-6 px-2"
                      :disabled="keyForm.protocols.indexOf(p) === keyForm.protocols.length - 1"
                      :title="t('providers.moveDown')"
                      @click="
                        keyForm.protocols = moveOrdered(
                          keyForm.protocols,
                          keyForm.protocols.indexOf(p),
                          1,
                        )
                      "
                    >
                      ↓
                    </Button>
                  </template>
                </div>
              </div>
              <p class="text-xs text-muted-foreground">{{ t("providers.protocolsHint") }}</p>
            </div>
            <div class="grid gap-2">
              <template v-if="detail.models?.length">
                <Label>{{ t("providers.poolModels") }}</Label>
                <Input :model-value="detail.models.join(', ')" disabled />
              </template>
              <AdvancedJsonField v-else
                :controller="keyForm.models"
                :label="t('providers.keyModels')"
                :hint="t('providers.keyModelsHint')"
                :rows="8"
              >
                <TagListEditor v-model="keyForm.models.form" :placeholder="t('providers.modelsAddPlaceholder')" />
              </AdvancedJsonField>
            </div>
          </div>
          <template v-for="taskType in KEY_TASK_TYPES" :key="taskType">
          <div v-if="keyTaskFields(taskType).length" class="grid gap-3 rounded-lg border p-3">
            <div>
              <h4 class="font-medium">{{ t(taskType === "checkin" ? "providers.task.checkin" : "providers.task.balance") }}</h4>
              <p class="text-xs text-muted-foreground">{{ t("providers.task.keyHint") }}</p>
            </div>
            <div v-for="field in keyTaskFields(taskType)" :key="field.name" class="grid gap-1.5">
              <Label :for="`key-${taskType}-${field.name}`">
                {{ field.label }}{{ field.required ? " *" : "" }}
              </Label>
              <Select
                v-if="field.name === 'telegram_account'"
                :model-value="keyForm.taskCredentials[taskType][field.name] || ''"
                @update:model-value="keyForm.taskCredentials[taskType][field.name] = String($event ?? '')"
              >
                <SelectTrigger :id="`key-${taskType}-${field.name}`">
                  <SelectValue :placeholder="t('providers.task.telegramAccountSelect')" />
                </SelectTrigger>
                <SelectContent>
                  <SelectItem v-for="account in telegramAccounts" :key="account.id" :value="account.id">
                    {{ account.label }}
                  </SelectItem>
                </SelectContent>
              </Select>
              <Select
                v-else-if="field.type === 'enum'"
                :model-value="keyForm.taskCredentials[taskType][field.name] || ''"
                @update:model-value="keyForm.taskCredentials[taskType][field.name] = String($event ?? '')"
              >
                <SelectTrigger :id="`key-${taskType}-${field.name}`">
                  <SelectValue :placeholder="field.placeholder || t('providers.task.select')" />
                </SelectTrigger>
                <SelectContent>
                  <SelectItem v-for="option in keyTaskEnumOptions(field)" :key="option.value" :value="option.value">
                    {{ option.label }}
                  </SelectItem>
                </SelectContent>
              </Select>
              <Input
                v-else
                :id="`key-${taskType}-${field.name}`"
                :model-value="keyForm.taskCredentials[taskType][field.name] || ''"
                @update:model-value="keyForm.taskCredentials[taskType][field.name] = String($event ?? '')"
                type="password"
                autocomplete="new-password"
                :required="field.required && !keyForm.configuredTaskCredentials[taskType].includes(field.name)"
                :placeholder="keyForm.configuredTaskCredentials[taskType].includes(field.name) ? t('providers.task.saved') : field.placeholder"
              />
            </div>
          </div>
          </template>
          <p v-if="telegramStatusError && keyTaskFields('checkin').some(field => field.name === 'telegram_account')" class="text-xs text-destructive">
            {{ telegramStatusError }}
          </p>
          <div class="flex flex-wrap gap-2">
            <Button type="submit" :disabled="busy">
              {{ keyForm.id ? t("providers.saveKey") : t("providers.addEncryptedKey") }}
            </Button>
            <Button v-if="keyForm.id" type="button" variant="outline" @click="resetKeyForm">
              {{ t("common.cancel") }}
            </Button>
          </div>
        </form>
      </CardContent>
    </Card>
  </div>
</template>
