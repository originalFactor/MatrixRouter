<script setup lang="ts">
import { LanguagesIcon } from "@lucide/vue";
import { Button } from "@/components/ui/button";
import {
  DropdownMenu,
  DropdownMenuContent,
  DropdownMenuLabel,
  DropdownMenuRadioGroup,
  DropdownMenuRadioItem,
  DropdownMenuTrigger,
} from "@/components/ui/dropdown-menu";
import { LOCALE_OPTIONS, locale, setLocale, t } from "../i18n";

function currentLabel(): string {
  return LOCALE_OPTIONS.find((opt) => opt.value === locale.value)?.label || "";
}
</script>

<template>
  <DropdownMenu>
    <DropdownMenuTrigger as-child>
      <Button variant="ghost" size="sm" class="gap-1.5" :aria-label="t('common.language')">
        <LanguagesIcon />
        <span class="hidden sm:inline">{{ currentLabel() }}</span>
      </Button>
    </DropdownMenuTrigger>
    <DropdownMenuContent align="end" class="w-44">
      <DropdownMenuLabel>{{ t("common.language") }}</DropdownMenuLabel>
      <DropdownMenuRadioGroup :model-value="locale" @update:model-value="setLocale">
        <DropdownMenuRadioItem v-for="opt in LOCALE_OPTIONS" :key="opt.value" :value="opt.value">
          {{ opt.label }}
        </DropdownMenuRadioItem>
      </DropdownMenuRadioGroup>
    </DropdownMenuContent>
  </DropdownMenu>
</template>
