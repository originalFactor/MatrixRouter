<script setup lang="ts">
import { computed } from "vue";
import { PlusIcon, XIcon } from "@lucide/vue";
import { t } from "../i18n";
import {
  joinRowError,
  keyValueRowErrors,
  newRowId,
  type KeyValueRow,
  type KeyValueType,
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

const props = withDefaults(
  defineProps<{
    modelValue: KeyValueRow[];
    stringOnly?: boolean;
    keyLabel?: string;
    valueLabel?: string;
    keyPlaceholder?: string;
    valuePlaceholder?: string;
    requireValue?: boolean;
    validateKey?: (key: string) => string | null;
    validateValue?: (value: string | boolean, row: KeyValueRow) => string | null;
  }>(),
  { stringOnly: false, requireValue: false },
);

const emit = defineEmits<{
  (e: "update:modelValue", value: KeyValueRow[]): void;
}>();

const rowErrors = computed(() =>
  keyValueRowErrors(props.modelValue, {
    allowedTypes: props.stringOnly ? ["string"] : undefined,
    requireValue: props.requireValue,
    validateKey: props.validateKey,
    validateValue: props.validateValue,
  }),
);

function addRow(): void {
  const type: KeyValueType = "string";
  emit("update:modelValue", [
    ...props.modelValue,
    { id: newRowId(), key: "", type, value: "" },
  ]);
}

function removeRow(index: number): void {
  emit(
    "update:modelValue",
    props.modelValue.filter((_, i) => i !== index),
  );
}

function updateKey(index: number, key: string): void {
  const next = props.modelValue.map((row, i) => (i === index ? { ...row, key } : row));
  emit("update:modelValue", next);
}

function updateValue(index: number, value: string | boolean): void {
  const next = props.modelValue.map((row, i) => (i === index ? { ...row, value } : row));
  emit("update:modelValue", next);
}

function updateType(index: number, type: KeyValueType): void {
  const next = props.modelValue.map((row, i) => {
    if (i !== index) return row;
    let value: string | boolean = row.value;
    if (type === "boolean") {
      value = row.value === true || String(row.value).toLowerCase() === "true";
    } else if (type === "string" || type === "number") {
      value = typeof row.value === "boolean" ? (row.value ? "true" : "") : String(row.value ?? "");
    }
    return { ...row, type, value };
  });
  emit("update:modelValue", next);
}

function booleanText(value: string | boolean): string {
  if (typeof value === "boolean") return value ? "true" : "false";
  return String(value).toLowerCase() === "true" ? "true" : "false";
}

function setBoolean(index: number, raw: string): void {
  updateValue(index, raw === "true");
}

function rowMessages(row: KeyValueRow): string {
  const err = rowErrors.value[row.id];
  return err ? joinRowError(err) : "";
}
</script>

<template>
  <div class="grid gap-2">
    <div
      v-if="modelValue.length"
      class="hidden gap-2 px-1 text-xs text-muted-foreground sm:grid"
      :class="stringOnly ? 'grid-cols-[minmax(0,1fr)_minmax(0,1.4fr)_auto]' : 'grid-cols-[minmax(0,1fr)_110px_minmax(0,1.4fr)_auto]'"
    >
      <span>{{ keyLabel || t("forms.key") }}</span>
      <span v-if="!stringOnly">{{ t("forms.type") }}</span>
      <span>{{ valueLabel || t("forms.value") }}</span>
      <span class="w-9" />
    </div>
    <div
      v-for="(row, index) in modelValue"
      :key="row.id"
      class="grid items-start gap-2 rounded-md border p-2 sm:border-0 sm:p-0"
      :class="stringOnly ? 'sm:grid-cols-[minmax(0,1fr)_minmax(0,1.4fr)_auto]' : 'sm:grid-cols-[minmax(0,1fr)_110px_minmax(0,1.4fr)_auto]'"
    >
      <div class="grid gap-1">
        <Label v-if="stringOnly" class="text-xs text-muted-foreground sm:hidden">
          {{ keyLabel || t("forms.key") }}
        </Label>
        <Input
          :model-value="row.key"
          :placeholder="keyPlaceholder || t('forms.key')"
          :aria-invalid="!!rowErrors[row.id]?.key"
          @update:model-value="(v) => updateKey(index, String(v ?? ''))"
        />
      </div>
      <div v-if="!stringOnly" class="grid gap-1">
        <Label class="text-xs text-muted-foreground sm:hidden">{{ t("forms.type") }}</Label>
        <Select
          :model-value="row.type"
          @update:model-value="(v) => updateType(index, String(v) as KeyValueType)"
        >
          <SelectTrigger class="w-full" :aria-invalid="false">
            <SelectValue />
          </SelectTrigger>
          <SelectContent>
            <SelectItem value="string">{{ t("forms.typeString") }}</SelectItem>
            <SelectItem value="number">{{ t("forms.typeNumber") }}</SelectItem>
            <SelectItem value="boolean">{{ t("forms.typeBoolean") }}</SelectItem>
          </SelectContent>
        </Select>
      </div>
      <div class="grid gap-1">
        <Label v-if="stringOnly" class="text-xs text-muted-foreground sm:hidden">
          {{ valueLabel || t("forms.value") }}
        </Label>
        <Select
          v-if="!stringOnly && row.type === 'boolean'"
          :model-value="booleanText(row.value)"
          @update:model-value="(v) => setBoolean(index, String(v))"
        >
          <SelectTrigger class="w-full" :aria-invalid="!!rowErrors[row.id]?.value">
            <SelectValue />
          </SelectTrigger>
          <SelectContent>
            <SelectItem value="true">true</SelectItem>
            <SelectItem value="false">false</SelectItem>
          </SelectContent>
        </Select>
        <Input
          v-else
          :model-value="String(row.value ?? '')"
          :type="!stringOnly && row.type === 'number' ? 'number' : 'text'"
          :placeholder="valuePlaceholder || t('forms.value')"
          :aria-invalid="!!rowErrors[row.id]?.value"
          @update:model-value="(v) => updateValue(index, String(v ?? ''))"
        />
      </div>
      <Button
        type="button"
        variant="ghost"
        size="icon"
        class="size-9"
        :aria-label="t('forms.remove')"
        @click="removeRow(index)"
      >
        <XIcon class="size-4" />
      </Button>
      <p v-if="rowMessages(row)" class="text-xs text-destructive sm:col-span-full">
        {{ rowMessages(row) }}
      </p>
    </div>
    <div>
      <Button type="button" variant="outline" size="sm" @click="addRow">
        <PlusIcon class="size-4" />
        {{ t("forms.addRow") }}
      </Button>
    </div>
  </div>
</template>
