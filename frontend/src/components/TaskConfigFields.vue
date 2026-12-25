<script setup lang="ts">
import ConfigMenu from "@/components/ConfigMenu.vue";
import ConfigSection from "@/components/ConfigSection.vue";
import { CalendarCheckIcon, WalletIcon } from "@lucide/vue";
import { computed } from "vue";
import { t } from "../i18n";
import {
  defaultTaskActionForm,
  taskConfigFromJson,
  type JsonObject,
  type TaskForms,
  validateTaskConfig,
  type TaskActionForm,
  type TaskConfigForm,
  type TaskType,
} from "../lib/jsonForms";
import { Button } from "@/components/ui/button";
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


const props = defineProps<{
  form: TaskConfigForm;
  plugins: TaskForms;
  saved?: JsonObject;
  busy: boolean;
  idPrefix?: string;
}>();

const emit = defineEmits<{ enqueue: [type: TaskType] }>();
const savedForm = computed(() => taskConfigFromJson(props.saved));

function needsSave(type: TaskType) {
  const saved = savedForm.value[type];
  const current = action(type);
  return current.pluginId !== saved.pluginId || current.url !== saved.url ||
    current.enabled !== saved.enabled || current.interval_minutes !== saved.interval_minutes ||
    Object.values(current.credentials).some(Boolean);
}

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

function options(type: TaskType) {
  return Object.entries(props.plugins[type] || {}).filter(([, plugin]) => plugin.fields);
}

function fields(type: TaskType) {
  return props.plugins[type]?.[action(type).pluginId]?.fields;
}

function selectPlugin(type: TaskType, id: string) {
  const current = action(type);
  if (id === current.pluginId) return;
  const next = defaultTaskActionForm();
  if (id) {
    next.pluginId = id;
    next.enabled = current.enabled;
    next.interval_minutes = current.interval_minutes;
  }
  Object.assign(current, next);
}
</script>

<template>
  <ConfigMenu>
    <ConfigSection
      v-for="item in ACTIONS"
      :key="item.type"
      :value="item.type"
      :icon="item.type === 'checkin' ? CalendarCheckIcon : WalletIcon"
      :title="t(item.labelKey)"
      :enabled="action(item.type).enabled"
      :invalid="Object.keys(errors).some(key => key.startsWith(item.type + '.'))"
    >
      <div class="flex items-center gap-2">
        <Switch
          :id="`${prefix}-${item.type}-enabled`"
          v-model="action(item.type).enabled"
          :disabled="!action(item.type).pluginId && !action(item.type).url"
        />
        <Label :for="`${prefix}-${item.type}-enabled`" class="font-normal">
          {{ t("providers.task.enabled") }}
        </Label>
      </div>

      <div class="grid gap-1.5">
        <Label :for="`${prefix}-${item.type}-plugin`">{{ t("providers.task.plugin") }}</Label>
        <Select
          :model-value="action(item.type).pluginId || ''"
          @update:model-value="selectPlugin(item.type, String($event ?? ''))"
        >
          <SelectTrigger :id="`${prefix}-${item.type}-plugin`" class="w-full">
            <SelectValue :placeholder="t('providers.task.select')" />
          </SelectTrigger>
          <SelectContent>
            <SelectItem
              v-if="action(item.type).pluginId && !fields(item.type)"
              :value="action(item.type).pluginId"
              disabled
            >
              {{ action(item.type).pluginId }} · {{ t("providers.task.unavailable") }}
            </SelectItem>
            <SelectItem v-for="[id, plugin] in options(item.type)" :key="id" :value="id">
              {{ plugin.name }} ({{ id }})
            </SelectItem>
          </SelectContent>
        </Select>
        <button
          v-if="action(item.type).pluginId"
          type="button"
          class="justify-self-start text-xs text-muted-foreground underline"
          @click="selectPlugin(item.type, '')"
        >{{ t("providers.task.remove") }}</button>
        <p v-if="action(item.type).url && !action(item.type).pluginId" class="text-xs text-muted-foreground">
          {{ t("providers.task.legacy") }}
        </p>
        <p v-if="!options(item.type).length" class="text-xs text-muted-foreground">
          {{ t("providers.task.empty") }}
        </p>
      </div>
      <div v-for="field in fields(item.type)" :key="field.name" class="grid gap-1.5">
        <Label :for="`${prefix}-${item.type}-credential-${field.name}`">
          {{ field.label }}{{ field.required ? " *" : "" }}
        </Label>
        <Input
          :id="`${prefix}-${item.type}-credential-${field.name}`"
          v-model="action(item.type).credentials[field.name]"
          type="password"
          autocomplete="new-password"
          :required="field.required && !action(item.type).configured.includes(field.name)"
          :placeholder="action(item.type).configured.includes(field.name) ? t('providers.task.saved') : field.placeholder"
        />
      </div>
      <div v-if="action(item.type).enabled" class="grid gap-1.5">
        <Label :for="`${prefix}-${item.type}-interval`">{{ t("providers.task.interval") }}</Label>
        <Input
          :id="`${prefix}-${item.type}-interval`"
          v-model="action(item.type).interval_minutes"
          type="number" min="1" placeholder="360"
        />
        <p v-if="err(item.type, 'interval_minutes')" class="text-xs text-destructive">
          {{ err(item.type, "interval_minutes") }}
        </p>
      </div>
      <p v-if="needsSave(item.type)" class="text-xs text-muted-foreground">
        {{ t("providers.task.saveFirst") }}
      </p>
      <Button
        v-else-if="action(item.type).url || fields(item.type)"
        type="button"
        variant="outline"
        size="sm"
        class="justify-self-start"
        :disabled="busy"
        @click="emit('enqueue', item.type)"
      >
        {{ t(item.type === "checkin" ? "providers.enqueueCheckin" : "providers.enqueueBalance") }}
      </Button>
    </ConfigSection>
  </ConfigMenu>
</template>
