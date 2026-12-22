<script setup>
import { reactive, ref } from "vue";
import { api } from "../api.js";
import { navigate, store, toast } from "../store.js";

const token = store.query.get("token") || "";
const form = reactive({ password: "", confirm: "" });
const error = ref("");
const busy = ref(false);
const done = ref(false);

async function submit() {
  error.value = "";
  if (!token) {
    error.value = "Missing invite token in the URL.";
    return;
  }
  if (form.password.length < 8) {
    error.value = "Password must be at least 8 characters.";
    return;
  }
  if (form.password !== form.confirm) {
    error.value = "Passwords do not match.";
    return;
  }
  busy.value = true;
  try {
    await api("/admin/api/auth/accept-invite", {
      method: "POST",
      body: { token, password: form.password },
    });
    done.value = true;
    toast("Account activated. You can sign in now.", "success");
    window.setTimeout(() => navigate("/admin/login"), 900);
  } catch (e) {
    error.value = e.message || "Invite acceptance failed";
  } finally {
    busy.value = false;
  }
}
</script>

<template>
  <div class="login-wrap">
    <div class="login-card">
      <div class="brand" style="color: var(--text); padding: 0 0 10px">
        <span class="brand-mark">M</span><span>MatrixRouter</span>
      </div>
      <h1>Accept invite</h1>
      <p class="muted small">Set a password to activate your account.</p>
      <form v-if="!done" class="form" @submit.prevent="submit">
        <div class="field">
          <label for="invite-password">Password (min 8 characters)</label>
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
          <label for="invite-confirm">Confirm password</label>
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
          {{ busy ? "Activating…" : "Activate account" }}
        </button>
      </form>
      <div v-else class="empty">Account activated. Redirecting to sign in…</div>
    </div>
  </div>
</template>
