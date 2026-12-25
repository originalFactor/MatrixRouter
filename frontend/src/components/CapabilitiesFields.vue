<script setup lang="ts">
import { computed } from "vue";
import { t } from "../i18n";
import {
  CAPABILITY_BOOL_KEYS,
  validateCapabilities,
  type CapabilitiesForm,
} from "../lib/jsonForms";
import { Input } from "@/components/ui/input";
import { Label } from "@/components/ui/label";
import { Switch } from "@/components/ui/switch";
import TagListEditor from "./TagListEditor.vue";

const props = defineProps<{
  form: CapabilitiesForm;
  idPrefix?: string;
}>();

const errors = computed(() => validateCapabilities(props.form));
const prefix = computed(() => props.idPrefix || "capabilities");

function modelNameError(value: string): string | null {
  return value.trim() === "" ? t("forms.modelNameRequired") : null;
}
</script>

<template>
  <div class="grid gap-4">
    <div class="grid gap-2 sm:grid-cols-2 xl:grid-cols-4">
      <div v-for="key in CAPABILITY_BOOL_KEYS" :key="key" class="flex items-center gap-2 py-0.5">
        <Switch :id="`${prefix}-${key}`" v-model="form[key]" />
        <Label :for="`${prefix}-${key}`" class="font-normal">
          {{ t(`providers.cap.${key}`) }}
        </Label>
      </div>
    </div>

    <div class="grid gap-3 md:grid-cols-2">
      <div class="grid gap-2">
        <Label :for="`${prefix}-max-context`">{{ t("providers.cap.maxContextTokens") }}</Label>
        <Input
          :id="`${prefix}-max-context`"
          v-model="form.max_context_tokens"
          type="number"
          min="0"
          step="1"
          placeholder="0"
          :aria-invalid="!!errors.max_context_tokens"
        />
        <p class="text-xs text-muted-foreground">{{ t("providers.cap.maxContextHint") }}</p>
        <p v-if="errors.max_context_tokens" class="text-xs text-destructive">
          {{ errors.max_context_tokens }}
        </p>
      </div>
      <div class="grid gap-2">
        <Label>{{ t("providers.capModels") }}</Label>
        <TagListEditor
          v-model="form.models"
          :placeholder="t('providers.modelsAddPlaceholder')"
          :validate-item="modelNameError"
        />
        <p class="text-xs text-muted-foreground">{{ t("providers.capModelsHint") }}</p>
        <p v-if="errors.models" class="text-xs text-destructive">{{ errors.models }}</p>
      </div>
    </div>
  </div>
</template>
