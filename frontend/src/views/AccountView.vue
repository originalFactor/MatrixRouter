<script setup lang="ts">
import { onMounted, ref } from "vue";
import { RefreshCwIcon } from "@lucide/vue";
import { api, fmtMicros, fmtNumber, fmtTime, protocolLabel } from "../api";
import type { ApiKey, BillingRecord, LedgerEntry, RequestRecord, SessionRecord, UsageRecord, UserDetail } from "../types/api";
import { enumLabel, t } from "../i18n";
import { toast } from "../store";
import { confirmDialog } from "../lib/confirm";
import { Badge } from "@/components/ui/badge";
import { Button } from "@/components/ui/button";
import { Card, CardAction, CardContent, CardDescription, CardHeader, CardTitle } from "@/components/ui/card";
import { Input } from "@/components/ui/input";
import { Label } from "@/components/ui/label";
import { Skeleton } from "@/components/ui/skeleton";
import {
  Table,
  TableBody,
  TableCell,
  TableEmpty,
  TableHead,
  TableHeader,
  TableRow,
} from "@/components/ui/table";
import { Tabs, TabsContent, TabsList, TabsTrigger } from "@/components/ui/tabs";
import SecretBox from "../components/SecretBox.vue";
import StatCard from "../components/StatCard.vue";
import StatusBadge from "../components/StatusBadge.vue";

const me = ref<UserDetail | null>(null);
const keys = ref<ApiKey[]>([]);
const ledger = ref<LedgerEntry[]>([]);
const billing = ref<BillingRecord[]>([]);
const usage = ref<UsageRecord[]>([]);
const requests = ref<RequestRecord[]>([]);
const sessions = ref<SessionRecord[]>([]);
const tab = ref("keys");
const keyLabel = ref("default");
const secretResult = ref("");
const busy = ref(false);

async function load() {
  try {
    const [m, k, l, b, u, r, s] = await Promise.all([
      api<UserDetail>("/api/me"),
      api<{ keys?: ApiKey[] }>("/api/me/api-keys"),
      api<{ entries?: LedgerEntry[] }>("/api/me/ledger?limit=100"),
      api<{ records?: BillingRecord[] }>("/api/me/billing?limit=100"),
      api<{ records?: UsageRecord[] }>("/api/me/usage?limit=100"),
      api<{ requests?: RequestRecord[] }>("/api/me/requests?limit=50"),
      api<{ sessions?: SessionRecord[] }>("/api/me/sessions?limit=50"),
    ]);
    me.value = m;
    keys.value = k.keys || [];
    ledger.value = l.entries || [];
    billing.value = b.records || [];
    usage.value = u.records || [];
    requests.value = r.requests || [];
    sessions.value = s.sessions || [];
  } catch (e: any) {
    toast(e.message, "error");
  }
}

async function createKey(): Promise<void> {
  busy.value = true;
  try {
    const res = await api<{ key: string }>("/api/me/api-keys", {
      method: "POST",
      body: { label: keyLabel.value || "default" },
    });
    secretResult.value = res.key;
    toast(t("account.keyCreated"), "success");
    await load();
  } catch (e: any) {
    toast(e.message, "error");
  } finally {
    busy.value = false;
  }
}

async function revokeKey(k: ApiKey): Promise<void> {
  const ok = await confirmDialog({
    title: t("account.revokeConfirm"),
    confirmText: t("account.revoke"),
  });
  if (!ok) return;
  try {
    await api(`/api/me/api-keys/${k.id}`, { method: "DELETE" });
    toast(t("account.keyRevoked"), "success");
    await load();
  } catch (e: any) {
    toast(e.message, "error");
  }
}

async function deleteSession(s: SessionRecord): Promise<void> {
  const ok = await confirmDialog({
    title: t("account.deleteSessionConfirm"),
    confirmText: t("common.delete"),
  });
  if (!ok) return;
  try {
    await api(`/api/me/sessions/${s.id}`, { method: "DELETE" });
    toast(t("account.sessionDeleted"), "success");
    await load();
  } catch (e: any) {
    toast(e.message, "error");
  }
}

onMounted(load);
</script>

<template>
  <div v-if="me" class="grid gap-6">
    <div class="grid grid-cols-[repeat(auto-fit,minmax(180px,1fr))] gap-4">
      <StatCard :label="t('common.account')" :value="me.user.username">
        <template #hint>
          <span class="inline-flex flex-wrap items-center gap-1.5">
            <Badge variant="secondary">{{ enumLabel("role", me.user.role) }}</Badge>
            <StatusBadge :status="me.user.status" :label="enumLabel('status', me.user.status)" />
          </span>
        </template>
      </StatCard>
      <StatCard
        :label="t('account.walletBalance')"
        :value="fmtMicros(me.wallet?.balance_micros, me.wallet?.currency)"
        :hint="t('account.prepaidHint')"
      />
      <StatCard
        :label="t('account.apiKeys')"
        :value="keys.filter((k) => k.status === 'active').length"
        :hint="t('account.activeKeysHint')"
      />
      <StatCard
        :label="t('account.sessions')"
        :value="sessions.length"
        :hint="t('account.sessionsHint')"
      />
    </div>

    <Card>
      <CardHeader>
        <CardTitle>{{ t("account.myApiKeys") }}</CardTitle>
        <CardDescription>{{ t("account.keysUsageHint") }}</CardDescription>
        <CardAction>
          <Button variant="outline" size="sm" @click="load">
            <RefreshCwIcon />
            {{ t("common.refresh") }}
          </Button>
        </CardAction>
      </CardHeader>
      <CardContent class="grid gap-4">
        <form class="flex flex-wrap items-end gap-3" @submit.prevent="createKey">
          <div class="grid min-w-48 gap-2">
            <Label for="account-key-label">{{ t("account.newKeyLabel") }}</Label>
            <Input
              id="account-key-label"
              v-model="keyLabel"
              :placeholder="t('account.keyLabelPlaceholder')"
            />
          </div>
          <Button type="submit" :disabled="busy">{{ t("account.createApiKey") }}</Button>
        </form>

        <SecretBox
          v-if="secretResult"
          :title="t('account.newKeyShownOnce')"
          :value="secretResult"
          copied-key="account.copied"
          clipboard-key="account.clipboardUnavailable"
        />

        <div class="rounded-lg border">
          <Table>
            <TableHeader>
              <TableRow>
                <TableHead>{{ t("common.label") }}</TableHead>
                <TableHead>{{ t("common.prefix") }}</TableHead>
                <TableHead>{{ t("common.status") }}</TableHead>
                <TableHead>{{ t("common.created") }}</TableHead>
                <TableHead>{{ t("common.lastUsed") }}</TableHead>
                <TableHead class="text-right"></TableHead>
              </TableRow>
            </TableHeader>
            <TableBody>
              <TableRow v-for="k in keys" :key="k.id">
                <TableCell>{{ k.label }}</TableCell>
                <TableCell class="font-mono text-xs">{{ k.prefix }}</TableCell>
                <TableCell>
                  <StatusBadge :status="k.status" :label="enumLabel('status', k.status)" />
                </TableCell>
                <TableCell>{{ fmtTime(k.created_at) }}</TableCell>
                <TableCell>{{ k.last_used_at ? fmtTime(k.last_used_at) : "-" }}</TableCell>
                <TableCell class="text-right">
                  <Button
                    v-if="k.status === 'active'"
                    variant="destructive"
                    size="sm"
                    @click="revokeKey(k)"
                  >
                    {{ t("account.revoke") }}
                  </Button>
                </TableCell>
              </TableRow>
              <TableEmpty v-if="!keys.length" :colspan="6">{{ t("account.noKeys") }}</TableEmpty>
            </TableBody>
          </Table>
        </div>
      </CardContent>
    </Card>

    <Card>
      <CardContent>
        <Tabs v-model="tab" class="gap-4">
          <TabsList class="w-full max-w-full overflow-x-auto overflow-y-hidden">
            <TabsTrigger class="flex-none" value="ledger">{{ t("account.tab.ledger") }}</TabsTrigger>
            <TabsTrigger class="flex-none" value="billing">{{ t("account.tab.billing") }}</TabsTrigger>
            <TabsTrigger class="flex-none" value="usage">{{ t("account.tab.usage") }}</TabsTrigger>
            <TabsTrigger class="flex-none" value="requests">{{ t("account.tab.requests") }}</TabsTrigger>
            <TabsTrigger class="flex-none" value="sessions">{{ t("account.tab.sessions") }}</TabsTrigger>
          </TabsList>

          <TabsContent value="ledger" class="rounded-lg border">
            <Table>
              <TableHeader>
                <TableRow>
                  <TableHead>{{ t("common.time") }}</TableHead>
                  <TableHead>{{ t("common.type") }}</TableHead>
                  <TableHead class="text-right">{{ t("common.amount") }}</TableHead>
                  <TableHead class="text-right">{{ t("common.balanceAfter") }}</TableHead>
                  <TableHead>{{ t("common.request") }}</TableHead>
                  <TableHead>{{ t("common.idempotencyKey") }}</TableHead>
                </TableRow>
              </TableHeader>
              <TableBody>
                <TableRow v-for="e in ledger" :key="e.id">
                  <TableCell>{{ fmtTime(e.created_at) }}</TableCell>
                  <TableCell>{{ enumLabel("ledgerType", e.type) }}</TableCell>
                  <TableCell class="text-right tabular-nums">
                    {{ fmtMicros(e.amount_micros, e.currency) }}
                  </TableCell>
                  <TableCell class="text-right tabular-nums">
                    {{ fmtMicros(e.balance_after_micros, e.currency) }}
                  </TableCell>
                  <TableCell class="font-mono text-xs">{{ e.request_id || "-" }}</TableCell>
                  <TableCell class="font-mono text-xs">{{ e.idempotency_key }}</TableCell>
                </TableRow>
                <TableEmpty v-if="!ledger.length" :colspan="6">{{ t("account.noLedger") }}</TableEmpty>
              </TableBody>
            </Table>
          </TabsContent>

          <TabsContent value="billing" class="rounded-lg border">
            <Table>
              <TableHeader>
                <TableRow>
                  <TableHead>{{ t("common.time") }}</TableHead>
                  <TableHead>{{ t("common.request") }}</TableHead>
                  <TableHead class="text-right">{{ t("common.amount") }}</TableHead>
                  <TableHead>{{ t("common.status") }}</TableHead>
                </TableRow>
              </TableHeader>
              <TableBody>
                <TableRow v-for="b in billing" :key="b.id">
                  <TableCell>{{ fmtTime(b.created_at) }}</TableCell>
                  <TableCell class="font-mono text-xs">{{ b.request_id }}</TableCell>
                  <TableCell class="text-right tabular-nums">
                    {{ fmtMicros(b.amount_micros, b.currency) }}
                  </TableCell>
                  <TableCell>
                    <StatusBadge :status="b.status" :label="enumLabel('status', b.status)" />
                  </TableCell>
                </TableRow>
                <TableEmpty v-if="!billing.length" :colspan="4">{{ t("account.noBilling") }}</TableEmpty>
              </TableBody>
            </Table>
          </TabsContent>

          <TabsContent value="usage" class="rounded-lg border">
            <Table>
              <TableHeader>
                <TableRow>
                  <TableHead>{{ t("common.time") }}</TableHead>
                  <TableHead>{{ t("common.request") }}</TableHead>
                  <TableHead>{{ t("common.source") }}</TableHead>
                  <TableHead class="text-right">{{ t("account.prompt") }}</TableHead>
                  <TableHead class="text-right">{{ t("account.completion") }}</TableHead>
                  <TableHead class="text-right">{{ t("account.total") }}</TableHead>
                </TableRow>
              </TableHeader>
              <TableBody>
                <TableRow v-for="u in usage" :key="u.id">
                  <TableCell>{{ fmtTime(u.created_at) }}</TableCell>
                  <TableCell class="font-mono text-xs">{{ u.request_id }}</TableCell>
                  <TableCell>{{ enumLabel("usageSource", u.usage_source) }}</TableCell>
                  <TableCell class="text-right tabular-nums">{{ fmtNumber(u.prompt_tokens) }}</TableCell>
                  <TableCell class="text-right tabular-nums">{{ fmtNumber(u.completion_tokens) }}</TableCell>
                  <TableCell class="text-right tabular-nums">{{ fmtNumber(u.total_tokens) }}</TableCell>
                </TableRow>
                <TableEmpty v-if="!usage.length" :colspan="6">{{ t("account.noUsage") }}</TableEmpty>
              </TableBody>
            </Table>
          </TabsContent>

          <TabsContent value="requests" class="rounded-lg border">
            <Table>
              <TableHeader>
                <TableRow>
                  <TableHead>{{ t("common.time") }}</TableHead>
                  <TableHead>{{ t("common.request") }}</TableHead>
                  <TableHead>{{ t("common.model") }}</TableHead>
                  <TableHead>{{ t("common.protocol") }}</TableHead>
                  <TableHead>{{ t("common.status") }}</TableHead>
                  <TableHead>{{ t("account.finish") }}</TableHead>
                </TableRow>
              </TableHeader>
              <TableBody>
                <TableRow v-for="r in requests" :key="r.id">
                  <TableCell>{{ fmtTime(r.created_at) }}</TableCell>
                  <TableCell class="font-mono text-xs">{{ r.id.slice(0, 8) }}…</TableCell>
                  <TableCell>{{ r.model }}</TableCell>
                  <TableCell>{{ protocolLabel(r.protocol) }}</TableCell>
                  <TableCell>
                    <StatusBadge :status="r.status" :label="enumLabel('status', r.status)" />
                  </TableCell>
                  <TableCell>{{ r.finish_reason || "-" }}</TableCell>
                </TableRow>
                <TableEmpty v-if="!requests.length" :colspan="6">{{ t("account.noRequests") }}</TableEmpty>
              </TableBody>
            </Table>
          </TabsContent>

          <TabsContent value="sessions" class="rounded-lg border">
            <Table>
              <TableHeader>
                <TableRow>
                  <TableHead>{{ t("common.updated") }}</TableHead>
                  <TableHead>{{ t("account.session") }}</TableHead>
                  <TableHead>{{ t("common.protocol") }}</TableHead>
                  <TableHead>{{ t("common.model") }}</TableHead>
                  <TableHead>{{ t("common.title") }}</TableHead>
                  <TableHead>{{ t("common.expires") }}</TableHead>
                  <TableHead class="text-right"></TableHead>
                </TableRow>
              </TableHeader>
              <TableBody>
                <TableRow v-for="s in sessions" :key="s.id">
                  <TableCell>{{ fmtTime(s.updated_at) }}</TableCell>
                  <TableCell class="font-mono text-xs">{{ s.id.slice(0, 8) }}…</TableCell>
                  <TableCell>{{ protocolLabel(s.protocol) }}</TableCell>
                  <TableCell>{{ s.model }}</TableCell>
                  <TableCell>{{ s.title || "-" }}</TableCell>
                  <TableCell>{{ fmtTime(s.expires_at) }}</TableCell>
                  <TableCell class="text-right">
                    <Button variant="destructive" size="sm" @click="deleteSession(s)">
                      {{ t("common.delete") }}
                    </Button>
                  </TableCell>
                </TableRow>
                <TableEmpty v-if="!sessions.length" :colspan="7">
                  {{ t("account.noSessionsStored") }}
                </TableEmpty>
              </TableBody>
            </Table>
          </TabsContent>
        </Tabs>
      </CardContent>
    </Card>
  </div>
  <div v-else class="grid gap-4">
    <span class="sr-only">{{ t("account.loading") }}</span>
    <div class="grid grid-cols-[repeat(auto-fit,minmax(180px,1fr))] gap-4">
      <Skeleton v-for="i in 4" :key="i" class="h-24 w-full" />
    </div>
    <Skeleton class="h-64 w-full" />
  </div>
</template>
