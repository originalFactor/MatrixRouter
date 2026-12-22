<script setup>
import { reactive, ref } from "vue";
import { api } from "../api.js";
import { t } from "../i18n.js";
import LanguageSwitcher from "../components/LanguageSwitcher.vue";

const emit = defineEmits(["logged-in"]);
const form = reactive({ username: "", password: "" });
const error = ref("");
const busy = ref(false);

async function submit() {
  error.value = "";
  busy.value = true;
  try {
    const res = await api("/admin/api/auth/login", {
      method: "POST",
      body: { username: form.username, password: form.password },
    });
    emit("logged-in", res.user);
  } catch (e) {
    error.value = e.message || t("login.failed");
  } finally {
    busy.value = false;
  }
}
</script>

<template>
  <div class="login-wrap">
    <div class="login-card">
      <div class="login-top">
        <div class="brand" style="color: var(--text); padding: 0">
          <span class="brand-mark">M</span><span>MatrixRouter</span>
        </div>
        <LanguageSwitcher />
      </div>
      <h1>{{ t("login.heading") }}</h1>
      <p class="muted small">{{ t("login.subtitle") }}</p>
      <form class="form" @submit.prevent="submit">
        <div class="field">
          <label for="login-username">{{ t("login.username") }}</label>
          <input
            id="login-username"
            v-model.trim="form.username"
            class="input"
            autocomplete="username"
            required
          />
        </div>
        <div class="field">
          <label for="login-password">{{ t("login.password") }}</label>
          <input
            id="login-password"
            v-model="form.password"
            class="input"
            type="password"
            autocomplete="current-password"
            required
          />
        </div>
        <div v-if="error" class="error-box">{{ error }}</div>
        <button class="btn primary" type="submit" :disabled="busy">
          {{ busy ? t("login.signingIn") : t("login.signIn") }}
        </button>
      </form>
      <p class="muted small" style="margin-top: 16px">
        {{ t("login.inviteHint") }}
      </p>
    </div>
  </div>
</template>
