<script setup lang="ts">
import ConfigMenu from "@/components/ConfigMenu.vue";
import ConfigSection from "@/components/ConfigSection.vue";
import { NetworkIcon, UserCheckIcon, UserMinusIcon } from "@lucide/vue";
import { computed, type Component } from "vue";
import { t } from "../i18n";
import {
  validateRoutingConfig,
  type RoutingConfigForm,
  type RoutingListKey,
} from "../lib/jsonForms";
import TagListEditor from "./TagListEditor.vue";

const props = defineProps<{
  form: RoutingConfigForm;
  idPrefix?: string;
}>();

const errors = computed(() => validateRoutingConfig(props.form));
const prefix = computed(() => props.idPrefix || "routing-cfg");

const LISTS = [
  { key: "allowed_protocols", icon: NetworkIcon, labelKey: "routing.allowedProtocols" },
  { key: "allowed_accounts", icon: UserCheckIcon, labelKey: "routing.allowedAccounts" },
  { key: "exclude_accounts", icon: UserMinusIcon, labelKey: "routing.excludeAccounts" },
] as const satisfies readonly { key: RoutingListKey; labelKey: string; icon: Component }[];

function nonEmpty(value: string): string | null {
  return value.trim() === "" ? t("forms.valueRequired") : null;
}
</script>

<template>
  <ConfigMenu>
    <ConfigSection
      v-for="item in LISTS"
      :key="item.key"
      :value="item.key"
      :icon="item.icon"
      :title="t(item.labelKey)"
      :count="form[item.key].items.length"
      :invalid="!!errors[item.key]"
    >
      <TagListEditor
        :aria-label="t(item.labelKey)"
        :id="`${prefix}-${item.key}`"
        v-model="form[item.key].items"
        :placeholder="t('routing.listPlaceholder')"
        :validate-item="nonEmpty"
      />
      <p class="text-xs text-muted-foreground">{{ t("routing.listHint") }}</p>
      <p v-if="errors[item.key]" class="text-xs text-destructive">{{ errors[item.key] }}</p>
    </ConfigSection>
  </ConfigMenu>
</template>
