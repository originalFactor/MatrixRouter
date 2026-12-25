<script setup lang="ts">
import { computed } from "vue";
import { t } from "../i18n";
import {
  COMPACTION_BOOL_KEYS,
  COMPACTION_INT_KEYS,
  COMPACTION_INT_RANGES,
  COMPACTION_STRING_KEYS,
  validateCompaction,
  type CompactionBoolKey,
  type CompactionForm,
  type CompactionIntKey,
  type CompactionStringKey,
} from "../lib/jsonForms";
import { Input } from "@/components/ui/input";
import { Label } from "@/components/ui/label";
import {
  Select,
  SelectContent,
  SelectItem,
  SelectTrigger,
  SelectValue,
} from "@/components/ui/select";
import { Textarea } from "@/components/ui/textarea";

const props = defineProps<{
  form: CompactionForm;
  idPrefix?: string;
}>();

const errors = computed(() => validateCompaction(props.form));
const prefix = computed(() => props.idPrefix || "compaction");

const INT_LABELS: Record<CompactionIntKey, string> = {
  max_items: "providers.compactionMaxItems",
  keep_recent_items: "providers.compactionKeepRecent",
  summary_max_chars: "providers.compactionSummaryMaxChars",
  pack_item_max_chars: "providers.compactionPackItemMaxChars",
  pack_total_max_chars: "providers.compactionPackTotalMaxChars",
  cache_ttl_hours: "providers.compactionCacheTtlHours",
  summary_timeout_ms: "providers.compactionSummaryTimeout",
  compact_timeout_ms: "providers.compactionCompactTimeout",
  max_rounds: "providers.compactionMaxRounds",
};

const BOOL_LABELS: Record<CompactionBoolKey, string> = {
  native_trigger_enabled: "providers.compactionNativeTrigger",
  compact_endpoint_enabled: "providers.compactionEndpointEnabled",
  summary_enabled: "providers.compactionSummaryEnabled",
  pack_enabled: "providers.compactionPackEnabled",
};

const STRING_LABELS: Record<CompactionStringKey, string> = {
  compact_endpoint_path: "providers.compactionEndpointPath",
  compact_endpoint_provider: "providers.compactionEndpointProvider",
  summary_model: "providers.compactionSummaryModel",
  summary_provider: "providers.compactionSummaryProvider",
  summary_prompt: "providers.compactionSummaryPrompt",
};

const stringInputKeys: CompactionStringKey[] = [
  "compact_endpoint_path",
  "compact_endpoint_provider",
  "summary_model",
  "summary_provider",
];
</script>

<template>
  <div class="grid gap-4">
    <div class="grid gap-3 md:grid-cols-2 xl:grid-cols-3">
      <div v-for="key in COMPACTION_INT_KEYS" :key="key" class="grid gap-1.5">
        <Label :for="`${prefix}-${key}`">{{ t(INT_LABELS[key]) }}</Label>
        <Input
          :id="`${prefix}-${key}`"
          v-model="form[key]"
          type="number"
          :min="COMPACTION_INT_RANGES[key][0]"
          :max="COMPACTION_INT_RANGES[key][1]"
          step="1"
          :placeholder="t('providers.inheritPlaceholder')"
          :aria-invalid="!!errors[key]"
        />
        <p v-if="errors[key]" class="text-xs text-destructive">{{ errors[key] }}</p>
      </div>
    </div>

    <div class="grid gap-3 md:grid-cols-2 xl:grid-cols-4">
      <div v-for="key in COMPACTION_BOOL_KEYS" :key="key" class="grid gap-1.5">
        <Label :for="`${prefix}-${key}`">{{ t(BOOL_LABELS[key]) }}</Label>
        <Select v-model="form[key]">
          <SelectTrigger :id="`${prefix}-${key}`" class="w-full">
            <SelectValue />
          </SelectTrigger>
          <SelectContent>
            <SelectItem value="inherit">{{ t("forms.triStateInherit") }}</SelectItem>
            <SelectItem value="true">{{ t("forms.triStateOn") }}</SelectItem>
            <SelectItem value="false">{{ t("forms.triStateOff") }}</SelectItem>
          </SelectContent>
        </Select>
      </div>
    </div>

    <div class="grid gap-3 md:grid-cols-2 xl:grid-cols-3">
      <div v-for="key in stringInputKeys" :key="key" class="grid gap-1.5">
        <Label :for="`${prefix}-${key}`">{{ t(STRING_LABELS[key]) }}</Label>
        <Input
          :id="`${prefix}-${key}`"
          v-model="form[key]"
          :placeholder="t('providers.inheritPlaceholder')"
        />
      </div>
    </div>

    <div class="grid gap-1.5">
      <Label :for="`${prefix}-summary-prompt`">
        {{ t("providers.compactionSummaryPrompt") }}
      </Label>
      <Textarea
        :id="`${prefix}-summary-prompt`"
        v-model="form.summary_prompt"
        class="min-h-20 font-mono text-xs"
        :placeholder="t('providers.inheritPlaceholder')"
      />
    </div>
  </div>
</template>
