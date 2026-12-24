<script setup lang="ts">
import { cn } from "@/lib/utils";

const props = defineProps<{ class?: string }>();
</script>

<template>
  <pre
    :class="
      cn(
        'max-h-[280px] overflow-auto rounded-md border bg-muted/40 p-3 font-mono text-xs leading-relaxed break-words whitespace-pre-wrap',
        props.class,
      )
    "
  ><slot /></pre>
</template>
