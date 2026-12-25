<script setup lang="ts">
import { computed } from "vue";
import { PlusIcon, XIcon } from "@lucide/vue";
import { t } from "../i18n";
import {
  newObjectModelEntry,
  newStringModelEntry,
  validateModelEntries,
  type ModelEntryState,
} from "../lib/jsonForms";
import { Button } from "@/components/ui/button";
import { Input } from "@/components/ui/input";
import { Label } from "@/components/ui/label";
import TagListEditor from "./TagListEditor.vue";

const props = defineProps<{
  modelValue: ModelEntryState[];
}>();

const emit = defineEmits<{
  (e: "update:modelValue", value: ModelEntryState[]): void;
}>();

const errors = computed(() => validateModelEntries(props.modelValue));
const existingStrings = computed(() =>
  props.modelValue.filter((entry) => entry.kind === "string").map((entry) => entry.name),
);

function updateEntries(next: ModelEntryState[]): void {
  emit("update:modelValue", next);
}

function patchEntry(index: number, patch: Partial<ModelEntryState>): void {
  updateEntries(props.modelValue.map((entry, i) => (i === index ? { ...entry, ...patch } : entry)));
}

function removeAt(index: number): void {
  updateEntries(props.modelValue.filter((_, i) => i !== index));
}

function addStrings(values: string[]): void {
  if (!values.length) return;
  updateEntries([...props.modelValue, ...values.map((value) => newStringModelEntry(value))]);
}

function addMapped(): void {
  updateEntries([...props.modelValue, newObjectModelEntry()]);
}

function extraKeys(entry: ModelEntryState): string {
  return Object.keys(entry.extras).join(", ");
}

function rawText(entry: ModelEntryState): string {
  try {
    return JSON.stringify(entry.raw);
  } catch {
    return String(entry.raw);
  }
}
</script>

<template>
  <div class="grid gap-2">
    <div v-if="modelValue.length" class="grid gap-2">
      <div
        v-for="(entry, index) in modelValue"
        :key="entry.id"
        class="rounded-md border p-2"
        :class="errors[entry.id] ? 'border-destructive' : ''"
      >
        <template v-if="entry.kind === 'string'">
          <div class="flex items-center gap-2">
            <Input
              :model-value="entry.name"
              :placeholder="t('providers.modelNamePlaceholder')"
              :aria-invalid="!!errors[entry.id]"
              @update:model-value="(v) => patchEntry(index, { name: String(v ?? '') })"
            />
            <Button
              type="button"
              variant="ghost"
              size="icon"
              :aria-label="t('forms.remove')"
              @click="removeAt(index)"
            >
              <XIcon class="size-4" />
            </Button>
          </div>
        </template>

        <template v-else-if="entry.kind === 'object'">
          <div class="grid gap-2">
            <div class="flex items-center justify-between gap-2">
              <span class="text-xs font-medium text-muted-foreground">
                {{
                  entry.shorthand
                    ? t("providers.modelShorthand")
                    : t("providers.modelsMappedEntry")
                }}
              </span>
              <Button
                type="button"
                variant="ghost"
                size="icon"
                class="size-7"
                :aria-label="t('forms.remove')"
                @click="removeAt(index)"
              >
                <XIcon class="size-4" />
              </Button>
            </div>
            <div class="grid gap-2 sm:grid-cols-2">
              <div class="grid gap-1">
                <Label class="text-xs">{{ t("providers.modelName") }}</Label>
                <Input
                  :model-value="entry.nameValue"
                  :placeholder="t('providers.modelNamePlaceholder')"
                  :aria-invalid="!!errors[entry.id]"
                  @update:model-value="(v) => patchEntry(index, { nameValue: String(v ?? '') })"
                />
              </div>
              <div class="grid gap-1">
                <Label class="text-xs">{{ t("providers.modelUpstream") }}</Label>
                <Input
                  :model-value="entry.upstreamValue"
                  :placeholder="t('providers.modelUpstreamPlaceholder')"
                  @update:model-value="(v) => patchEntry(index, { upstreamValue: String(v ?? '') })"
                />
              </div>
            </div>
            <p v-if="extraKeys(entry)" class="text-xs text-muted-foreground">
              {{ t("forms.preservedUnknown", { count: Object.keys(entry.extras).length }) }}
              <span class="font-mono">({{ extraKeys(entry) }})</span>
            </p>
          </div>
        </template>

        <template v-else>
          <div class="grid gap-1">
            <div class="flex items-start justify-between gap-2">
              <span class="text-xs text-muted-foreground">
                {{ t("forms.preservedUnknownEntry") }}
              </span>
              <Button
                type="button"
                variant="ghost"
                size="icon"
                class="size-7 shrink-0"
                :aria-label="t('forms.remove')"
                @click="removeAt(index)"
              >
                <XIcon class="size-4" />
              </Button>
            </div>
            <code class="block break-all rounded bg-muted px-2 py-1 text-xs">
              {{ rawText(entry) }}
            </code>
          </div>
        </template>

        <p v-if="errors[entry.id]" class="mt-1 text-xs text-destructive">
          {{ errors[entry.id] }}
        </p>
      </div>
    </div>

    <div class="grid gap-2 rounded-md border border-dashed p-2">
      <TagListEditor
        :model-value="[]"
        :existing="existingStrings"
        input-only
        :placeholder="t('providers.modelsAddPlaceholder')"
        @add="addStrings"
      />
      <div>
        <Button type="button" variant="outline" size="sm" @click="addMapped">
          <PlusIcon class="size-4" />
          {{ t("providers.modelsAddMapped") }}
        </Button>
      </div>
    </div>
  </div>
</template>
