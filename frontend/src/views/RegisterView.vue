<script setup lang="ts">
import { onMounted, onUnmounted, reactive, ref } from "vue";
import { CircleAlertIcon, Loader2Icon, MailIcon } from "@lucide/vue";
import { api } from "../api";
import type { User } from "../store";
import { navigate } from "../store";
import { t } from "../i18n";
import { Alert, AlertDescription } from "@/components/ui/alert";
import { Button } from "@/components/ui/button";
import { Card, CardContent, CardDescription, CardHeader, CardTitle } from "@/components/ui/card";
import { Input } from "@/components/ui/input";
import { Label } from "@/components/ui/label";
import LanguageSwitcher from "../components/LanguageSwitcher.vue";

interface RegistrationOptions {
  enabled: boolean;
  allowed_email_domains: string[];
  code_ttl_seconds: number;
  resend_cooldown_seconds: number;
  product_name: string;
}

const emit = defineEmits<{ "logged-in": [user: User] }>();
const form = reactive({ email: "", username: "", code: "", password: "", confirm: "" });
const options = ref<RegistrationOptions | null>(null);
const error = ref("");
const info = ref("");
const busy = ref(false);
const sending = ref(false);
const cooldown = ref(0);
let timer: number | undefined;

function startCooldown(seconds: number): void {
  cooldown.value = Math.max(0, Math.floor(seconds));
  if (timer !== undefined) window.clearInterval(timer);
  if (cooldown.value <= 0) {
    timer = undefined;
    return;
  }
  timer = window.setInterval(() => {
    cooldown.value -= 1;
    if (cooldown.value <= 0) {
      cooldown.value = 0;
      if (timer !== undefined) window.clearInterval(timer);
      timer = undefined;
    }
  }, 1000);
}

async function loadOptions(): Promise<void> {
  try {
    options.value = await api<RegistrationOptions>("/api/auth/registration-options");
  } catch {
    options.value = { enabled: false, allowed_email_domains: [], code_ttl_seconds: 600, resend_cooldown_seconds: 60, product_name: "MatrixRouter" };
  }
}

async function sendCode(): Promise<void> {
  error.value = "";
  info.value = "";
  const email = form.email.trim();
  if (!email) {
    error.value = t("register.emailRequired");
    return;
  }
  sending.value = true;
  try {
    const res = await api<{ ok: boolean; expires_in_seconds: number; resend_cooldown_seconds: number; message?: string }>(
      "/api/auth/register/send-code",
      { method: "POST", body: { email } },
    );
    info.value = t("register.codeSent");
    startCooldown(res.resend_cooldown_seconds);
  } catch (e: any) {
    error.value = e.message || t("register.sendFailed");
  } finally {
    sending.value = false;
  }
}

async function submit(): Promise<void> {
  error.value = "";
  info.value = "";
  if (form.password.length < 8) {
    error.value = t("register.passwordTooShort");
    return;
  }
  if (form.password !== form.confirm) {
    error.value = t("register.passwordMismatch");
    return;
  }
  busy.value = true;
  try {
    const res = await api<{ user: User }>("/api/auth/register", {
      method: "POST",
      body: {
        email: form.email.trim(),
        username: form.username.trim(),
        code: form.code.trim(),
        password: form.password,
      },
    });
    emit("logged-in", res.user);
  } catch (e: any) {
    error.value = e.message || t("register.failed");
  } finally {
    busy.value = false;
  }
}

onMounted(loadOptions);
onUnmounted(() => {
  if (timer !== undefined) window.clearInterval(timer);
});
</script>

<template>
  <div class="grid min-h-full place-items-center p-4 sm:p-6">
    <Card class="w-full max-w-md gap-5 shadow-lg">
      <CardHeader class="gap-4">
        <div class="flex items-center justify-between gap-2">
          <div class="flex items-center gap-2.5">
            <img src="@assets/logo.svg" alt="MatrixRouter" class="size-8 shrink-0 rounded-lg shadow-sm" />
            <span class="font-semibold tracking-tight">{{ options?.product_name || "MatrixRouter" }}</span>
          </div>
          <LanguageSwitcher />
        </div>
        <div class="grid gap-1">
          <CardTitle class="text-xl">{{ t("register.heading") }}</CardTitle>
          <CardDescription>{{ t("register.subtitle") }}</CardDescription>
        </div>
      </CardHeader>
      <CardContent class="grid gap-4">
        <Alert v-if="options && !options.enabled" variant="destructive">
          <CircleAlertIcon />
          <AlertDescription>{{ t("register.disabled") }}</AlertDescription>
        </Alert>
        <form v-else class="grid gap-4" @submit.prevent="submit">
          <div class="grid gap-2">
            <Label for="register-email">{{ t("register.email") }}</Label>
            <Input
              id="register-email"
              v-model="form.email"
              type="email"
              autocomplete="email"
              required
            />
            <p v-if="options" class="text-xs text-muted-foreground">
              {{ t("register.codeTtlHint", { minutes: Math.max(1, Math.ceil(options.code_ttl_seconds / 60)) }) }}
              <span v-if="options.allowed_email_domains.length">
                ({{ options.allowed_email_domains.join(", ") }})
              </span>
            </p>
          </div>
          <div class="grid gap-2">
            <Label for="register-username">{{ t("register.username") }}</Label>
            <Input
              id="register-username"
              v-model="form.username"
              autocomplete="username"
              :placeholder="t('register.usernamePlaceholder')"
              required
            />
          </div>
          <div class="grid gap-2">
            <Label for="register-code">{{ t("register.code") }}</Label>
            <div class="flex gap-2">
              <Input
                id="register-code"
                v-model="form.code"
                inputmode="numeric"
                maxlength="6"
                autocomplete="one-time-code"
                :placeholder="t('register.codePlaceholder')"
                required
              />
              <Button
                type="button"
                variant="outline"
                class="shrink-0"
                :disabled="sending || cooldown > 0"
                @click="sendCode"
              >
                <Loader2Icon v-if="sending" class="animate-spin" />
                <MailIcon v-else />
                {{
                  sending
                    ? t("register.sendingCode")
                    : cooldown > 0
                      ? t("register.resendIn", { seconds: cooldown })
                      : t("register.sendCode")
                }}
              </Button>
            </div>
          </div>
          <div class="grid gap-2">
            <Label for="register-password">{{ t("register.password") }}</Label>
            <Input
              id="register-password"
              v-model="form.password"
              type="password"
              autocomplete="new-password"
              required
            />
          </div>
          <div class="grid gap-2">
            <Label for="register-confirm">{{ t("register.confirm") }}</Label>
            <Input
              id="register-confirm"
              v-model="form.confirm"
              type="password"
              autocomplete="new-password"
              required
            />
          </div>
          <Alert v-if="info">
            <MailIcon />
            <AlertDescription>{{ info }}</AlertDescription>
          </Alert>
          <Alert v-if="error" variant="destructive">
            <CircleAlertIcon />
            <AlertDescription>{{ error }}</AlertDescription>
          </Alert>
          <Button type="submit" class="w-full" :disabled="busy">
            <Loader2Icon v-if="busy" class="animate-spin" />
            {{ busy ? t("register.submitting") : t("register.submit") }}
          </Button>
        </form>
        <div class="flex items-center justify-between text-xs text-muted-foreground">
          <span>{{ t("login.registerPrompt") }}</span>
          <button type="button" class="underline underline-offset-4 hover:text-foreground" @click="navigate('/login')">
            {{ t("register.backToLogin") }}
          </button>
        </div>
      </CardContent>
    </Card>
  </div>
</template>
