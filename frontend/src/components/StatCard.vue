<script setup>
import { cn } from "@/lib/utils";
import { Card, CardContent, CardDescription, CardHeader, CardTitle } from "@/components/ui/card";

defineProps({
  label: { type: String, default: "" },
  value: { type: [String, Number], default: "" },
  hint: { type: String, default: "" },
  valueClass: { type: String, default: "" },
});
</script>

<template>
  <Card size="sm" class="gap-2 py-4">
    <CardHeader class="gap-1 px-4">
      <CardDescription class="text-xs font-medium tracking-wide uppercase">{{ label }}</CardDescription>
      <CardTitle
        :class="
          cn('text-xl font-semibold tracking-tight break-words tabular-nums sm:text-2xl', valueClass)
        "
      >
        <slot name="value">{{ value }}</slot>
      </CardTitle>
    </CardHeader>
    <CardContent v-if="hint || $slots.hint" class="px-4 text-xs text-muted-foreground">
      <slot name="hint">{{ hint }}</slot>
    </CardContent>
  </Card>
</template>
