<script setup lang="ts">
import { onMounted, reactive, ref } from "vue";
import { CircleAlertIcon, Loader2Icon, RefreshCwIcon, SendIcon } from "@lucide/vue";
import { api } from "../api";
import { t } from "../i18n";
import { toast } from "../store";
import { Alert, AlertDescription } from "@/components/ui/alert";
import { Button } from "@/components/ui/button";
import {
  Card,
  CardContent,
  CardDescription,
  CardHeader,
  CardTitle,
} from "@/components/ui/card";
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
import {
  Table,
  TableBody,
  TableCell,
  TableEmpty,
  TableHead,
  TableHeader,
  TableRow,
} from "@/components/ui/table";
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

interface CompactionConfigView {
  max_items: number;
  keep_recent_items: number;
  native_trigger_enabled: boolean;
  compact_endpoint_enabled: boolean;
  compact_endpoint_path: string;
  compact_endpoint_provider: string;
  summary_enabled: boolean;
  summary_model: string;
  summary_provider: string;
  summary_prompt: string;
  summary_max_chars: number;
  pack_enabled: boolean;
  pack_item_max_chars: number;
  pack_total_max_chars: number;
  cache_ttl_hours: number;
  summary_timeout_ms: number;
  compact_timeout_ms: number;
  max_rounds: number;
}

interface SmtpTestResult {
  ok: boolean;
  category: string;
  message: string;
  curl_code?: number;
}

interface CapabilityMarker {
  id: string;
  provider_account_id: string;
  provider_name: string;
  key_prefix: string;
  model: string;
  protocol: string;
  feature: string;
  marked_at: string;
  expires_at: string;
  probe_until: string | null;
  last_error: string;
  expired: boolean;
}

const loading = ref(true);
const savingSmtp = ref(false);
const savingReg = ref(false);
const savingCompaction = ref(false);
const testing = ref(false);
const clearingMarker = ref("");
const error = ref("");
const testResult = ref<SmtpTestResult | null>(null);
const markers = ref<CapabilityMarker[]>([]);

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

const compaction = reactive({
  max_items: 80,
  keep_recent_items: 20,
  native_trigger_enabled: true,
  compact_endpoint_enabled: true,
  compact_endpoint_path: "/responses/compact",
  compact_endpoint_provider: "",
  summary_enabled: true,
  summary_model: "",
  summary_provider: "",
  summary_prompt:
    "Summarize the following conversation concisely for continued context. Keep key facts, decisions, tool results and open tasks.\n\n{conversation}",
  summary_max_chars: 2000,
  pack_enabled: true,
  pack_item_max_chars: 400,
  pack_total_max_chars: 8000,
  cache_ttl_hours: 24,
  summary_timeout_ms: 15000,
  compact_timeout_ms: 15000,
  max_rounds: 16,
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

async function loadCompaction(): Promise<void> {
  const res = await api<CompactionConfigView>("/api/compaction-config");
  compaction.max_items = res.max_items ?? 80;
  compaction.keep_recent_items = res.keep_recent_items ?? 20;
  compaction.native_trigger_enabled = Boolean(res.native_trigger_enabled);
  compaction.compact_endpoint_enabled = Boolean(res.compact_endpoint_enabled);
  compaction.compact_endpoint_path = res.compact_endpoint_path || "/responses/compact";
  compaction.compact_endpoint_provider = res.compact_endpoint_provider || "";
  compaction.summary_enabled = Boolean(res.summary_enabled);
  compaction.summary_model = res.summary_model || "";
  compaction.summary_provider = res.summary_provider || "";
  compaction.summary_prompt = res.summary_prompt || "";
  compaction.summary_max_chars = res.summary_max_chars ?? 2000;
  compaction.pack_enabled = Boolean(res.pack_enabled);
  compaction.pack_item_max_chars = res.pack_item_max_chars ?? 400;
  compaction.pack_total_max_chars = res.pack_total_max_chars ?? 8000;
  compaction.cache_ttl_hours = res.cache_ttl_hours ?? 24;
  compaction.summary_timeout_ms = res.summary_timeout_ms ?? 15000;
  compaction.compact_timeout_ms = res.compact_timeout_ms ?? 15000;
  compaction.max_rounds = res.max_rounds ?? 16;
}

async function loadMarkers(): Promise<void> {
  const res = await api<{ markers: CapabilityMarker[] }>("/api/capability-markers");
  markers.value = res.markers || [];
}

async function loadAll(): Promise<void> {
  loading.value = true;
  error.value = "";
  try {
    await Promise.all([loadSmtp(), loadRegistration(), loadCompaction(), loadMarkers()]);
  } catch (e: any) {
    error.value = e.message;
    toast(e.message, "error");
  } finally {
    loading.value = false;
  }
}

async function clearMarker(id: string): Promise<void> {
  clearingMarker.value = id;
  error.value = "";
  try {
    await api(`/api/capability-markers/${encodeURIComponent(id)}`, { method: "DELETE" });
    toast(t("settings.markersCleared"), "success");
    await loadMarkers();
  } catch (e: any) {
    error.value = e.message;
    toast(e.message, "error");
  } finally {
    clearingMarker.value = "";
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

async function saveCompaction(): Promise<void> {
  savingCompaction.value = true;
  error.value = "";
  try {
    await api("/api/compaction-config", {
      method: "PUT",
      body: {
        max_items: Number(compaction.max_items),
        keep_recent_items: Number(compaction.keep_recent_items),
        native_trigger_enabled: compaction.native_trigger_enabled,
        compact_endpoint_enabled: compaction.compact_endpoint_enabled,
        compact_endpoint_path: compaction.compact_endpoint_path.trim(),
        compact_endpoint_provider: compaction.compact_endpoint_provider.trim(),
        summary_enabled: compaction.summary_enabled,
        summary_model: compaction.summary_model.trim(),
        summary_provider: compaction.summary_provider.trim(),
        summary_prompt: compaction.summary_prompt,
        summary_max_chars: Number(compaction.summary_max_chars),
        pack_enabled: compaction.pack_enabled,
        pack_item_max_chars: Number(compaction.pack_item_max_chars),
        pack_total_max_chars: Number(compaction.pack_total_max_chars),
        cache_ttl_hours: Number(compaction.cache_ttl_hours),
        summary_timeout_ms: Number(compaction.summary_timeout_ms),
        compact_timeout_ms: Number(compaction.compact_timeout_ms),
        max_rounds: Number(compaction.max_rounds),
      },
    });
    toast(t("settings.compactionSaved"), "success");
  } catch (e: any) {
    error.value = e.message;
    toast(e.message, "error");
  } finally {
    savingCompaction.value = false;
  }
}

onMounted(loadAll);
</script>

<template>
  <div class="grid gap-6">
    <div class="flex flex-wrap items-end justify-between gap-3">
      <div class="grid gap-1">
        <h2 class="text-xl font-semibold tracking-tight">{{ t("settings.title") }}</h2>
        <p class="text-sm text-muted-foreground">{{ t("settings.subtitle") }}</p>
      </div>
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

    <template v-else>
      <Card>
        <CardHeader>
          <CardTitle>{{ t("settings.smtpTitle") }}</CardTitle>
          <CardDescription>{{ t("settings.smtpSubtitle") }}</CardDescription>
        </CardHeader>
        <CardContent class="grid gap-5">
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
        </CardContent>
      </Card>

      <Card>
        <CardHeader>
          <CardTitle>{{ t("settings.testTitle") }}</CardTitle>
          <CardDescription>{{ t("settings.testSubtitle") }}</CardDescription>
        </CardHeader>
        <CardContent class="grid gap-4">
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
        </CardContent>
      </Card>

      <Card>
        <CardHeader>
          <CardTitle>{{ t("settings.regTitle") }}</CardTitle>
          <CardDescription>{{ t("settings.regSubtitle") }}</CardDescription>
        </CardHeader>
        <CardContent class="grid gap-5">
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
        </CardContent>
      </Card>

      <Card>
        <CardHeader>
          <CardTitle>{{ t("settings.compactionTitle") }}</CardTitle>
          <CardDescription>{{ t("settings.compactionSubtitle") }}</CardDescription>
        </CardHeader>
        <CardContent class="grid gap-5">
          <div class="grid gap-4 md:grid-cols-2">
            <div class="grid gap-2">
              <Label for="comp-max-items">{{ t("settings.compactionMaxItems") }}</Label>
              <Input id="comp-max-items" v-model.number="compaction.max_items" type="number" min="2" />
            </div>
            <div class="grid gap-2">
              <Label for="comp-keep-recent">{{ t("settings.compactionKeepRecent") }}</Label>
              <Input id="comp-keep-recent" v-model.number="compaction.keep_recent_items" type="number" min="0" />
            </div>
          </div>
          <div class="grid gap-3">
            <div class="flex items-center gap-3">
              <Switch id="comp-native" v-model="compaction.native_trigger_enabled" />
              <Label for="comp-native">{{ t("settings.compactionNative") }}</Label>
            </div>
            <div class="flex items-center gap-3">
              <Switch id="comp-endpoint" v-model="compaction.compact_endpoint_enabled" />
              <Label for="comp-endpoint">{{ t("settings.compactionCompactEndpoint") }}</Label>
            </div>
            <div class="grid gap-4 md:grid-cols-2">
              <div class="grid gap-2">
                <Label for="comp-endpoint-path">{{ t("settings.compactionCompactPath") }}</Label>
                <Input id="comp-endpoint-path" v-model="compaction.compact_endpoint_path" />
              </div>
              <div class="grid gap-2">
                <Label for="comp-endpoint-provider">{{ t("settings.compactionCompactProvider") }}</Label>
                <Input id="comp-endpoint-provider" v-model="compaction.compact_endpoint_provider" />
              </div>
              <div class="grid gap-2">
                <Label for="comp-compact-timeout">{{ t("settings.compactionCompactTimeout") }}</Label>
                <Input id="comp-compact-timeout" v-model.number="compaction.compact_timeout_ms" type="number" min="100" max="600000" />
              </div>
            </div>
            <div class="flex items-center gap-3">
              <Switch id="comp-summary" v-model="compaction.summary_enabled" />
              <Label for="comp-summary">{{ t("settings.compactionSummary") }}</Label>
            </div>
            <div class="grid gap-4 md:grid-cols-2">
              <div class="grid gap-2">
                <Label for="comp-summary-model">{{ t("settings.compactionSummaryModel") }}</Label>
                <Input id="comp-summary-model" v-model="compaction.summary_model" />
              </div>
              <div class="grid gap-2">
                <Label for="comp-summary-provider">{{ t("settings.compactionSummaryProvider") }}</Label>
                <Input id="comp-summary-provider" v-model="compaction.summary_provider" />
              </div>
              <p class="text-xs text-muted-foreground md:col-span-2">{{ t("settings.compactionProviderHint") }}</p>
              <div class="grid gap-2 md:col-span-2">
                <Label for="comp-summary-prompt">{{ t("settings.compactionSummaryPrompt") }}</Label>
                <Textarea id="comp-summary-prompt" v-model="compaction.summary_prompt" class="font-mono text-xs min-h-24" />
              </div>
              <div class="grid gap-2">
                <Label for="comp-summary-max-chars">{{ t("settings.compactionSummaryMaxChars") }}</Label>
                <Input id="comp-summary-max-chars" v-model.number="compaction.summary_max_chars" type="number" min="16" />
              </div>
              <div class="grid gap-2">
                <Label for="comp-summary-timeout">{{ t("settings.compactionSummaryTimeout") }}</Label>
                <Input id="comp-summary-timeout" v-model.number="compaction.summary_timeout_ms" type="number" min="100" max="600000" />
              </div>
            </div>
            <div class="flex items-center gap-3">
              <Switch id="comp-pack" v-model="compaction.pack_enabled" />
              <Label for="comp-pack">{{ t("settings.compactionPack") }}</Label>
            </div>
            <div class="grid gap-4 md:grid-cols-2">
              <div class="grid gap-2">
                <Label for="comp-pack-item">{{ t("settings.compactionPackItemMaxChars") }}</Label>
                <Input id="comp-pack-item" v-model.number="compaction.pack_item_max_chars" type="number" min="16" />
              </div>
              <div class="grid gap-2">
                <Label for="comp-pack-total">{{ t("settings.compactionPackTotalMaxChars") }}</Label>
                <Input id="comp-pack-total" v-model.number="compaction.pack_total_max_chars" type="number" min="64" />
              </div>
              <div class="grid gap-2">
                <Label for="comp-cache-ttl">{{ t("settings.compactionCacheTtl") }}</Label>
                <Input id="comp-cache-ttl" v-model.number="compaction.cache_ttl_hours" type="number" min="1" />
              </div>
              <div class="grid gap-2">
                <Label for="comp-max-rounds">{{ t("settings.compactionMaxRounds") }}</Label>
                <Input id="comp-max-rounds" v-model.number="compaction.max_rounds" type="number" min="1" max="64" />
              </div>
            </div>
          </div>
          <div class="flex flex-wrap items-center gap-3">
            <Button :disabled="savingCompaction" @click="saveCompaction">
              <Loader2Icon v-if="savingCompaction" class="animate-spin" />
              {{ t("settings.compactionSave") }}
            </Button>
          </div>
        </CardContent>
      </Card>

      <Card>
        <CardHeader>
          <CardTitle>{{ t("settings.markersTitle") }}</CardTitle>
          <CardDescription>{{ t("settings.markersSubtitle") }}</CardDescription>
        </CardHeader>
        <CardContent class="grid gap-4">
          <div class="rounded-lg border">
            <Table>
              <TableHeader>
                <TableRow>
                  <TableHead>{{ t("settings.markersProvider") }}</TableHead>
                  <TableHead>{{ t("settings.markersKey") }}</TableHead>
                  <TableHead>{{ t("settings.markersModel") }}</TableHead>
                  <TableHead>{{ t("settings.markersProtocol") }}</TableHead>
                  <TableHead>{{ t("settings.markersFeature") }}</TableHead>
                  <TableHead>{{ t("settings.markersMarkedAt") }}</TableHead>
                  <TableHead>{{ t("settings.markersExpiresAt") }}</TableHead>
                  <TableHead class="text-right"></TableHead>
                </TableRow>
              </TableHeader>
              <TableBody>
                <TableRow v-for="marker in markers" :key="marker.id">
                  <TableCell class="font-medium">
                    {{ marker.provider_name || marker.provider_account_id }}
                  </TableCell>
                  <TableCell class="font-mono text-xs">{{ marker.key_prefix || "-" }}</TableCell>
                  <TableCell class="font-mono text-xs">{{ marker.model }}</TableCell>
                  <TableCell class="font-mono text-xs">{{ marker.protocol }}</TableCell>
                  <TableCell class="font-mono text-xs">{{ marker.feature }}</TableCell>
                  <TableCell class="text-xs tabular-nums">{{ marker.marked_at }}</TableCell>
                  <TableCell class="text-xs tabular-nums">
                    <span>{{ marker.expires_at }}</span>
                    <span v-if="marker.expired" class="ml-1 text-destructive">
                      ({{ t("settings.markersExpired") }})
                    </span>
                  </TableCell>
                  <TableCell class="text-right">
                    <Button
                      variant="outline"
                      size="sm"
                      :disabled="clearingMarker === marker.id"
                      @click="clearMarker(marker.id)"
                    >
                      <Loader2Icon
                        v-if="clearingMarker === marker.id"
                        class="animate-spin"
                      />
                      {{ t("settings.markersClear") }}
                    </Button>
                  </TableCell>
                </TableRow>
                <TableEmpty v-if="!markers.length" :colspan="8">
                  {{ t("settings.markersEmpty") }}
                </TableEmpty>
              </TableBody>
            </Table>
          </div>
          <p v-if="markers.some((m) => m.last_error)" class="text-xs text-muted-foreground">
            {{ t("settings.markersLastError") }}:
            <span v-for="marker in markers.filter((m) => m.last_error)" :key="`err-${marker.id}`" class="mr-3 font-mono">
              {{ marker.model }}/{{ marker.feature }}: {{ marker.last_error }}
            </span>
          </p>
        </CardContent>
      </Card>
    </template>
  </div>
</template>
