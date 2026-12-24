<script setup lang="ts">
import { CopyIcon } from "@lucide/vue";
import { Button } from "@/components/ui/button";
import { t } from "@/i18n";
import { toast } from "@/store";

const props = withDefaults(
  defineProps<{
    title?: string;
    value?: string;
    copiedKey?: string;
    clipboardKey?: string;
  }>(),
  {
    title: "",
    value: "",
    copiedKey: "account.copied",
    clipboardKey: "account.clipboardUnavailable",
  },
);

async function copy(): Promise<void> {
  try {
    await navigator.clipboard.writeText(props.value);
    toast(t(props.copiedKey), "success");
  } catch {
    toast(t(props.clipboardKey), "error");
  }
}
</script>

<template>
  <div class="flex flex-wrap items-center justify-between gap-3 rounded-lg border border-dashed border-primary bg-primary/5 px-4 py-3">
    <div class="min-w-0">
      <div class="text-sm font-medium">{{ title }}</div>
      <div class="mt-1 font-mono text-xs break-all">{{ value }}</div>
    </div>
    <Button variant="outline" size="sm" @click="copy">
      <CopyIcon />
      {{ t("common.copy") }}
    </Button>
  </div>
</template>
