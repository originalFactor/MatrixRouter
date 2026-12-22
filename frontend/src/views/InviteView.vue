<script setup>
import { reactive, ref } from "vue";
import { api } from "../api.js";
import { t } from "../i18n.js";
import { navigate, store, toast } from "../store.js";
import LanguageSwitcher from "../components/LanguageSwitcher.vue";

const token = store.query.get("token") || "";
const form = reactive({ password: "", confirm: "" });
const error = ref("");
const busy = ref(false);
const done = ref(false);

async function submit() {
  error.value = "";
  if (!token) {
    error.value = t("invite.missingToken");
    return;
  }
  if (form.password.length < 8) {
    error.value = t("invite.passwordTooShort");
    return;
  }
  if (form.password !== form.confirm) {
    error.value = t("invite.passwordMismatch");
    return;
  }
  busy.value = true;
  try {
    await api("/admin/api/auth/accept-invite", {
      method: "POST",
      body: { token, password: form.password },
    });
    done.value = true;
    toast(t("invite.successToast"), "success");
    window.setTimeout(() => navigate("/admin/login"), 900);
  } catch (e) {
    error.value = e.message || t("invite.failed");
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
      <h1>{{ t("invite.heading") }}</h1>
      <p class="muted small">{{ t("invite.subtitle") }}</p>
      <form v-if="!done" class="form" @submit.prevent="submit">
        <div class="field">
          <label for="invite-password">{{ t("invite.passwordLabel") }}</label>
          <input
            id="invite-password"
            v-model="form.password"
            class="input"
            type="password"
            autocomplete="new-password"
            required
          />
        </div>
        <div class="field">
          <label for="invite-confirm">{{ t("invite.confirmLabel") }}</label>
          <input
            id="invite-confirm"
            v-model="form.confirm"
            class="input"
            type="password"
            autocomplete="new-password"
            required
          />
        </div>
        <div v-if="error" class="error-box">{{ error }}</div>
        <button class="btn primary" type="submit" :disabled="busy">
          {{ busy ? t("invite.activating") : t("invite.activate") }}
        </button>
      </form>
      <div v-else class="empty">{{ t("invite.redirecting") }}</div>
    </div>
  </div>
</template>
