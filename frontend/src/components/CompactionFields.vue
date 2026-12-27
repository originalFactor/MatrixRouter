<script setup lang="ts">
import { computed } from "vue";
import { CheckIcon, ChevronsUpDownIcon } from "@lucide/vue";
import { inheritPlaceholder } from "../lib/providerDefaults";
import type { JsonObject } from "../types/api";
import { t } from "../i18n";
import {
  COMPACTION_BOOL_KEYS,
  COMPACTION_RATIOS,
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
import {
  ComboboxRoot,
  ComboboxAnchor,
  ComboboxInput,
  ComboboxPortal,
  ComboboxContent,
  ComboboxItem,
  ComboboxEmpty,
  ComboboxViewport,
} from "reka-ui";

const props = defineProps<{
  form: CompactionForm;
  inherited?: JsonObject;
  idPrefix?: string;
  providerOptions?: string[];
}>();

const errors = computed(() => validateCompaction(props.form));
const prefix = computed(() => props.idPrefix || "compaction");

const INT_LABELS: Record<CompactionIntKey, string> = {
  max_items: "providers.compactionMaxItems",
  cache_ttl_hours: "providers.compactionCacheTtlHours",
  timeout_ms: "providers.compactionTimeout",
  max_requests: "providers.maxRequests",
};

const BOOL_LABELS: Record<CompactionBoolKey, string> = {
  native_trigger_enabled: "providers.compactionNativeTrigger",
  compact_endpoint_enabled: "providers.compactionEndpointEnabled",
  summary_enabled: "providers.compactionSummaryEnabled",
  pack_enabled: "providers.compactionPackEnabled",
};

const STRING_LABELS: Record<CompactionStringKey, string> = {
  compact_endpoint_path: "providers.compactionEndpointPath",
  summary_model: "providers.compactionSummaryModel",
  summary_provider: "providers.compactionSummaryProvider",
  summary_prompt: "providers.compactionSummaryPrompt",
};

const stringInputKeys: CompactionStringKey[] = [
  "compact_endpoint_path",
  "summary_model",
];

const summaryProviderOptions = computed(() => {
  const values = ["inherit", ...(props.providerOptions || [])];
  if (props.form.summary_provider && !values.includes(props.form.summary_provider)) {
    values.push(props.form.summary_provider);
  }
  return values;
});

function summaryProviderLabel(value: string): string {
  return value === "inherit"
    ? inheritPlaceholder(props.inherited?.summary_provider)
    : value;
}
</script>

<template>
  <div class="grid gap-4">
    <div class="grid gap-3 md:grid-cols-2 xl:grid-cols-3">
      <div v-for="key in COMPACTION_RATIOS" :key="key" class="grid gap-1.5">
        <Label :for="`${prefix}-${key}`">
          {{ t(key === "target_ratio" ? "providers.targetRatio" : "providers.maxRatio") }}
        </Label>
        <Input
          :id="`${prefix}-${key}`"
          v-model="form[key]"
          type="number"
          min="0"
          max="1"
          step="any"
          :placeholder="inheritPlaceholder(inherited?.[key])"
          :aria-invalid="!!errors[key]"
        />
        <p v-if="errors[key]" class="text-xs text-destructive">{{ errors[key] }}</p>
      </div>
      <div v-for="key in COMPACTION_INT_KEYS" :key="key" class="grid gap-1.5">
        <Label :for="`${prefix}-${key}`">{{ t(INT_LABELS[key]) }}</Label>
        <Input
          :id="`${prefix}-${key}`"
          v-model="form[key]"
          type="number"
          :min="COMPACTION_INT_RANGES[key][0]"
          :max="COMPACTION_INT_RANGES[key][1]"
          step="1"
          :placeholder="inheritPlaceholder(inherited?.[key])"
          :aria-invalid="!!errors[key]"
        />
        <p v-if="errors[key]" class="text-xs text-destructive">{{ errors[key] }}</p>
      </div>
    </div>

    <p class="text-xs text-muted-foreground">{{ t("providers.ratioHint") }}</p>
    <div class="grid gap-3 md:grid-cols-2 xl:grid-cols-4">
      <div v-for="key in COMPACTION_BOOL_KEYS" :key="key" class="grid gap-1.5">
        <Label :for="`${prefix}-${key}`">{{ t(BOOL_LABELS[key]) }}</Label>
        <Select v-model="form[key]">
          <SelectTrigger :id="`${prefix}-${key}`" class="w-full">
            <SelectValue />
          </SelectTrigger>
          <SelectContent>
            <SelectItem value="inherit">{{ inheritPlaceholder(inherited?.[key]) }}</SelectItem>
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
          :placeholder="inheritPlaceholder(inherited?.[key])"
        />
      </div>
      <div class="grid gap-1.5">
        <Label :for="`${prefix}-summary-provider`">{{ t(STRING_LABELS.summary_provider) }}</Label>
        <ComboboxRoot v-model="form.summary_provider" :open-on-focus="true" :open-on-click="true">
          <ComboboxAnchor class="relative block">
            <ComboboxInput
              :id="`${prefix}-summary-provider`"
              :display-value="summaryProviderLabel"
              :placeholder="inheritPlaceholder(inherited?.summary_provider)"
              autocomplete="off"
              class="border-input dark:bg-input/30 focus-visible:border-ring focus-visible:ring-ring/50 h-9 w-full rounded-md border bg-transparent px-2.5 py-1 pr-9 text-sm outline-none focus-visible:ring-3"
            />
            <ChevronsUpDownIcon class="text-muted-foreground pointer-events-none absolute top-2.5 right-2 size-4" />
          </ComboboxAnchor>
          <ComboboxPortal>
            <ComboboxContent
              position="popper"
              :side-offset="4"
              class="bg-popover text-popover-foreground ring-foreground/10 z-50 max-h-60 min-w-(--reka-combobox-trigger-width) overflow-y-auto rounded-md shadow-md ring-1"
            >
              <ComboboxViewport class="p-1">
                <ComboboxEmpty class="text-muted-foreground px-2 py-1.5 text-sm">
                  {{ t("common.noResults") }}
                </ComboboxEmpty>
                <ComboboxItem
                  v-for="provider in summaryProviderOptions"
                  :key="provider"
                  :value="provider"
                  :text-value="summaryProviderLabel(provider)"
                  class="data-highlighted:bg-accent data-highlighted:text-accent-foreground relative flex cursor-default select-none items-center rounded-sm py-1.5 pr-8 pl-2 text-sm outline-none"
                >
                  {{ summaryProviderLabel(provider) }}
                  <CheckIcon
                    v-if="form.summary_provider === provider"
                    class="absolute right-2 size-4"
                  />
                </ComboboxItem>
              </ComboboxViewport>
            </ComboboxContent>
          </ComboboxPortal>
        </ComboboxRoot>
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
        :placeholder="inheritPlaceholder(inherited?.summary_prompt)"
      />
    </div>
  </div>
</template>
