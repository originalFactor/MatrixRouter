<script setup lang="ts">
import ConfigMenu from "@/components/ConfigMenu.vue";
import ConfigSection from "@/components/ConfigSection.vue";
import { ListIcon, TimerIcon, RepeatIcon, ShrinkIcon } from "@lucide/vue";
import type { ProviderDefaults } from "../types/api";
import { computed } from "vue";
import { t } from "../i18n";
import {
  headerNameError,
  headerValueError,
  validateLayerConfig,
  type LayerConfigForm,
} from "../lib/jsonForms";
import CompactionFields from "./CompactionFields.vue";
import KeyValueEditor from "./KeyValueEditor.vue";
import RetryFields from "./RetryFields.vue";
import TimeoutsFields from "./TimeoutsFields.vue";

const props = defineProps<{
  form: LayerConfigForm;
  inherited: ProviderDefaults;
  idPrefix?: string;
}>();

const errors = computed(() => validateLayerConfig(props.form));
const invalidSections = computed(() => new Set(Object.keys(errors.value).map(key => key.split(".")[0])));
const prefix = computed(() => props.idPrefix || "layer-config");
const extraTopLevel = computed(() => Object.keys(props.form.unknown).length);
</script>

<template>
  <ConfigMenu>
    <p v-if="extraTopLevel" class="text-xs text-muted-foreground">
      {{ t("forms.preservedUnknown", { count: extraTopLevel }) }}
    </p>

    <ConfigSection
      value="headers"
      :icon="ListIcon"
      :title="t('providers.layer.headers')"
      :invalid="invalidSections.has('headers')"
    >
      <KeyValueEditor
        v-model="form.headers.rows"
        string-only
        :key-label="t('forms.key')"
        :value-label="t('forms.value')"
        :key-placeholder="t('providers.headerNamePlaceholder')"
        :value-placeholder="t('providers.headerValuePlaceholder')"
        :validate-key="headerNameError"
        :validate-value="headerValueError"
      />
      <p v-if="errors['headers.__unknown__']" class="text-xs text-destructive">
        {{ errors["headers.__unknown__"] }}
      </p>
    </ConfigSection>

    <ConfigSection
      value="timeouts"
      :icon="TimerIcon"
      :title="t('providers.layer.timeouts')"
      :invalid="invalidSections.has('timeouts')"
    >
      <TimeoutsFields :inherited="inherited.timeouts" :form="form.timeouts" :id-prefix="`${prefix}-timeout`" />
    </ConfigSection>

    <ConfigSection
      value="retry"
      :icon="RepeatIcon"
      :title="t('providers.layer.retry')"
      :invalid="invalidSections.has('retry')"
    >
      <RetryFields :inherited="inherited.retry" :form="form.retry" :id-prefix="`${prefix}-retry`" />
    </ConfigSection>

    <ConfigSection
      value="compaction"
      :icon="ShrinkIcon"
      :title="t('providers.layer.compaction')"
      :invalid="invalidSections.has('compaction')"
    >
      <CompactionFields :inherited="inherited.compaction" :form="form.compaction" :id-prefix="`${prefix}-compaction`" />
    </ConfigSection>
  </ConfigMenu>
</template>
