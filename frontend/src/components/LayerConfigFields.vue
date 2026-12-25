<script setup lang="ts">
import { computed } from "vue";
import { ChevronRightIcon } from "@lucide/vue";
import { t } from "../i18n";
import {
  headerNameError,
  headerValueError,
  nonEmptyStringError,
  validateHeadersUnknown,
  validateLayerConfig,
  validateModelMappingUnknown,
  type LayerConfigForm,
} from "../lib/jsonForms";
import { Label } from "@/components/ui/label";
import CapabilitiesFields from "./CapabilitiesFields.vue";
import CompactionFields from "./CompactionFields.vue";
import KeyValueEditor from "./KeyValueEditor.vue";
import RetryFields from "./RetryFields.vue";
import TimeoutsFields from "./TimeoutsFields.vue";

const props = defineProps<{
  form: LayerConfigForm;
  idPrefix?: string;
}>();

const errors = computed(() => validateLayerConfig(props.form));
const headerUnknownError = computed(() => validateHeadersUnknown(props.form.headers.unknown));
const mappingUnknownError = computed(() =>
  validateModelMappingUnknown(props.form.model_mapping.unknown),
);
const prefix = computed(() => props.idPrefix || "layer-config");
const extraTopLevel = computed(() => Object.keys(props.form.unknown).length);
</script>

<template>
  <div class="grid gap-5">
    <p v-if="extraTopLevel" class="text-xs text-muted-foreground">
      {{ t("forms.preservedUnknown", { count: extraTopLevel }) }}
    </p>

    <section class="grid gap-2">
      <h4 class="text-sm font-medium">{{ t("providers.layer.headers") }}</h4>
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
      <p v-if="headerUnknownError || errors['headers.__unknown__']" class="text-xs text-destructive">
        {{ headerUnknownError || errors["headers.__unknown__"] }}
      </p>
    </section>

    <section class="grid gap-2">
      <h4 class="text-sm font-medium">{{ t("providers.layer.capabilities") }}</h4>
      <CapabilitiesFields :form="form.capabilities" :id-prefix="`${prefix}-cap`" />
    </section>

    <section class="grid gap-2">
      <h4 class="text-sm font-medium">{{ t("providers.layer.modelMapping") }}</h4>
      <KeyValueEditor
        v-model="form.model_mapping.rows"
        string-only
        require-value
        :key-label="t('providers.modelMappingKey')"
        :value-label="t('providers.modelMappingValue')"
        :key-placeholder="t('providers.modelMappingKeyPlaceholder')"
        :value-placeholder="t('providers.modelMappingValuePlaceholder')"
        :validate-value="nonEmptyStringError"
      />
      <p
        v-if="mappingUnknownError || errors['model_mapping.__unknown__']"
        class="text-xs text-destructive"
      >
        {{ mappingUnknownError || errors["model_mapping.__unknown__"] }}
      </p>
    </section>

    <section class="grid gap-2">
      <h4 class="text-sm font-medium">{{ t("providers.layer.timeouts") }}</h4>
      <TimeoutsFields :form="form.timeouts" :id-prefix="`${prefix}-timeout`" />
    </section>

    <section class="grid gap-2">
      <h4 class="text-sm font-medium">{{ t("providers.layer.retry") }}</h4>
      <RetryFields :form="form.retry" :id-prefix="`${prefix}-retry`" />
    </section>

    <details class="rounded-md border p-3">
      <summary class="flex cursor-pointer list-none items-center gap-1 text-sm font-medium">
        <ChevronRightIcon class="size-4" />
        {{ t("providers.layer.compaction") }}
      </summary>
      <div class="mt-3">
        <CompactionFields :form="form.compaction" :id-prefix="`${prefix}-compaction`" />
      </div>
    </details>
  </div>
</template>
