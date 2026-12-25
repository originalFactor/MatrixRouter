<script setup lang="ts">
import { computed, ref } from "vue";
import { PlusIcon, XIcon } from "@lucide/vue";
import { t } from "../i18n";
import { Button } from "@/components/ui/button";
import { Input } from "@/components/ui/input";

const props = withDefaults(
  defineProps<{
    modelValue: string[];
    placeholder?: string;
    validateItem?: (value: string) => string | null;
    id?: string;
    ariaLabel?: string;
    /** Used by ModelListEditor as the add-string input bar. */
    inputOnly?: boolean;
    existing?: string[];
    /** Cron expressions can contain commas; disable comma-to-add for them. */
    allowComma?: boolean;
  }>(),
  { allowComma: true, inputOnly: false },
);

const emit = defineEmits<{
  (e: "update:modelValue", value: string[]): void;
  (e: "add", values: string[]): void;
}>();

const draft = ref("");

const itemErrors = computed<Array<string | null>>(() =>
  props.modelValue.map((item) => (props.validateItem ? props.validateItem(item) : null)),
);

function splitTokens(text: string): string[] {
  const separators = props.allowComma ? /[\r\n,，;；]+/ : /\r?\n+/;
  return text
    .split(separators)
    .map((part) => part.trim())
    .filter((part) => part.length > 0);
}

function addTokens(tokens: string[]): void {
  if (!tokens.length) return;
  const base = props.inputOnly ? [...(props.existing ?? []), ...props.modelValue] : props.modelValue;
  const seen = new Set(base);
  const added: string[] = [];
  for (const token of tokens) {
    const value = token.trim();
    if (!value || seen.has(value)) continue;
    seen.add(value);
    added.push(value);
  }
  if (!added.length) return;
  if (props.inputOnly) {
    emit("add", added);
  } else {
    emit("update:modelValue", [...props.modelValue, ...added]);
  }
}

function onInputValue(value: string | number): void {
  const text = String(value ?? "");
  if (props.allowComma && /[,，]/.test(text)) {
    const parts = text.split(/[,，]/);
    const tail = parts.pop() ?? "";
    addTokens(parts);
    draft.value = tail.replace(/^\s+/, "");
    return;
  }
  draft.value = text;
}

function commitDraft(): void {
  if (!draft.value.trim()) {
    draft.value = "";
    return;
  }
  const tokens = splitTokens(draft.value);
  addTokens(tokens);
  draft.value = "";
}

function onPaste(event: ClipboardEvent): void {
  const text = event.clipboardData?.getData("text") ?? "";
  if (!text) return;
  const multi = /[\r\n]/.test(text) || (props.allowComma && /[,，;；]/.test(text));
  if (!multi) return;
  event.preventDefault();
  const current = draft.value.trim();
  const tokens = splitTokens(text);
  if (current) tokens.unshift(current);
  addTokens(tokens);
  draft.value = "";
}

function removeAt(index: number): void {
  emit(
    "update:modelValue",
    props.modelValue.filter((_, i) => i !== index),
  );
}
</script>

<template>
  <div class="grid gap-2">
    <div v-if="!inputOnly && modelValue.length" class="flex flex-wrap items-start gap-2">
      <div v-for="(item, index) in modelValue" :key="`${index}-${item}`" class="grid gap-0.5">
        <span
          class="inline-flex items-center gap-1 rounded-md border px-2 py-1 text-sm"
          :class="itemErrors[index] ? 'border-destructive text-destructive' : 'bg-muted/40'"
        >
          <span class="break-all">{{ item }}</span>
          <button
            type="button"
            class="rounded p-0.5 hover:bg-muted"
            :aria-label="t('forms.removeTag', { value: item })"
            @click="removeAt(index)"
          >
            <XIcon class="size-3.5" />
          </button>
        </span>
        <span v-if="itemErrors[index]" class="text-[11px] text-destructive">
          {{ itemErrors[index] }}
        </span>
      </div>
    </div>
    <div class="flex items-center gap-2">
      <Input
        :id="id"
        :aria-label="ariaLabel"
        :model-value="draft"
        :placeholder="placeholder || t('forms.addTagPlaceholder')"
        :aria-invalid="false"
        @update:model-value="onInputValue"
        @keydown.enter.prevent="commitDraft"
        @paste="onPaste"
      />
      <Button type="button" variant="outline" size="sm" @click="commitDraft">
        <PlusIcon class="size-4" />
        {{ t("forms.add") }}
      </Button>
    </div>
  </div>
</template>
