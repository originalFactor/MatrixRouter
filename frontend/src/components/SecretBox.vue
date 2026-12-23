<script setup>
import { CopyIcon } from "@lucide/vue";
import { Button } from "@/components/ui/button";
import { t } from "@/i18n.js";
import { toast } from "@/store.js";

const props = defineProps({
  title: { type: String, default: "" },
  value: { type: String, default: "" },
  copiedKey: { type: String, default: "account.copied" },
  clipboardKey: { type: String, default: "account.clipboardUnavailable" },
});

async function copy() {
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
