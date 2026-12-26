<script setup lang="ts">
import ConfigMenu from "@/components/ConfigMenu.vue";
import ConfigSection from "@/components/ConfigSection.vue";
import { onMounted, reactive, ref } from "vue";
import {
  CircleAlertIcon,
  Loader2Icon,
  MailIcon,
  RefreshCwIcon,
  SendIcon,
  SlidersHorizontalIcon,
  UserPlusIcon,
} from "@lucide/vue";
import { api } from "../api";
import { t } from "../i18n";
import { toast } from "../store";
import { Alert, AlertDescription } from "@/components/ui/alert";
import { Button } from "@/components/ui/button";
import { Input } from "@/components/ui/input";
import { Label } from "@/components/ui/label";
import {
  Select,
  SelectContent,
  SelectItem,
  SelectTrigger,
  SelectValue,
} from "@/components/ui/select";
import { Switch } from "@/components/ui/switch";
import { Textarea } from "@/components/ui/textarea";
import TagListEditor from "../components/TagListEditor.vue";

interface SmtpConfigView {
  enabled: boolean;
  host: string;
  port: number;
  security: string;
  username: string;
  password_configured: boolean;
  from_address: string;
  from_display_name: string;
  reply_to: string;
  connect_timeout_ms: number;
  send_timeout_ms: number;
  ca_certificate_pem: string;
  insecure_tls_skip_verify: boolean;
}

interface RegistrationConfigView {
  enabled: boolean;
  allowed_email_domains: string[];
  code_ttl_seconds: number;
  resend_cooldown_seconds: number;
  email_hourly_limit: number;
  ip_hourly_limit: number;
  max_code_attempts: number;
  product_name: string;
}

interface SmtpTestResult {
  ok: boolean;
  category: string;
  message: string;
  curl_code?: number;
}

const loading = ref(true);
const savingSmtp = ref(false);
const savingReg = ref(false);
const testing = ref(false);
const savingRuntime = ref(false);
const error = ref("");
const testResult = ref<SmtpTestResult | null>(null);
const runtimeConfigText = ref("{}");

const smtp = reactive({
  enabled: false,
  host: "",
  port: 587,
  security: "starttls",
  username: "",
  password: "",
  password_configured: false,
  from_address: "",
  from_display_name: "MatrixRouter",
  reply_to: "",
  connect_timeout_ms: 10000,
  send_timeout_ms: 30000,
  ca_certificate_pem: "",
  insecure_tls_skip_verify: false,
});

const testForm = reactive({ to: "" });

const reg = reactive({
  enabled: false,
  domains: [] as string[],
  code_ttl_seconds: 600,
  resend_cooldown_seconds: 60,
  email_hourly_limit: 5,
  ip_hourly_limit: 20,
  max_code_attempts: 5,
  product_name: "MatrixRouter",
});

async function loadSmtp(): Promise<void> {
  const res = await api<SmtpConfigView>("/api/smtp-config");
  smtp.enabled = Boolean(res.enabled);
  smtp.host = res.host || "";
  smtp.port = res.port || 587;
  smtp.security = res.security || "starttls";
  smtp.username = res.username || "";
  smtp.password = "";
  smtp.password_configured = Boolean(res.password_configured);
  smtp.from_address = res.from_address || "";
  smtp.from_display_name = res.from_display_name || "";
  smtp.reply_to = res.reply_to || "";
  smtp.connect_timeout_ms = res.connect_timeout_ms || 10000;
  smtp.send_timeout_ms = res.send_timeout_ms || 30000;
  smtp.ca_certificate_pem = res.ca_certificate_pem || "";
  smtp.insecure_tls_skip_verify = Boolean(res.insecure_tls_skip_verify);
}

async function loadRegistration(): Promise<void> {
  const res = await api<RegistrationConfigView>("/api/registration-config");
  reg.enabled = Boolean(res.enabled);
  reg.domains = [...(res.allowed_email_domains || [])];
  reg.code_ttl_seconds = res.code_ttl_seconds || 600;
  reg.resend_cooldown_seconds = res.resend_cooldown_seconds ?? 60;
  reg.email_hourly_limit = res.email_hourly_limit || 5;
  reg.ip_hourly_limit = res.ip_hourly_limit || 20;
  reg.max_code_attempts = res.max_code_attempts || 5;
  reg.product_name = res.product_name || "MatrixRouter";
}

async function loadRuntimeConfig(): Promise<void> {
  const res = await api<Record<string, unknown>>("/api/runtime-config");
  runtimeConfigText.value = JSON.stringify(res, null, 2);
}

async function saveRuntimeConfig(): Promise<void> {
  savingRuntime.value = true;
  error.value = "";
  try {
    const parsed = JSON.parse(runtimeConfigText.value);
    if (!parsed || typeof parsed !== "object" || Array.isArray(parsed)) {
      throw new Error(t("settings.runtimeObjectRequired"));
    }
    const res = await api<Record<string, unknown>>("/api/runtime-config", {
      method: "PUT",
      body: parsed,
    });
    runtimeConfigText.value = JSON.stringify(res, null, 2);
    toast(t("settings.runtimeSaved"), "success");
  } catch (e: any) {
    error.value = e instanceof SyntaxError ? t("settings.runtimeJsonInvalid") : e.message;
    toast(error.value, "error");
  } finally {
    savingRuntime.value = false;
  }
}

async function loadAll(): Promise<void> {
  loading.value = true;
  error.value = "";
  try {
    await Promise.all([loadRuntimeConfig(), loadSmtp(), loadRegistration()]);
  } catch (e: any) {
    error.value = e.message;
    toast(e.message, "error");
  } finally {
    loading.value = false;
  }
}

async function saveSmtp(): Promise<void> {
  savingSmtp.value = true;
  error.value = "";
  try {
    const body: Record<string, unknown> = {
      enabled: smtp.enabled,
      host: smtp.host.trim(),
      port: Number(smtp.port),
      security: smtp.security,
      username: smtp.username,
      from_address: smtp.from_address.trim(),
      from_display_name: smtp.from_display_name,
      reply_to: smtp.reply_to.trim(),
      connect_timeout_ms: Number(smtp.connect_timeout_ms),
      send_timeout_ms: Number(smtp.send_timeout_ms),
      ca_certificate_pem: smtp.ca_certificate_pem,
      insecure_tls_skip_verify: smtp.insecure_tls_skip_verify,
    };
    if (smtp.password) body.password = smtp.password;
    const res = await api<SmtpConfigView>("/api/smtp-config", { method: "PUT", body });
    smtp.password = "";
    smtp.password_configured = Boolean(res.password_configured);
    toast(t("settings.saved"), "success");
  } catch (e: any) {
    error.value = e.message;
    toast(e.message, "error");
  } finally {
    savingSmtp.value = false;
  }
}

async function sendTest(): Promise<void> {
  if (!testForm.to.trim()) return;
  testing.value = true;
  testResult.value = null;
  error.value = "";
  try {
    const res = await api<SmtpTestResult>("/api/smtp-config/test", {
      method: "POST",
      body: { to: testForm.to.trim() },
    });
    testResult.value = res;
    if (res.ok) {
      toast(t("settings.testAccepted"), "success");
    } else {
      toast(
        t("settings.testFailed", {
          category: t(`smtpCategory.${res.category}`),
          message: res.message,
        }),
        "error",
      );
    }
  } catch (e: any) {
    error.value = e.message;
    toast(e.message, "error");
  } finally {
    testing.value = false;
  }
}

async function saveRegistration(): Promise<void> {
  savingReg.value = true;
  error.value = "";
  try {
    const domains = reg.domains.map((domain) => domain.trim()).filter(Boolean);
    await api("/api/registration-config", {
      method: "PUT",
      body: {
        enabled: reg.enabled,
        allowed_email_domains: domains,
        code_ttl_seconds: Number(reg.code_ttl_seconds),
        resend_cooldown_seconds: Number(reg.resend_cooldown_seconds),
        email_hourly_limit: Number(reg.email_hourly_limit),
        ip_hourly_limit: Number(reg.ip_hourly_limit),
        max_code_attempts: Number(reg.max_code_attempts),
        product_name: reg.product_name.trim(),
      },
    });
    toast(t("settings.regSaved"), "success");
  } catch (e: any) {
    error.value = e.message;
    toast(e.message, "error");
  } finally {
    savingReg.value = false;
  }
}

onMounted(loadAll);
</script>

<template>
  <div class="grid gap-6">
    <div class="flex flex-wrap items-center justify-between gap-3">
      <p class="text-sm text-muted-foreground">{{ t("settings.subtitle") }}</p>
      <Button variant="outline" size="sm" :disabled="loading" @click="loadAll">
        <RefreshCwIcon :class="{ 'animate-spin': loading }" />
        {{ t("common.refresh") }}
      </Button>
    </div>

    <Alert v-if="error" variant="destructive">
      <CircleAlertIcon />
      <AlertDescription>{{ error }}</AlertDescription>
    </Alert>

    <div v-if="loading" class="flex items-center gap-2 text-sm text-muted-foreground">
      <Loader2Icon class="size-4 animate-spin" />
      {{ t("settings.loading") }}
    </div>

    <ConfigMenu v-else>
      <ConfigSection
        value="runtime"
        :icon="SlidersHorizontalIcon"
        :title="t('settings.runtimeTitle')"
        :description="t('settings.runtimeSubtitle')"
      >
        <div class="grid gap-3">
          <Textarea
            v-model="runtimeConfigText"
            class="min-h-[32rem] font-mono text-xs"
            spellcheck="false"
            aria-label="runtime-config"
          />
          <div class="flex flex-wrap items-center gap-3">
            <Button :disabled="savingRuntime" @click="saveRuntimeConfig">
              <Loader2Icon v-if="savingRuntime" class="animate-spin" />
              {{ t('settings.runtimeSave') }}
            </Button>
            <p class="text-xs text-muted-foreground">{{ t('settings.runtimeHint') }}</p>
          </div>
        </div>
      </ConfigSection>

      <ConfigSection
        value="smtp"
        :icon="MailIcon"
        :title="t('settings.smtpTitle')"
        :description="t('settings.smtpSubtitle')"
        :enabled="smtp.enabled"
      >
        <div class="flex items-center gap-3">
          <Switch id="smtp-enabled" v-model="smtp.enabled" />
          <Label for="smtp-enabled">{{ t("settings.enabled") }}</Label>
        </div>
        <div class="grid gap-4 md:grid-cols-2">
          <div class="grid gap-2">
            <Label for="smtp-host">{{ t("settings.host") }}</Label>
            <Input id="smtp-host" v-model="smtp.host" :placeholder="t('settings.hostPlaceholder')" />
          </div>
          <div class="grid gap-2">
            <Label for="smtp-port">{{ t("settings.port") }}</Label>
            <Input id="smtp-port" v-model.number="smtp.port" type="number" min="1" max="65535" />
          </div>
          <div class="grid gap-2">
            <Label for="smtp-security">{{ t("settings.security") }}</Label>
            <Select v-model="smtp.security">
              <SelectTrigger id="smtp-security" class="w-full">
                <SelectValue />
              </SelectTrigger>
              <SelectContent>
                <SelectItem value="starttls">{{ t("settings.securityStarttls") }}</SelectItem>
                <SelectItem value="ssl">{{ t("settings.securitySsl") }}</SelectItem>
                <SelectItem value="none">{{ t("settings.securityNone") }}</SelectItem>
              </SelectContent>
            </Select>
            <p class="text-xs text-muted-foreground">{{ t("settings.securityTlsHint") }}</p>
          </div>
          <div class="grid gap-2">
            <Label for="smtp-username">{{ t("settings.username") }}</Label>
            <Input id="smtp-username" v-model="smtp.username" autocomplete="off" />
          </div>
          <div class="grid gap-2">
            <Label for="smtp-password">{{ t("settings.password") }}</Label>
            <Input
              id="smtp-password"
              v-model="smtp.password"
              type="password"
              autocomplete="new-password"
              :placeholder="t('settings.passwordPlaceholder')"
            />
            <p v-if="smtp.password_configured" class="text-xs text-muted-foreground">
              {{ t("settings.passwordConfigured") }}
            </p>
          </div>
          <div class="grid gap-2">
            <Label for="smtp-from-name">{{ t("settings.fromDisplayName") }}</Label>
            <Input id="smtp-from-name" v-model="smtp.from_display_name" />
          </div>
          <div class="grid gap-2">
            <Label for="smtp-from-address">{{ t("settings.fromAddress") }}</Label>
            <Input
              id="smtp-from-address"
              v-model="smtp.from_address"
              type="email"
              :placeholder="t('settings.fromAddressPlaceholder')"
            />
          </div>
          <div class="grid gap-2">
            <Label for="smtp-reply-to">{{ t("settings.replyTo") }}</Label>
            <Input id="smtp-reply-to" v-model="smtp.reply_to" type="email" />
          </div>
          <div class="grid gap-2">
            <Label for="smtp-connect-timeout">{{ t("settings.connectTimeout") }}</Label>
            <Input id="smtp-connect-timeout" v-model.number="smtp.connect_timeout_ms" type="number" min="500" max="120000" />
          </div>
          <div class="grid gap-2">
            <Label for="smtp-send-timeout">{{ t("settings.sendTimeout") }}</Label>
            <Input id="smtp-send-timeout" v-model.number="smtp.send_timeout_ms" type="number" min="1000" max="300000" />
          </div>
          <div class="grid gap-2 md:col-span-2">
            <Label for="smtp-ca-cert">{{ t("settings.caCert") }}</Label>
            <Textarea
              id="smtp-ca-cert"
              v-model="smtp.ca_certificate_pem"
              class="font-mono text-xs"
              :placeholder="t('settings.caCertPlaceholder')"
            />
            <p class="text-xs text-muted-foreground">{{ t("settings.caCertHint") }}</p>
          </div>
          <div class="grid gap-2 md:col-span-2">
            <div class="flex items-center gap-3">
              <Switch id="smtp-skip-verify" v-model="smtp.insecure_tls_skip_verify" />
              <Label for="smtp-skip-verify">{{ t("settings.skipTlsVerify") }}</Label>
            </div>
            <Alert v-if="smtp.insecure_tls_skip_verify" variant="destructive">
              <CircleAlertIcon />
              <AlertDescription>{{ t("settings.skipTlsVerifyWarning") }}</AlertDescription>
            </Alert>
            <p v-else class="text-xs text-muted-foreground">{{ t("settings.skipTlsVerifyWarning") }}</p>
          </div>
        </div>
        <div class="flex flex-wrap items-center gap-3">
          <Button :disabled="savingSmtp" @click="saveSmtp">
            <Loader2Icon v-if="savingSmtp" class="animate-spin" />
            {{ t("settings.save") }}
          </Button>
        </div>
      </ConfigSection>

      <ConfigSection
        value="test"
        :icon="SendIcon"
        :title="t('settings.testTitle')"
        :description="t('settings.testSubtitle')"
      >
        <form class="flex flex-wrap items-end gap-3" @submit.prevent="sendTest">
          <div class="grid min-w-64 flex-1 gap-2">
            <Label for="smtp-test-to">{{ t("settings.testRecipient") }}</Label>
            <Input id="smtp-test-to" v-model="testForm.to" type="email" required />
          </div>
          <Button type="submit" variant="outline" :disabled="testing">
            <Loader2Icon v-if="testing" class="animate-spin" />
            <SendIcon v-else />
            {{ testing ? t("settings.testSending") : t("settings.testSend") }}
          </Button>
        </form>
        <Alert v-if="testResult" :variant="testResult.ok ? undefined : 'destructive'">
          <CircleAlertIcon />
          <AlertDescription>
            <span v-if="testResult.ok">{{ t("settings.testAccepted") }}</span>
            <span v-else>
              {{
                t("settings.testFailed", {
                  category: t(`smtpCategory.${testResult.category}`),
                  message: testResult.message,
                })
              }}
            </span>
          </AlertDescription>
        </Alert>
      </ConfigSection>

      <ConfigSection
        value="reg"
        :icon="UserPlusIcon"
        :title="t('settings.regTitle')"
        :description="t('settings.regSubtitle')"
        :enabled="reg.enabled"
      >
        <div class="flex items-center gap-3">
          <Switch id="reg-enabled" v-model="reg.enabled" />
          <Label for="reg-enabled">{{ t("settings.regEnabled") }}</Label>
        </div>
        <div class="grid gap-4 md:grid-cols-2">
          <div class="grid gap-2 md:col-span-2">
            <Label for="reg-domains">{{ t("settings.regDomains") }}</Label>
            <TagListEditor
              id="reg-domains"
              v-model="reg.domains"
              :placeholder="t('settings.regDomainsListPlaceholder')"
            />
            <p class="text-xs text-muted-foreground">{{ t("settings.regDomainsHint") }}</p>
          </div>
          <div class="grid gap-2">
            <Label for="reg-product">{{ t("settings.regProductName") }}</Label>
            <Input id="reg-product" v-model="reg.product_name" />
          </div>
          <div class="grid gap-2">
            <Label for="reg-ttl">{{ t("settings.regTtl") }}</Label>
            <Input id="reg-ttl" v-model.number="reg.code_ttl_seconds" type="number" min="1" max="86400" />
          </div>
          <div class="grid gap-2">
            <Label for="reg-cooldown">{{ t("settings.regCooldown") }}</Label>
            <Input id="reg-cooldown" v-model.number="reg.resend_cooldown_seconds" type="number" min="0" max="86400" />
          </div>
          <div class="grid gap-2">
            <Label for="reg-email-limit">{{ t("settings.regEmailLimit") }}</Label>
            <Input id="reg-email-limit" v-model.number="reg.email_hourly_limit" type="number" min="1" max="1000" />
          </div>
          <div class="grid gap-2">
            <Label for="reg-ip-limit">{{ t("settings.regIpLimit") }}</Label>
            <Input id="reg-ip-limit" v-model.number="reg.ip_hourly_limit" type="number" min="1" max="10000" />
          </div>
          <div class="grid gap-2">
            <Label for="reg-attempts">{{ t("settings.regAttempts") }}</Label>
            <Input id="reg-attempts" v-model.number="reg.max_code_attempts" type="number" min="1" max="20" />
          </div>
        </div>
        <div class="flex flex-wrap items-center gap-3">
          <Button :disabled="savingReg" @click="saveRegistration">
            <Loader2Icon v-if="savingReg" class="animate-spin" />
            {{ t("settings.regSave") }}
          </Button>
        </div>
      </ConfigSection>

    </ConfigMenu>
  </div>
</template>
