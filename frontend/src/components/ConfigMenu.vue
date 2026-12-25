<script setup lang="ts">
import { AccordionRoot } from "reka-ui";
import { revealInvalidField } from "../lib/configMenu";
</script>

<template>
  <AccordionRoot
    type="single"
    collapsible
    :unmount-on-hide="false"
    class="grid min-w-0 grid-cols-1 gap-3"
    @invalid.capture="revealInvalidField"
  >
    <slot />
  </AccordionRoot>
</template>
