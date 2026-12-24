<script setup lang="ts">
import { computed } from "vue";
import { ChevronLeftIcon, ChevronRightIcon } from "@lucide/vue";
import { Button } from "@/components/ui/button";
import { t } from "../../../i18n";

const props = defineProps({
  page: { type: Number, required: true },
  pageSize: { type: Number, required: true },
  total: { type: Number, required: true },
});
const emit = defineEmits(["update:page"]);

const totalPages = computed(() => Math.max(1, Math.ceil(props.total / props.pageSize)));
const from = computed(() => (props.total === 0 ? 0 : (props.page - 1) * props.pageSize + 1));
const to = computed(() => Math.min(props.total, props.page * props.pageSize));

function go(p: number): void {
  const clamped = Math.min(totalPages.value, Math.max(1, p));
  if (clamped !== props.page) emit("update:page", clamped);
}
</script>

<template>
  <div class="flex flex-wrap items-center justify-between gap-3 px-3 py-3 text-sm text-muted-foreground">
    <span>
      {{ t("pagination.range", { from, to, total }) }}
    </span>
    <div class="flex items-center gap-2">
      <Button
        variant="outline"
        size="sm"
        :disabled="page <= 1"
        :aria-label="t('pagination.previous')"
        @click="go(page - 1)"
      >
        <ChevronLeftIcon />
      </Button>
      <span class="tabular-nums">{{ t("pagination.page", { page, pages: totalPages }) }}</span>
      <Button
        variant="outline"
        size="sm"
        :disabled="page >= totalPages"
        :aria-label="t('pagination.next')"
        @click="go(page + 1)"
      >
        <ChevronRightIcon />
      </Button>
    </div>
  </div>
</template>
