<script setup lang="ts">
import type { Component } from "vue";
import { ChevronDownIcon, CircleAlertIcon } from "@lucide/vue";
import { AccordionContent, AccordionHeader, AccordionItem, AccordionTrigger } from "reka-ui";
import { Badge } from "@/components/ui/badge";
import { Card } from "@/components/ui/card";
import { t } from "../i18n";

withDefaults(defineProps<{
  value: string;
  title: string;
  icon: Component;
  description?: string;
  count?: number;
  enabled?: boolean;
  invalid?: boolean;
}>(), { enabled: undefined });
</script>

<template>
  <AccordionItem :value="value" as-child>
    <Card
      data-config-section
      class="min-w-0 gap-0 py-0 data-[state=open]:ring-sky-600/50 dark:data-[state=open]:ring-sky-400/50"
    >
      <AccordionHeader>
        <AccordionTrigger
          :data-config-trigger="value"
          :data-invalid="invalid || undefined"
          class="group flex w-full items-center gap-3 rounded-xl px-4 py-3.5 text-left hover:bg-muted/50 focus-visible:outline-2 focus-visible:-outline-offset-2 focus-visible:outline-ring"
        >
          <component
            :is="icon"
            aria-hidden="true"
            class="size-5 shrink-0 text-muted-foreground group-aria-expanded:text-sky-700 dark:group-aria-expanded:text-sky-400"
          />
          <span class="min-w-0 flex-1 font-semibold">{{ title }}</span>
          <Badge v-if="invalid" variant="destructive">
            <CircleAlertIcon aria-hidden="true" />{{ t("status.invalid") }}
          </Badge>
          <Badge v-else-if="count !== undefined" variant="secondary">{{ count }}</Badge>
          <Badge v-else-if="enabled !== undefined" variant="secondary" class="gap-1.5">
            <span class="size-1.5 rounded-full" :class="enabled ? 'bg-emerald-500' : 'bg-muted-foreground'" />
            {{ t(enabled ? "config.enabled" : "config.disabled") }}
          </Badge>
          <ChevronDownIcon
            aria-hidden="true"
            class="size-4 shrink-0 text-muted-foreground group-aria-expanded:rotate-180 motion-safe:transition-transform"
          />
        </AccordionTrigger>
      </AccordionHeader>
      <AccordionContent class="min-w-0 data-[state=closed]:hidden">
        <div class="grid grid-cols-1 gap-4 border-t p-4">
          <p v-if="description" class="text-sm text-muted-foreground">{{ description }}</p>
          <slot />
        </div>
      </AccordionContent>
    </Card>
  </AccordionItem>
</template>
