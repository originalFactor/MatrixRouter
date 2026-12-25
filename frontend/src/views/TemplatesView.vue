<script setup lang="ts">
import { onMounted, reactive, ref } from "vue";
import { RefreshCwIcon } from "@lucide/vue";
import { api } from "../api";
import type { ProviderTemplate } from "../types/api";
import { t } from "../i18n";
import { toast } from "../store";
import { confirmDialog } from "../lib/confirm";
import {
  capabilitiesCodec,
  cloneJson,
  createJsonField,
  firstError,
  headersCodec,
  headerNameError,
  headerValueError,
  modelMappingCodec,
  nonEmptyStringError,
  retryCodec,
  timeoutsCodec,
  type CapabilitiesForm,
  type JsonFieldController,
  type JsonObject,
  type KeyValueState,
  type RetryForm,
  type TimeoutsForm,
} from "../lib/jsonForms";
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
  Table,
  TableBody,
  TableCell,
  TableEmpty,
  TableHead,
  TableHeader,
  TableRow,
} from "@/components/ui/table";
import AdvancedJsonField from "../components/AdvancedJsonField.vue";
import CapabilitiesFields from "../components/CapabilitiesFields.vue";
import KeyValueEditor from "../components/KeyValueEditor.vue";
import RetryFields from "../components/RetryFields.vue";
import StatusBadge from "../components/StatusBadge.vue";
import TimeoutsFields from "../components/TimeoutsFields.vue";

interface TemplateForm {
  id: string;
  name: string;
  capabilities: JsonFieldController<CapabilitiesForm, JsonObject>;
  model_mapping: JsonFieldController<KeyValueState, JsonObject>;
  nonsecret_headers: JsonFieldController<KeyValueState, JsonObject>;
  timeouts: JsonFieldController<TimeoutsForm, JsonObject>;
  retry: JsonFieldController<RetryForm, JsonObject>;
  compaction_max_items: string | number;
  compaction_keep_recent: string | number;
  compaction_summary_model: string;
  compaction_cache_ttl_hours: string | number;
  compaction_unknown: JsonObject;
}

function blankForm(): TemplateForm {
  return {
    id: "",
    name: "",
    capabilities: createJsonField(capabilitiesCodec, {}),
    model_mapping: createJsonField(modelMappingCodec, {}),
    nonsecret_headers: createJsonField(headersCodec, {}),
    timeouts: createJsonField(timeoutsCodec, {}),
    retry: createJsonField(retryCodec, {}),
    compaction_max_items: "",
    compaction_keep_recent: "",
    compaction_summary_model: "",
    compaction_cache_ttl_hours: "",
    compaction_unknown: {},
  };
}

const templates = ref<ProviderTemplate[]>([]);
const busy = ref(false);
const tplForm = reactive<TemplateForm>(blankForm());

function summaryText(value: unknown): string {
  if (!value || typeof value !== "object" || Array.isArray(value)) return "-";
  const keys = Object.keys(value as Record<string, unknown>);
  if (!keys.length) return "-";
  return JSON.stringify(value);
}

function optionalInt(value: string | number, field: string): number | undefined {
  const s = String(value ?? "").trim();
  if (!s) return undefined;
  const n = Number(s);
  if (!Number.isFinite(n) || !Number.isInteger(n)) {
    throw new Error(t("providers.invalidNumber", { field }));
  }
  return n;
}

async function load(): Promise<void> {
  try {
    const res = await api<{ templates?: ProviderTemplate[] }>("/api/provider-templates");
    templates.value = res.templates || [];
  } catch (e: any) {
    toast(e.message, "error");
  }
}

function resetTemplateForm(): void {
  Object.assign(tplForm, blankForm());
}

function editTemplate(tpl: ProviderTemplate): void {
  const compaction = (tpl.compaction || {}) as Record<string, unknown>;
  const asText = (v: unknown): string => (v === null || v === undefined ? "" : String(v));
  const {
    max_items,
    keep_recent_items,
    summary_model,
    cache_ttl_hours,
    ...unknownCompaction
  } = compaction;
  Object.assign(tplForm, {
    id: tpl.id,
    name: tpl.name,
    compaction_max_items: asText(max_items),
    compaction_keep_recent: asText(keep_recent_items),
    compaction_summary_model: asText(summary_model),
    compaction_cache_ttl_hours: asText(cache_ttl_hours),
    compaction_unknown: cloneJson(unknownCompaction),
  });
  tplForm.capabilities.load(tpl.capabilities || {});
  tplForm.model_mapping.load(tpl.model_mapping || {});
  tplForm.nonsecret_headers.load(tpl.nonsecret_headers || tpl.headers || {});
  tplForm.timeouts.load(tpl.timeouts || {});
  tplForm.retry.load(tpl.retry || {});
}

function buildCompaction(): JsonObject {
  const compaction: JsonObject = cloneJson(tplForm.compaction_unknown || {});
  const maxItems = optionalInt(
    tplForm.compaction_max_items,
    t("providers.compactionMaxItems"),
  );
  if (maxItems !== undefined) {
    if (maxItems < 2) throw new Error(t("forms.integerMin", { min: 2 }));
    compaction.max_items = maxItems;
  }
  const keepRecent = optionalInt(
    tplForm.compaction_keep_recent,
    t("providers.compactionKeepRecent"),
  );
  if (keepRecent !== undefined) {
    if (keepRecent < 0) throw new Error(t("forms.integerMin", { min: 0 }));
    compaction.keep_recent_items = keepRecent;
  }
  if (
    maxItems !== undefined &&
    keepRecent !== undefined &&
    keepRecent >= maxItems
  ) {
    throw new Error(t("forms.compactionKeepLess"));
  }
  const summaryModel = String(tplForm.compaction_summary_model ?? "").trim();
  if (summaryModel) compaction.summary_model = summaryModel;
  const cacheTtl = optionalInt(
    tplForm.compaction_cache_ttl_hours,
    t("providers.compactionCacheTtlHours"),
  );
  if (cacheTtl !== undefined) {
    if (cacheTtl < 1) throw new Error(t("forms.integerMin", { min: 1 }));
    compaction.cache_ttl_hours = cacheTtl;
  }
  return compaction;
}

async function saveTemplate(): Promise<void> {
  const fieldError = firstError([
    tplForm.capabilities.validate(),
    tplForm.model_mapping.validate(),
    tplForm.nonsecret_headers.validate(),
    tplForm.timeouts.validate(),
    tplForm.retry.validate(),
  ]);
  if (fieldError) {
    toast(fieldError, "error");
    return;
  }
  busy.value = true;
  try {
    const compaction = buildCompaction();
    const body = {
      name: tplForm.name.trim(),
      model_mapping: tplForm.model_mapping.serialize(),
      capabilities: tplForm.capabilities.serialize(),
      nonsecret_headers: tplForm.nonsecret_headers.serialize(),
      timeouts: tplForm.timeouts.serialize(),
      retry: tplForm.retry.serialize(),
      compaction,
    };
    if (!body.name) throw new Error(t("providers.templateRequired"));
    if (tplForm.id) {
      await api(`/api/provider-templates/${tplForm.id}`, { method: "PATCH", body });
      toast(t("providers.templateUpdated"), "success");
    } else {
      await api("/api/provider-templates", { method: "POST", body });
      toast(t("providers.templateCreated"), "success");
    }
    resetTemplateForm();
    await load();
  } catch (e: any) {
    toast(e.message, "error");
  } finally {
    busy.value = false;
  }
}

async function deleteTemplate(tpl: ProviderTemplate): Promise<void> {
  const ok = await confirmDialog({
    title: t("providers.templateDeleteConfirm", { name: tpl.name }),
    confirmText: t("common.delete"),
  });
  if (!ok) return;
  try {
    await api(`/api/provider-templates/${tpl.id}`, { method: "DELETE" });
    toast(t("providers.templateDeleted"), "success");
    if (tplForm.id === tpl.id) resetTemplateForm();
    await load();
  } catch (e: any) {
    toast(e.message, "error");
  }
}

onMounted(load);
</script>

<template>
  <div class="grid gap-6">
    <Card>
      <CardHeader>
        <CardTitle>{{ t("providers.templates") }}</CardTitle>
        <CardDescription>{{ t("providers.templatesSubtitle") }}</CardDescription>
        <CardAction>
          <div class="flex gap-2">
            <Button variant="outline" size="sm" @click="load">
              <RefreshCwIcon />
              {{ t("common.refresh") }}
            </Button>
            <Button variant="outline" size="sm" @click="resetTemplateForm">
              {{ t("providers.newTemplate") }}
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
                <TableHead>{{ t("providers.capabilities") }}</TableHead>
                <TableHead>{{ t("providers.modelMappingColumn") }}</TableHead>
                <TableHead>{{ t("providers.compaction") }}</TableHead>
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
                <TableCell class="font-medium">
                  <div class="flex items-center gap-2">
                    <span>{{ tpl.name }}</span>
                    <StatusBadge
                      v-if="tpl.id === 'default'"
                      status="active"
                      :label="t('providers.defaultTemplate')"
                    />
                  </div>
                </TableCell>
                <TableCell class="max-w-[260px] truncate font-mono text-xs">
                  {{ summaryText(tpl.capabilities) }}
                </TableCell>
                <TableCell class="max-w-[220px] truncate font-mono text-xs">
                  {{ summaryText(tpl.model_mapping) }}
                </TableCell>
                <TableCell class="max-w-[240px] truncate font-mono text-xs">
                  {{ summaryText(tpl.compaction) }}
                </TableCell>
                <TableCell class="text-right tabular-nums">{{ tpl.config_version }}</TableCell>
                <TableCell class="text-right">
                  <div class="flex justify-end gap-2">
                    <template v-if="tpl.id !== 'default'">
                      <Button variant="outline" size="sm" @click="editTemplate(tpl)">
                        {{ t("common.edit") }}
                      </Button>
                      <Button variant="destructive" size="sm" @click="deleteTemplate(tpl)">
                        {{ t("common.delete") }}
                      </Button>
                    </template>
                    <span v-else class="text-xs text-muted-foreground">
                      {{ t("providers.builtin") }}
                    </span>
                  </div>
                </TableCell>
              </TableRow>
              <TableEmpty v-if="!templates.length" :colspan="6">
                {{ t("providers.noTemplates") }}
              </TableEmpty>
            </TableBody>
          </Table>
        </div>

        <form class="grid gap-4 rounded-lg border p-4" @submit.prevent="saveTemplate">
          <h3 class="font-medium">
            {{ tplForm.id ? t("providers.editTemplate") : t("providers.createTemplate") }}
          </h3>
          <div class="grid gap-3 md:grid-cols-2 xl:grid-cols-3">
            <div class="grid gap-2">
              <Label for="tpl-name">{{ t("common.name") }}</Label>
              <Input
                id="tpl-name"
                v-model="tplForm.name"
                :placeholder="t('providers.namePlaceholder')"
                required
              />
            </div>
          </div>

          <div class="grid gap-4 xl:grid-cols-2">
            <div class="rounded-lg border p-3 xl:col-span-2">
              <AdvancedJsonField
                :controller="tplForm.capabilities"
                :label="t('providers.capabilitiesLabel')"
                :hint="t('providers.capabilitiesHint')"
                :rows="10"
              >
                <CapabilitiesFields
                  :form="tplForm.capabilities.form"
                  id-prefix="tpl-capabilities"
                />
              </AdvancedJsonField>
            </div>

            <div class="rounded-lg border p-3">
              <AdvancedJsonField
                :controller="tplForm.model_mapping"
                :label="t('providers.modelMapping')"
                :hint="t('providers.modelMappingHint')"
                :rows="6"
              >
                <KeyValueEditor
                  v-model="tplForm.model_mapping.form.rows"
                  string-only
                  require-value
                  :key-label="t('providers.modelMappingKey')"
                  :value-label="t('providers.modelMappingValue')"
                  :key-placeholder="t('providers.modelMappingKeyPlaceholder')"
                  :value-placeholder="t('providers.modelMappingValuePlaceholder')"
                  :validate-value="nonEmptyStringError"
                />
              </AdvancedJsonField>
            </div>

            <div class="rounded-lg border p-3">
              <AdvancedJsonField
                :controller="tplForm.nonsecret_headers"
                :label="t('providers.nonsecretHeaders')"
                :hint="t('providers.nonsecretHeadersHint')"
                :rows="6"
              >
                <KeyValueEditor
                  v-model="tplForm.nonsecret_headers.form.rows"
                  string-only
                  :key-label="t('forms.key')"
                  :value-label="t('forms.value')"
                  :key-placeholder="t('providers.headerNamePlaceholder')"
                  :value-placeholder="t('providers.headerValuePlaceholder')"
                  :validate-key="headerNameError"
                  :validate-value="headerValueError"
                />
              </AdvancedJsonField>
            </div>

            <div class="rounded-lg border p-3">
              <AdvancedJsonField
                :controller="tplForm.timeouts"
                :label="t('providers.timeoutsLabel')"
                :hint="t('providers.timeoutsHint')"
                :rows="6"
              >
                <TimeoutsFields :form="tplForm.timeouts.form" id-prefix="tpl-timeouts" />
              </AdvancedJsonField>
            </div>

            <div class="rounded-lg border p-3">
              <AdvancedJsonField
                :controller="tplForm.retry"
                :label="t('providers.retryLabel')"
                :hint="t('providers.retryHint')"
                :rows="6"
              >
                <RetryFields :form="tplForm.retry.form" id-prefix="tpl-retry" />
              </AdvancedJsonField>
            </div>
          </div>

          <div class="grid gap-3 rounded-lg border p-4">
            <div>
              <h4 class="font-medium">{{ t("providers.compaction") }}</h4>
              <p class="text-xs text-muted-foreground">{{ t("providers.compactionHint") }}</p>
            </div>
            <div class="grid gap-3 md:grid-cols-2 xl:grid-cols-4">
              <div class="grid gap-2">
                <Label for="tpl-compaction-max">{{ t("providers.compactionMaxItems") }}</Label>
                <Input
                  id="tpl-compaction-max"
                  v-model="tplForm.compaction_max_items"
                  type="number"
                  min="2"
                  :placeholder="t('providers.inheritPlaceholder')"
                />
              </div>
              <div class="grid gap-2">
                <Label for="tpl-compaction-keep">
                  {{ t("providers.compactionKeepRecent") }}
                </Label>
                <Input
                  id="tpl-compaction-keep"
                  v-model="tplForm.compaction_keep_recent"
                  type="number"
                  min="0"
                  :placeholder="t('providers.inheritPlaceholder')"
                />
              </div>
              <div class="grid gap-2">
                <Label for="tpl-compaction-model">
                  {{ t("providers.compactionSummaryModel") }}
                </Label>
                <Input
                  id="tpl-compaction-model"
                  v-model="tplForm.compaction_summary_model"
                  :placeholder="t('providers.inheritPlaceholder')"
                />
              </div>
              <div class="grid gap-2">
                <Label for="tpl-compaction-ttl">
                  {{ t("providers.compactionCacheTtlHours") }}
                </Label>
                <Input
                  id="tpl-compaction-ttl"
                  v-model="tplForm.compaction_cache_ttl_hours"
                  type="number"
                  min="1"
                  :placeholder="t('providers.inheritPlaceholder')"
                />
              </div>
            </div>
            <p
              v-if="Object.keys(tplForm.compaction_unknown).length"
              class="text-xs text-muted-foreground"
            >
              {{
                t("forms.preservedUnknown", {
                  count: Object.keys(tplForm.compaction_unknown).length,
                })
              }}
            </p>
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
  </div>
</template>
