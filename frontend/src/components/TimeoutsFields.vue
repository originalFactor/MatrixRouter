<script setup lang="ts">
import { computed } from "vue";
import { inheritPlaceholder } from "../lib/providerDefaults";
import type { JsonObject } from "../types/api";
import { t } from "../i18n";
import {
  TIMEOUT_KEYS,
  validateTimeouts,
  type TimeoutsForm,
} from "../lib/jsonForms";
import { Input } from "@/components/ui/input";
import { Label } from "@/components/ui/label";

const props = defineProps<{
  form: TimeoutsForm;
  inherited?: JsonObject;
  idPrefix?: string;
}>();

const errors = computed(() => validateTimeouts(props.form));
const prefix = computed(() => props.idPrefix || "timeouts");
</script>

<template>
  <div class="grid gap-3 sm:grid-cols-2">
    <div v-for="key in TIMEOUT_KEYS" :key="key" class="grid gap-1.5">
      <Label :for="`${prefix}-${key}`">{{ t(`providers.timeout.${key}`) }}</Label>
      <Input
        :id="`${prefix}-${key}`"
        v-model="form[key]"
        type="number"
        min="0"
        max="86400000"
        step="1"
        :placeholder="inheritPlaceholder(inherited?.[key])"
        :aria-invalid="!!errors[key]"
      />
      <p v-if="errors[key]" class="text-xs text-destructive">{{ errors[key] }}</p>
    </div>
  </div>
</template>
