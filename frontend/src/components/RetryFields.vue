<script setup lang="ts">
import { computed } from "vue";
import { inheritPlaceholder } from "../lib/providerDefaults";
import type { JsonObject } from "../types/api";
import { t } from "../i18n";
import { validateRetry, type RetryForm } from "../lib/jsonForms";
import { Input } from "@/components/ui/input";
import { Label } from "@/components/ui/label";

const props = defineProps<{
  form: RetryForm;
  inherited?: JsonObject;
  idPrefix?: string;
}>();

const errors = computed(() => validateRetry(props.form));
const prefix = computed(() => props.idPrefix || "retry");

const FIELDS: Array<{
  key: keyof Pick<RetryForm, "max_attempts" | "backoff_ms" | "backoff_multiplier" | "max_backoff_ms">;
  min: string;
  max: string;
  step: string;
}> = [
  { key: "max_attempts", min: "1", max: "20", step: "1" },
  { key: "backoff_ms", min: "0", max: "600000", step: "1" },
  { key: "backoff_multiplier", min: "1", max: "10", step: "0.1" },
  { key: "max_backoff_ms", min: "0", max: "600000", step: "1" },
];
</script>

<template>
  <div class="grid gap-3 sm:grid-cols-2">
    <div v-for="field in FIELDS" :key="field.key" class="grid gap-1.5">
      <Label :for="`${prefix}-${field.key}`">{{ t(`providers.retry.${field.key}`) }}</Label>
      <Input
        :id="`${prefix}-${field.key}`"
        v-model="form[field.key]"
        type="number"
        :min="field.min"
        :max="field.max"
        :step="field.step"
        :placeholder="inheritPlaceholder(inherited?.[field.key])"
        :aria-invalid="!!errors[field.key]"
      />
      <p v-if="errors[field.key]" class="text-xs text-destructive">{{ errors[field.key] }}</p>
    </div>
  </div>
</template>
