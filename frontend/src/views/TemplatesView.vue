<script setup lang="ts">
import ConfigMenu from "@/components/ConfigMenu.vue";
import ConfigSection from "@/components/ConfigSection.vue";
import { onMounted, reactive, ref } from "vue";
import { ListIcon, RefreshCwIcon, RepeatIcon, ShrinkIcon, TimerIcon } from "@lucide/vue";
import { api } from "../api";
import type { ProviderDefaults, ProviderTemplate, ProviderTemplateList } from "../types/api";
import { t } from "../i18n";
import { revealConfigError } from "../lib/configMenu";
import { toast } from "../store";
import { confirmDialog } from "../lib/confirm";
import {
  compactionFromJson,
  serializeCompaction,
  validateCompaction,
  type CompactionForm,
  createJsonField,
  firstError,
  headersCodec,
  headerNameError,
  headerValueError,
  retryCodec,
  timeoutsCodec,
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
import CompactionFields from "../components/CompactionFields.vue";
import KeyValueEditor from "../components/KeyValueEditor.vue";
import RetryFields from "../components/RetryFields.vue";
import StatusBadge from "../components/StatusBadge.vue";
import TimeoutsFields from "../components/TimeoutsFields.vue";

interface TemplateForm {
  id: string;
  name: string;
  nonsecret_headers: JsonFieldController<KeyValueState, JsonObject>;
  timeouts: JsonFieldController<TimeoutsForm, JsonObject>;
  retry: JsonFieldController<RetryForm, JsonObject>;
  compaction: CompactionForm;
}

function blankForm(): TemplateForm {
  return {
    id: "",
    name: "",
    nonsecret_headers: createJsonField(headersCodec, {}),
    timeouts: createJsonField(timeoutsCodec, {}),
    retry: createJsonField(retryCodec, {}),
    compaction: compactionFromJson({}),
  };
}

const templates = ref<ProviderTemplate[]>([]);
const defaults = ref<ProviderDefaults>({});
const busy = ref(false);
const tplForm = reactive<TemplateForm>(blankForm());

function summaryItems(
  value: unknown,
  fields: Array<[key: string, labelKey: string]>,
): string[] {
  if (!value || typeof value !== "object" || Array.isArray(value)) {
    return [t("providers.tableInherited")];
  }
  const record = value as Record<string, unknown>;
  const items = fields
    .filter(([key]) => record[key] !== undefined && record[key] !== null && record[key] !== "")
    .map(([key, labelKey]) => `${t(labelKey)} ${String(record[key])}`);
  return items.length ? items : [t("providers.tableInherited")];
}

const timeoutSummaryFields: Array<[string, string]> = [
  ["connect_ms", "providers.timeout.connect_ms"],
  ["ttft_ms", "providers.timeout.ttft_ms"],
  ["idle_ms", "providers.timeout.idle_ms"],
  ["total_ms", "providers.timeout.total_ms"],
];

const retrySummaryFields: Array<[string, string]> = [
  ["max_attempts", "providers.retry.max_attempts"],
  ["backoff_ms", "providers.retry.backoff_ms"],
  ["backoff_multiplier", "providers.retry.backoff_multiplier"],
  ["max_backoff_ms", "providers.retry.max_backoff_ms"],
];

const compactionSummaryFields: Array<[string, string]> = [
  ["target_ratio", "providers.targetRatio"],
  ["max_ratio", "providers.maxRatio"],
  ["max_items", "providers.compactionMaxItems"],
  ["max_requests", "providers.maxRequests"],
  ["timeout_ms", "providers.compactionTimeout"],
  ["summary_model", "providers.compactionSummaryModel"],
];

async function load(): Promise<void> {
  try {
    const res = await api<ProviderTemplateList>("/api/provider-templates");
    defaults.value = res.defaults ?? {};
    templates.value = res.templates || [];
  } catch (e: any) {
    toast(e.message, "error");
  }
}

function resetTemplateForm(): void {
  Object.assign(tplForm, blankForm());
}

function editTemplate(tpl: ProviderTemplate): void {
  Object.assign(tplForm, {
    id: tpl.id,
    name: tpl.name,
    compaction: compactionFromJson(tpl.compaction),
  });
  tplForm.nonsecret_headers.load(tpl.nonsecret_headers || tpl.headers || {});
  tplForm.timeouts.load(tpl.timeouts || {});
  tplForm.retry.load(tpl.retry || {});
}

function fieldInvalid(field: JsonFieldController<unknown, unknown>): boolean {
  return field.mode === "json" ? !!field.error : !!firstError([field.validate()]);
}

async function saveTemplate(event: Event): Promise<void> {
  const fieldError = firstError([
    validateCompaction(tplForm.compaction),
    tplForm.nonsecret_headers.validate(),
    tplForm.timeouts.validate(),
    tplForm.retry.validate(),
  ]);
  if (fieldError) {
    void revealConfigError(event);
    toast(fieldError, "error");
    return;
  }
  busy.value = true;
  try {
    const compaction = serializeCompaction(tplForm.compaction);
    const body = {
      name: tplForm.name.trim(),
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
        <div class="overflow-x-auto rounded-lg border">
          <Table>
            <TableHeader>
              <TableRow>
                <TableHead>{{ t("common.name") }}</TableHead>
                <TableHead>{{ t("providers.timeoutsLabel") }}</TableHead>
                <TableHead>{{ t("providers.retryLabel") }}</TableHead>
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
                <TableCell>
                  <div class="grid gap-1 text-xs text-muted-foreground">
                    <span v-for="item in summaryItems(tpl.timeouts, timeoutSummaryFields)" :key="item">
                      {{ item }}
                    </span>
                  </div>
                </TableCell>
                <TableCell>
                  <div class="grid gap-1 text-xs text-muted-foreground">
                    <span v-for="item in summaryItems(tpl.retry, retrySummaryFields)" :key="item">
                      {{ item }}
                    </span>
                  </div>
                </TableCell>
                <TableCell>
                  <div class="grid gap-1 text-xs text-muted-foreground">
                    <span v-for="item in summaryItems(tpl.compaction, compactionSummaryFields)" :key="item">
                      {{ item }}
                    </span>
                  </div>
                </TableCell>
                <TableCell class="text-right tabular-nums">{{ tpl.config_version }}</TableCell>
                <TableCell class="text-right">
                  <div class="flex justify-end gap-2">
                    <Button variant="outline" size="sm" @click="editTemplate(tpl)">
                      {{ t("common.edit") }}
                    </Button>
                    <Button
                      v-if="tpl.id !== 'default'"
                      variant="destructive"
                      size="sm"
                      @click="deleteTemplate(tpl)"
                    >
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

          <ConfigMenu>
            <ConfigSection
              value="nonsecret_headers"
              :icon="ListIcon"
              :title="t('providers.nonsecretHeaders')"
              :description="t('providers.nonsecretHeadersHint')"
              :invalid="fieldInvalid(tplForm.nonsecret_headers)"
            >
              <AdvancedJsonField
                :controller="tplForm.nonsecret_headers"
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
            </ConfigSection>

            <ConfigSection
              value="timeouts"
              :icon="TimerIcon"
              :title="t('providers.timeoutsLabel')"
              :description="t('providers.timeoutsHint')"
              :invalid="fieldInvalid(tplForm.timeouts)"
            >
              <AdvancedJsonField
                :controller="tplForm.timeouts"
                :rows="6"
              >
                <TimeoutsFields :inherited="defaults.timeouts" :form="tplForm.timeouts.form" id-prefix="tpl-timeouts" />
              </AdvancedJsonField>
            </ConfigSection>

            <ConfigSection
              value="retry"
              :icon="RepeatIcon"
              :title="t('providers.retryLabel')"
              :description="t('providers.retryHint')"
              :invalid="fieldInvalid(tplForm.retry)"
            >
              <AdvancedJsonField
                :controller="tplForm.retry"
                :rows="6"
              >
                <RetryFields :inherited="defaults.retry" :form="tplForm.retry.form" id-prefix="tpl-retry" />
              </AdvancedJsonField>
            </ConfigSection>

            <ConfigSection
              value="compaction"
              :icon="ShrinkIcon"
              :title="t('providers.compaction')"
              :description="t('providers.compactionHint')"
              :invalid="!!firstError([validateCompaction(tplForm.compaction)])"
            >
              <CompactionFields :inherited="defaults.compaction" :form="tplForm.compaction" id-prefix="tpl-compaction" />
            </ConfigSection>
          </ConfigMenu>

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
