<script setup lang="ts">
import { computed } from "vue";
import { t } from "../i18n";
import {
  stringListErrors,
  validateRoutingConfig,
  type RoutingConfigForm,
  type RoutingListKey,
} from "../lib/jsonForms";
import { Label } from "@/components/ui/label";
import TagListEditor from "./TagListEditor.vue";

const props = defineProps<{
  form: RoutingConfigForm;
  idPrefix?: string;
}>();

const errors = computed(() => validateRoutingConfig(props.form));
const prefix = computed(() => props.idPrefix || "routing-cfg");

const LISTS: Array<{ key: RoutingListKey; labelKey: string }> = [
  { key: "allowed_protocols", labelKey: "routing.allowedProtocols" },
  { key: "allowed_accounts", labelKey: "routing.allowedAccounts" },
  { key: "exclude_accounts", labelKey: "routing.excludeAccounts" },
];

function nonEmpty(value: string): string | null {
  return value.trim() === "" ? t("forms.valueRequired") : null;
}
</script>

<template>
  <div class="grid gap-4">
    <div v-for="item in LISTS" :key="item.key" class="grid gap-2">
      <Label :for="`${prefix}-${item.key}`">{{ t(item.labelKey) }}</Label>
      <TagListEditor
        :id="`${prefix}-${item.key}`"
        v-model="form[item.key].items"
        :placeholder="t('routing.listPlaceholder')"
        :validate-item="nonEmpty"
      />
      <p class="text-xs text-muted-foreground">{{ t("routing.listHint") }}</p>
      <p v-if="errors[item.key]" class="text-xs text-destructive">{{ errors[item.key] }}</p>
    </div>
  </div>
</template>
