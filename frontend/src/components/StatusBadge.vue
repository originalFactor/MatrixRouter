<script setup lang="ts">
import { computed } from "vue";
import { Badge } from "@/components/ui/badge";
import { statusTone, type StatusTone } from "@/api";

const props = defineProps<{ status?: string; label?: string; tone?: StatusTone | "" }>();

const resolvedTone = computed<StatusTone>(() => props.tone || statusTone(props.status));

const variant = computed(() => {
  if (resolvedTone.value === "destructive") return "destructive";
  return "secondary";
});

const toneClass = computed(() => {
  if (resolvedTone.value === "success") {
    return "border-transparent bg-emerald-500/15 text-emerald-700 dark:text-emerald-400";
  }
  if (resolvedTone.value === "warning") {
    return "border-transparent bg-amber-500/15 text-amber-700 dark:text-amber-400";
  }
  return "";
});
</script>

<template>
  <Badge :variant="variant" :class="toneClass">
    <slot>{{ label }}</slot>
  </Badge>
</template>
