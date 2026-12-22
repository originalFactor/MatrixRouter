<script setup>
import { LOCALE_OPTIONS, locale, setLocale, t } from "../i18n.js";

function onChange(event) {
  setLocale(event.target.value);
}
</script>

<template>
  <label class="lang-switch">
    <span class="sr-only">{{ t("common.language") }}</span>
    <select
      class="lang-select"
      :value="locale"
      :aria-label="t('common.language')"
      @change="onChange"
    >
      <option v-for="opt in LOCALE_OPTIONS" :key="opt.value" :value="opt.value">
        {{ opt.label }}
      </option>
    </select>
  </label>
</template>
