<script setup lang="ts">
import ConfigMenu from "@/components/ConfigMenu.vue";
import ConfigSection from "@/components/ConfigSection.vue";
import { CalendarCheckIcon, MessageCircleIcon, WalletIcon } from "@lucide/vue";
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
  type TelegramTaskForm,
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
  telegramAccounts?: Array<{ id: string; label: string }>;
  telegramStatusError?: string;
}>();

const emit = defineEmits<{ enqueue: [type: TaskType] }>();
const savedForm = computed(() => taskConfigFromJson(props.saved));

function needsSave(type: TaskType) {
  if (type === "telegram") {
    const saved = savedForm.value.telegram;
    const current = props.form.telegram;
    return current.account !== saved.account || current.bot !== saved.bot ||
      current.command !== saved.command || current.buttonText !== saved.buttonText ||
      current.enabled !== saved.enabled || current.interval !== saved.interval;
  }
  const saved = savedForm.value[type];
  const current = action(type);
  return current.pluginId !== saved.pluginId || current.url !== saved.url ||
    current.enabled !== saved.enabled || current.interval_minutes !== saved.interval_minutes;
}

const errors = computed(() => validateTaskConfig(props.form));
const prefix = computed(() => props.idPrefix || "task-config");

const ACTIONS: Array<{ type: TaskType; labelKey: string }> = [
  { type: "checkin", labelKey: "providers.task.checkin" },
  { type: "balance", labelKey: "providers.task.balance" },
  { type: "telegram", labelKey: "providers.task.telegram" },
];

function action(type: TaskType): TaskActionForm {
  return props.form[type] as TaskActionForm;
}

function telegram(): TelegramTaskForm {
  return props.form.telegram;
}

function err(type: TaskType, field: string): string {
  return errors.value[`${type}.${field}`] || "";
}

function telegramErr(field: string): string {
  return errors.value[`telegram.${field}`] || "";
}

function enabled(type: TaskType): boolean {
  return type === "telegram" ? telegram().enabled : action(type).enabled;
}

function options(type: TaskType) {
  if (type === "telegram") return [];
  return Object.entries(props.plugins[type] || {}).filter(([, plugin]) => plugin.fields);
}

function fields(type: TaskType) {
  if (type === "telegram") return undefined;
  return props.plugins[type]?.[action(type).pluginId]?.fields;
}

function selectPlugin(type: TaskType, id: string) {
  if (type === "telegram") return;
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
      :icon="item.type === 'checkin' ? CalendarCheckIcon : item.type === 'balance' ? WalletIcon : MessageCircleIcon"
      :title="t(item.labelKey)"
      :enabled="enabled(item.type)"
      :invalid="Object.keys(errors).some(key => key.startsWith(item.type + '.'))"
    >
      <template v-if="item.type === 'telegram'">
        <div class="flex items-center gap-2">
          <Switch :id="`${prefix}-telegram-enabled`" v-model="telegram().enabled" />
          <Label :for="`${prefix}-telegram-enabled`" class="font-normal">{{ t("providers.task.enabled") }}</Label>
        </div>
        <p v-if="props.telegramStatusError" class="text-xs text-destructive">
          {{ props.telegramStatusError }}
        </p>
        <div class="grid gap-3 md:grid-cols-2">
          <div class="grid gap-1.5">
            <Label :for="`${prefix}-telegram-account`">{{ t("providers.task.telegramAccount") }}</Label>
            <Select v-model="telegram().account">
              <SelectTrigger :id="`${prefix}-telegram-account`" class="w-full"><SelectValue :placeholder="t('providers.task.telegramAccountSelect')" /></SelectTrigger>
              <SelectContent>
                <SelectItem v-for="account in props.telegramAccounts || []" :key="account.id" :value="account.id">{{ account.label }}</SelectItem>
              </SelectContent>
            </Select>
            <p v-if="telegramErr('account')" class="text-xs text-destructive">{{ telegramErr("account") }}</p>
          </div>
          <div class="grid gap-1.5">
            <Label :for="`${prefix}-telegram-bot`">{{ t("providers.task.telegramBot") }}</Label>
            <Input :id="`${prefix}-telegram-bot`" v-model="telegram().bot" placeholder="bot_name" />
            <p v-if="telegramErr('bot')" class="text-xs text-destructive">{{ telegramErr("bot") }}</p>
          </div>
          <div class="grid gap-1.5">
            <Label :for="`${prefix}-telegram-command`">{{ t("providers.task.telegramCommand") }}</Label>
            <Input :id="`${prefix}-telegram-command`" v-model="telegram().command" placeholder="/checkin" />
            <p v-if="telegramErr('command')" class="text-xs text-destructive">{{ telegramErr("command") }}</p>
          </div>
          <div class="grid gap-1.5">
            <Label :for="`${prefix}-telegram-button`">{{ t("providers.task.telegramButton") }}</Label>
            <Input :id="`${prefix}-telegram-button`" v-model="telegram().buttonText" />
          </div>
        </div>
        <div v-if="telegram().enabled" class="grid gap-1.5">
          <Label :for="`${prefix}-telegram-interval`">{{ t("providers.task.interval") }}</Label>
          <Input :id="`${prefix}-telegram-interval`" v-model="telegram().interval" type="number" min="1" placeholder="1440" />
          <p v-if="telegramErr('interval')" class="text-xs text-destructive">{{ telegramErr("interval") }}</p>
        </div>
        <p v-if="needsSave(item.type)" class="text-xs text-muted-foreground">{{ t("providers.task.saveFirst") }}</p>
        <Button v-else type="button" variant="outline" size="sm" class="justify-self-start" :disabled="busy" @click="emit('enqueue', item.type)">
          {{ t("providers.enqueueCheckin") }}
        </Button>
      </template>
      <template v-else>
        <div class="flex items-center gap-2">
          <Switch
            :id="`${prefix}-${item.type}-enabled`"
            v-model="action(item.type).enabled"
            :disabled="!action(item.type).pluginId && !action(item.type).url"
          />
          <Label :for="`${prefix}-${item.type}-enabled`" class="font-normal">{{ t("providers.task.enabled") }}</Label>
        </div>
        <div class="grid gap-1.5">
          <Label :for="`${prefix}-${item.type}-plugin`">{{ t("providers.task.plugin") }}</Label>
          <Select :model-value="action(item.type).pluginId || ''" @update:model-value="selectPlugin(item.type, String($event ?? ''))">
            <SelectTrigger :id="`${prefix}-${item.type}-plugin`" class="w-full"><SelectValue :placeholder="t('providers.task.select')" /></SelectTrigger>
            <SelectContent>
              <SelectItem v-if="action(item.type).pluginId && !fields(item.type)" :value="action(item.type).pluginId" disabled>{{ action(item.type).pluginId }} · {{ t("providers.task.unavailable") }}</SelectItem>
              <SelectItem v-for="[id, plugin] in options(item.type)" :key="id" :value="id">{{ plugin.name }} ({{ id }})</SelectItem>
            </SelectContent>
          </Select>
          <button v-if="action(item.type).pluginId" type="button" class="justify-self-start text-xs text-muted-foreground underline" @click="selectPlugin(item.type, '')">{{ t("providers.task.remove") }}</button>
          <p v-if="action(item.type).url && !action(item.type).pluginId" class="text-xs text-muted-foreground">{{ t("providers.task.legacy") }}</p>
          <p v-if="!options(item.type).length" class="text-xs text-muted-foreground">{{ t("providers.task.empty") }}</p>
        </div>
        <div v-if="action(item.type).enabled" class="grid gap-1.5">
          <Label :for="`${prefix}-${item.type}-interval`">{{ t("providers.task.interval") }}</Label>
          <Input :id="`${prefix}-${item.type}-interval`" v-model="action(item.type).interval_minutes" type="number" min="1" placeholder="360" />
          <p v-if="err(item.type, 'interval_minutes')" class="text-xs text-destructive">{{ err(item.type, "interval_minutes") }}</p>
        </div>
        <p v-if="needsSave(item.type)" class="text-xs text-muted-foreground">{{ t("providers.task.saveFirst") }}</p>
        <Button v-else-if="action(item.type).url || fields(item.type)" type="button" variant="outline" size="sm" class="justify-self-start" :disabled="busy" @click="emit('enqueue', item.type)">
          {{ t(item.type === "checkin" ? "providers.enqueueCheckin" : "providers.enqueueBalance") }}
        </Button>
      </template>
    </ConfigSection>
  </ConfigMenu>
</template>
