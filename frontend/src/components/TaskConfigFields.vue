<script setup lang="ts">
import { computed } from "vue";
import { t } from "../i18n";
import {
  headerNameError,
  headerValueError,
  validateTaskConfig,
  type TaskActionForm,
  type TaskConfigForm,
  type TaskType,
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
import { Switch } from "@/components/ui/switch";
import KeyValueEditor from "./KeyValueEditor.vue";

const props = defineProps<{
  form: TaskConfigForm;
  idPrefix?: string;
}>();

const errors = computed(() => validateTaskConfig(props.form));
const prefix = computed(() => props.idPrefix || "task-config");

const ACTIONS: Array<{ type: TaskType; labelKey: string }> = [
  { type: "checkin", labelKey: "providers.task.checkin" },
  { type: "balance", labelKey: "providers.task.balance" },
];

function action(type: TaskType): TaskActionForm {
  return props.form[type];
}

function err(type: TaskType, field: string): string {
  return errors.value[`${type}.${field}`] || "";
}

function unknownCount(target: { unknown?: Record<string, unknown>; sidecarUnknown?: Record<string, unknown> }): number {
  return (
    Object.keys(target.unknown || {}).length + Object.keys(target.sidecarUnknown || {}).length
  );
}

const topUnknown = computed(() => unknownCount(props.form));
</script>

<template>
  <div class="grid gap-4">
    <p v-if="topUnknown" class="text-xs text-muted-foreground">
      {{ t("forms.preservedUnknown", { count: topUnknown }) }}
    </p>

    <section
      v-for="item in ACTIONS"
      :key="item.type"
      class="grid gap-3 rounded-md border p-3"
    >
      <div class="flex flex-wrap items-center justify-between gap-2">
        <h4 class="text-sm font-medium">{{ t(item.labelKey) }}</h4>
        <div class="flex items-center gap-2">
          <Switch
            :id="`${prefix}-${item.type}-enabled`"
            v-model="action(item.type).enabled"
          />
          <Label :for="`${prefix}-${item.type}-enabled`" class="font-normal">
            {{ t("providers.task.enabled") }}
          </Label>
        </div>
      </div>

      <div class="grid gap-3 md:grid-cols-2 xl:grid-cols-3">
        <div class="grid gap-1.5 md:col-span-2">
          <Label :for="`${prefix}-${item.type}-url`">{{ t("providers.task.url") }}</Label>
          <Input
            :id="`${prefix}-${item.type}-url`"
            v-model="action(item.type).url"
            type="url"
            placeholder="https://provider.example.com/checkin"
            :aria-invalid="!!err(item.type, 'url')"
          />
          <p v-if="err(item.type, 'url')" class="text-xs text-destructive">
            {{ err(item.type, "url") }}
          </p>
        </div>

        <div class="grid gap-1.5">
          <Label :for="`${prefix}-${item.type}-method`">{{ t("providers.task.method") }}</Label>
          <Input
            :id="`${prefix}-${item.type}-method`"
            v-model="action(item.type).method"
            :placeholder="t('providers.task.methodPlaceholder')"
          />
        </div>

        <div class="grid gap-1.5">
          <Label :for="`${prefix}-${item.type}-interval`">{{ t("providers.task.interval") }}</Label>
          <Input
            :id="`${prefix}-${item.type}-interval`"
            v-model="action(item.type).interval_minutes"
            type="number"
            min="1"
            step="1"
            placeholder="360"
            :aria-invalid="!!err(item.type, 'interval_minutes')"
          />
          <p v-if="err(item.type, 'interval_minutes')" class="text-xs text-destructive">
            {{ err(item.type, "interval_minutes") }}
          </p>
        </div>

        <div class="grid gap-1.5">
          <Label :for="`${prefix}-${item.type}-response-path`">
            {{ t("providers.task.responsePath") }}
          </Label>
          <Input
            :id="`${prefix}-${item.type}-response-path`"
            v-model="action(item.type).response_path"
            placeholder="data.balance"
          />
        </div>

        <div class="grid gap-1.5">
          <Label :for="`${prefix}-${item.type}-scale`">{{ t("providers.task.scale") }}</Label>
          <Input
            :id="`${prefix}-${item.type}-scale`"
            v-model="action(item.type).scale"
            type="number"
            step="any"
            placeholder="1"
            :aria-invalid="!!err(item.type, 'scale')"
          />
          <p v-if="err(item.type, 'scale')" class="text-xs text-destructive">
            {{ err(item.type, "scale") }}
          </p>
        </div>

        <div class="grid gap-1.5">
          <Label :for="`${prefix}-${item.type}-currency`">
            {{ t("providers.task.currency") }}
          </Label>
          <Input
            :id="`${prefix}-${item.type}-currency`"
            v-model="action(item.type).currency"
            placeholder="USD"
          />
        </div>
      </div>

      <div class="grid gap-2">
        <Label>{{ t("providers.task.headers") }}</Label>
        <KeyValueEditor
          v-model="action(item.type).headers.rows"
          string-only
          :key-label="t('forms.key')"
          :value-label="t('forms.value')"
          :key-placeholder="t('providers.headerNamePlaceholder')"
          :value-placeholder="t('providers.headerValuePlaceholder')"
          :validate-key="headerNameError"
          :validate-value="headerValueError"
        />
        <p
          v-if="err(item.type, 'headers.__unknown__')"
          class="text-xs text-destructive"
        >
          {{ err(item.type, "headers.__unknown__") }}
        </p>
      </div>

      <div class="grid gap-2">
        <div class="flex flex-wrap items-end gap-3">
          <div class="grid gap-1.5">
            <Label :for="`${prefix}-${item.type}-body-kind`">
              {{ t("providers.task.bodyKind") }}
            </Label>
            <Select v-model="action(item.type).bodyKind">
              <SelectTrigger :id="`${prefix}-${item.type}-body-kind`" class="w-56">
                <SelectValue />
              </SelectTrigger>
              <SelectContent>
                <SelectItem value="none">{{ t("providers.task.bodyNone") }}</SelectItem>
                <SelectItem value="string">{{ t("providers.task.bodyString") }}</SelectItem>
                <SelectItem value="object">{{ t("providers.task.bodyObject") }}</SelectItem>
                <SelectItem
                  v-if="
                    action(item.type).bodyKind === 'preserved' ||
                    action(item.type).bodyRaw !== undefined
                  "
                  value="preserved"
                >
                  {{ t("providers.task.bodyPreserved") }}
                </SelectItem>
              </SelectContent>
            </Select>
          </div>
        </div>

        <template v-if="action(item.type).bodyKind === 'string'">
          <Label :for="`${prefix}-${item.type}-body-text`">
            {{ t("providers.task.body") }}
          </Label>
          <Input
            :id="`${prefix}-${item.type}-body-text`"
            v-model="action(item.type).bodyText"
            :placeholder="t('providers.task.bodyTextPlaceholder')"
          />
        </template>

        <template v-else-if="action(item.type).bodyKind === 'object'">
          <Label>{{ t("providers.task.body") }}</Label>
          <KeyValueEditor v-model="action(item.type).bodyRows.rows" />
        </template>

        <p
          v-else-if="action(item.type).bodyKind === 'preserved'"
          class="rounded-md border border-dashed p-2 text-xs text-muted-foreground"
        >
          {{ t("forms.preservedBody") }}
        </p>
      </div>

      <p
        v-if="unknownCount(action(item.type))"
        class="text-xs text-muted-foreground"
      >
        {{ t("forms.preservedUnknown", { count: unknownCount(action(item.type)) }) }}
      </p>
    </section>
  </div>
</template>
