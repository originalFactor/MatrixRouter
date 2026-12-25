<script setup lang="ts">
import { ChevronRightIcon } from "@lucide/vue";
import { t } from "../i18n";
import type { JsonFieldController } from "../lib/jsonForms";
import { Button } from "@/components/ui/button";
import { Label } from "@/components/ui/label";
import { Textarea } from "@/components/ui/textarea";

defineProps<{
  controller: JsonFieldController<unknown, unknown>;
  label?: string;
  hint?: string;
  labelFor?: string;
  rows?: number;
}>();
</script>

<template>
  <div class="grid gap-2">
    <div class="flex flex-wrap items-center justify-between gap-2">
      <Label v-if="label" :for="labelFor">{{ label }}</Label>
      <Button
        type="button"
        variant="ghost"
        size="sm"
        class="-mr-2 h-7 px-2 text-xs text-muted-foreground"
        :aria-expanded="controller.mode === 'json'"
        @click="controller.toggle()"
      >
        <ChevronRightIcon
          class="size-3.5 transition-transform"
          :class="{ 'rotate-90': controller.mode === 'json' }"
        />
        {{ t("forms.advancedJson") }}
      </Button>
    </div>

    <template v-if="controller.mode === 'json'">
      <Textarea
        :id="labelFor"
        v-model="controller.raw"
        :rows="rows ?? 6"
        class="font-mono text-xs"
        :aria-invalid="!!controller.error"
        spellcheck="false"
      />
      <p v-if="controller.error" class="text-xs text-destructive">{{ controller.error }}</p>
    </template>
    <template v-else>
      <slot />
      <p v-if="controller.error" class="text-xs text-destructive">{{ controller.error }}</p>
    </template>
    <p v-if="hint" class="text-xs text-muted-foreground">{{ hint }}</p>
  </div>
</template>
