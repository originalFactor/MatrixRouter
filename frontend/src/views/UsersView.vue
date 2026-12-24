<script setup lang="ts">
import { computed, onMounted, reactive, ref } from "vue";
import { RefreshCwIcon } from "@lucide/vue";
import { api, fmtMicros, fmtTime } from "../api";
import type { BillingRecord, LedgerEntry, UserDetail, UserDetailUser } from "../types/api";
import type { User } from "../store";

interface UserRow extends User {
  created_at: string;
  status: string;
  wallet?: { balance_micros?: number | null; currency?: string } | null;
}
import { enumLabel, t } from "../i18n";
import { toast } from "../store";
import { confirmDialog } from "../lib/confirm";
import { Button } from "@/components/ui/button";
import {
  Card,
  CardAction,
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
import StatusBadge from "../components/StatusBadge.vue";

const users = ref<UserRow[]>([]);
const selectedId = ref("");
const detail = ref<UserDetail | null>(null);
const ledger = ref<LedgerEntry[]>([]);
const billing = ref<BillingRecord[]>([]);
const tab = ref("overview");
const busy = ref(false);
const error = ref("");
const secretResult = ref<{ title: string; value: string } | null>(null);

const createForm = reactive({ username: "", role: "user" });
const adjustForm = reactive({ amount: "", note: "", idempotencyKey: "" });
const keyLabel = ref("default");
const quotaForm = reactive({ max_concurrent: 8, max_requests_per_minute: 300 });

const selected = computed<UserDetailUser | UserRow | undefined>(
  () => detail.value?.user || users.value.find((u) => u.id === selectedId.value),
);

async function loadUsers(): Promise<void> {
  try {
    const res = await api<{ users?: UserRow[] }>("/api/users");
    users.value = res.users || [];
  } catch (e: any) {
    error.value = e.message;
    toast(e.message, "error");
  }
}

async function selectUser(id: string): Promise<void> {
  selectedId.value = id;
  tab.value = "overview";
  secretResult.value = null;
  await loadDetail();
}

async function loadDetail(): Promise<void> {
  if (!selectedId.value) return;
  try {
    const [d, l, b] = await Promise.all([
      api<UserDetail>(`/api/users/${selectedId.value}`),
      api<{ entries?: LedgerEntry[] }>(`/api/users/${selectedId.value}/ledger?limit=100`),
      api<{ records?: BillingRecord[] }>(`/api/users/${selectedId.value}/billing?limit=100`),
    ]);
    detail.value = d;
    ledger.value = l.entries || [];
    billing.value = b.records || [];
    quotaForm.max_concurrent = d.quota?.max_concurrent ?? 8;
    quotaForm.max_requests_per_minute = d.quota?.max_requests_per_minute ?? 300;
  } catch (e: any) {
    toast(e.message, "error");
  }
}

async function run(action: () => Promise<unknown>, okMessage?: string): Promise<void> {
  busy.value = true;
  error.value = "";
  try {
    await action();
    if (okMessage) toast(okMessage, "success");
    await loadUsers();
    await loadDetail();
  } catch (e: any) {
    error.value = e.message;
    toast(e.message, "error");
  } finally {
    busy.value = false;
  }
}

async function createUser(): Promise<void> {
  if (!createForm.username.trim()) return;
  busy.value = true;
  try {
    const res = await api<{ user: User; invite_token: string }>("/api/users", {
      method: "POST",
      body: { username: createForm.username.trim(), role: createForm.role },
    });
    secretResult.value = {
      title: t("users.inviteLinkTitle", { username: res.user.username }),
      value: `${window.location.origin}/invite?token=${res.invite_token}`,
    };
    createForm.username = "";
    toast(t("users.userCreated"), "success");
    await loadUsers();
    await selectUser(res.user.id);
  } catch (e: any) {
    error.value = e.message;
    toast(e.message, "error");
  } finally {
    busy.value = false;
  }
}

async function regenerateInvite(): Promise<void> {
  if (!selectedId.value) return;
  busy.value = true;
  try {
    const res = await api<{ invite_token: string }>(`/api/users/${selectedId.value}/invites`, { method: "POST", body: {} });
    secretResult.value = {
      title: t("users.newInviteTitle"),
      value: `${window.location.origin}/invite?token=${res.invite_token}`,
    };
    toast(t("users.inviteRegenerated"), "success");
    await loadUsers();
    await loadDetail();
  } catch (e: any) {
    toast(e.message, "error");
  } finally {
    busy.value = false;
  }
}

async function adjustWallet(): Promise<void> {
  const amount = Number(adjustForm.amount);
  if (!Number.isFinite(amount) || amount === 0) {
    toast(t("users.invalidAmount"), "error");
    return;
  }
  const micros = Math.round(amount * 1_000_000);
  const idem = adjustForm.idempotencyKey.trim() || `admin-adjust-${Date.now()}`;
  await run(async () => {
    await api(`/api/users/${selectedId.value}/wallet/adjust`, {
      method: "POST",
      body: { amount_micros: micros, idempotency_key: idem, note: adjustForm.note },
    });
    adjustForm.amount = "";
    adjustForm.note = "";
    adjustForm.idempotencyKey = "";
  }, t("users.walletAdjusted"));
}

async function createApiKey(): Promise<void> {
  busy.value = true;
  try {
    const res = await api<{ key: string }>(`/api/users/${selectedId.value}/api-keys`, {
      method: "POST",
      body: { label: keyLabel.value || "default" },
    });
    secretResult.value = { title: t("users.newKeyTitle"), value: res.key };
    toast(t("users.keyCreated"), "success");
    await loadDetail();
  } catch (e: any) {
    toast(e.message, "error");
  } finally {
    busy.value = false;
  }
}

async function revokeApiKey(keyId: string): Promise<void> {
  const ok = await confirmDialog({
    title: t("users.revokeKeyConfirm"),
    confirmText: t("users.revoke"),
  });
  if (!ok) return;
  await run(
    () => api(`/api/users/${selectedId.value}/api-keys/${keyId}`, { method: "DELETE" }),
    t("users.keyRevoked"),
  );
}

async function toggleStatus(): Promise<void> {
  const u = selected.value;
  if (!u) return;
  const next = u.status === "disabled" ? "active" : "disabled";
  if (next === "disabled") {
    const ok = await confirmDialog({
      title: t("users.disableUserConfirm", { username: u.username }),
      confirmText: t("users.disableUser"),
    });
    if (!ok) return;
  }
  await run(
    () => api(`/api/users/${u.id}`, { method: "PATCH", body: { status: next } }),
    t("users.userStatusUpdated", { status: enumLabel("status", next) }),
  );
}

async function saveQuota(): Promise<void> {
  await run(
    () =>
      api(`/api/users/${selectedId.value}/quota`, {
        method: "PUT",
        body: {
          max_concurrent: Number(quotaForm.max_concurrent),
          max_requests_per_minute: Number(quotaForm.max_requests_per_minute),
        },
      }),
    t("users.quotaSaved"),
  );
}

async function revokeAdminSessions(): Promise<void> {
  await run(
    () => api(`/api/users/${selectedId.value}/sessions/revoke`, { method: "POST", body: {} }),
    t("users.adminSessionsRevoked"),
  );
}

async function deleteGatewaySessions(): Promise<void> {
  const ok = await confirmDialog({
    title: t("users.deleteGatewaySessionsConfirm"),
    confirmText: t("common.delete"),
  });
  if (!ok) return;
  await run(
    () => api(`/api/users/${selectedId.value}/sessions`, { method: "DELETE" }),
    t("users.gatewaySessionsDeleted"),
  );
}

onMounted(async () => {
  await loadUsers();
  if (users.value.length) await selectUser(users.value[0].id);
});
</script>

<template>
  <div class="grid gap-6">
    <Card>
      <CardHeader>
        <CardTitle>{{ t("users.title") }}</CardTitle>
        <CardDescription>{{ t("users.subtitle") }}</CardDescription>
        <CardAction>
          <Button variant="outline" size="sm" :disabled="busy" @click="loadUsers">
            <RefreshCwIcon />
            {{ t("common.refresh") }}
          </Button>
        </CardAction>
      </CardHeader>
      <CardContent class="grid gap-4">
        <form class="flex flex-wrap items-end gap-3" @submit.prevent="createUser">
          <div class="grid min-w-52 gap-2">
            <Label for="new-username">{{ t("users.newUsername") }}</Label>
            <Input
              id="new-username"
              v-model="createForm.username"
              :placeholder="t('users.usernamePlaceholder')"
              required
            />
          </div>
          <div class="grid gap-2">
            <Label for="new-user-role">{{ t("common.role") }}</Label>
            <Select v-model="createForm.role">
              <SelectTrigger id="new-user-role" class="w-36">
                <SelectValue />
              </SelectTrigger>
              <SelectContent>
                <SelectItem value="user">{{ enumLabel("role", "user") }}</SelectItem>
                <SelectItem value="admin">{{ enumLabel("role", "admin") }}</SelectItem>
              </SelectContent>
            </Select>
          </div>
          <Button type="submit" :disabled="busy">{{ t("users.createInvite") }}</Button>
        </form>

        <SecretBox
          v-if="secretResult"
          :title="secretResult.title"
          :value="secretResult.value"
          copied-key="users.copied"
          clipboard-key="users.clipboardUnavailable"
        />

        <div class="rounded-lg border">
          <Table>
            <TableHeader>
              <TableRow>
                <TableHead>{{ t("common.username") }}</TableHead>
                <TableHead>{{ t("common.role") }}</TableHead>
                <TableHead>{{ t("common.status") }}</TableHead>
                <TableHead class="text-right">{{ t("common.balance") }}</TableHead>
                <TableHead>{{ t("common.created") }}</TableHead>
              </TableRow>
            </TableHeader>
            <TableBody>
              <TableRow
                v-for="u in users"
                :key="u.id"
                class="cursor-pointer"
                :class="u.id === selectedId ? 'bg-muted/70' : ''"
                @click="selectUser(u.id)"
              >
                <TableCell class="font-medium">{{ u.username }}</TableCell>
                <TableCell>{{ enumLabel("role", u.role) }}</TableCell>
                <TableCell>
                  <StatusBadge :status="u.status" :label="enumLabel('status', u.status)" />
                </TableCell>
                <TableCell class="text-right tabular-nums">
                  {{ fmtMicros(u.wallet?.balance_micros, u.wallet?.currency) }}
                </TableCell>
                <TableCell>{{ fmtTime(u.created_at) }}</TableCell>
              </TableRow>
              <TableEmpty v-if="!users.length" :colspan="5">{{ t("users.noUsers") }}</TableEmpty>
            </TableBody>
          </Table>
        </div>
      </CardContent>
    </Card>

    <Card v-if="selected">
      <CardHeader>
        <CardTitle>{{ selected.username }}</CardTitle>
        <CardDescription class="font-mono text-xs">{{ selected.id }}</CardDescription>
        <CardAction>
          <div class="flex flex-wrap justify-end gap-2">
            <Button variant="outline" size="sm" :disabled="busy" @click="regenerateInvite">
              {{ t("users.newInviteLink") }}
            </Button>
            <Button variant="outline" size="sm" :disabled="busy" @click="toggleStatus">
              {{ selected.status === "disabled" ? t("users.enableUser") : t("users.disableUser") }}
            </Button>
            <Button variant="outline" size="sm" :disabled="busy" @click="revokeAdminSessions">
              {{ t("users.revokeWebSessions") }}
            </Button>
            <Button variant="destructive" size="sm" :disabled="busy" @click="deleteGatewaySessions">
              {{ t("users.deleteGatewaySessions") }}
            </Button>
          </div>
        </CardAction>
      </CardHeader>
      <CardContent>
        <Tabs v-model="tab" class="gap-4">
          <TabsList>
            <TabsTrigger value="overview">{{ t("users.tab.overview") }}</TabsTrigger>
            <TabsTrigger value="ledger">{{ t("users.tab.ledger") }}</TabsTrigger>
            <TabsTrigger value="billing">{{ t("users.tab.billing") }}</TabsTrigger>
          </TabsList>

          <TabsContent value="overview" class="grid gap-4">
            <dl class="grid grid-cols-[140px_1fr] gap-x-4 gap-y-2 text-sm">
              <dt class="text-muted-foreground">{{ t("common.status") }}</dt>
              <dd>
                <StatusBadge :status="selected.status" :label="enumLabel('status', selected.status)" />
              </dd>
              <dt class="text-muted-foreground">{{ t("common.role") }}</dt>
              <dd>{{ enumLabel("role", selected.role) }}</dd>
              <dt class="text-muted-foreground">{{ t("users.walletBalance") }}</dt>
              <dd class="font-semibold">
                {{ fmtMicros(detail?.wallet?.balance_micros, detail?.wallet?.currency) }}
              </dd>
              <dt class="text-muted-foreground">{{ t("users.inviteExpires") }}</dt>
              <dd>{{ selected.invite_expires_at ? fmtTime(String(selected.invite_expires_at)) : "-" }}</dd>
            </dl>

            <section class="grid gap-3 rounded-lg border p-4">
              <div>
                <h3 class="font-medium">{{ t("users.adjustWallet") }}</h3>
                <p class="text-sm text-muted-foreground">{{ t("users.adjustSubtitle") }}</p>
              </div>
              <form class="grid gap-3" @submit.prevent="adjustWallet">
                <div class="grid gap-3 sm:grid-cols-3">
                  <div class="grid gap-2">
                    <Label for="adjust-amount">{{ t("users.amount") }}</Label>
                    <Input
                      id="adjust-amount"
                      v-model="adjustForm.amount"
                      inputmode="decimal"
                      :placeholder="t('users.amountPlaceholder')"
                      required
                    />
                  </div>
                  <div class="grid gap-2">
                    <Label for="adjust-idem">{{ t("users.idempotencyKeyOptional") }}</Label>
                    <Input
                      id="adjust-idem"
                      v-model="adjustForm.idempotencyKey"
                      :placeholder="t('users.idempotencyPlaceholder')"
                    />
                  </div>
                  <div class="grid gap-2">
                    <Label for="adjust-note">{{ t("common.note") }}</Label>
                    <Input
                      id="adjust-note"
                      v-model="adjustForm.note"
                      :placeholder="t('users.notePlaceholder')"
                    />
                  </div>
                </div>
                <div>
                  <Button type="submit" :disabled="busy">{{ t("users.applyAdjustment") }}</Button>
                </div>
              </form>
            </section>

            <section class="grid gap-3 rounded-lg border p-4">
              <h3 class="font-medium">{{ t("users.gatewayApiKeys") }}</h3>
              <form class="flex flex-wrap items-end gap-3" @submit.prevent="createApiKey">
                <div class="grid min-w-52 gap-2">
                  <Label for="user-key-label">{{ t("common.label") }}</Label>
                  <Input
                    id="user-key-label"
                    v-model="keyLabel"
                    :placeholder="t('users.keyLabelPlaceholder')"
                  />
                </div>
                <Button type="submit" variant="outline" :disabled="busy">
                  {{ t("users.createApiKey") }}
                </Button>
              </form>
              <div class="rounded-lg border">
                <Table>
                  <TableHeader>
                    <TableRow>
                      <TableHead>{{ t("common.label") }}</TableHead>
                      <TableHead>{{ t("common.prefix") }}</TableHead>
                      <TableHead>{{ t("common.status") }}</TableHead>
                      <TableHead>{{ t("common.lastUsed") }}</TableHead>
                      <TableHead class="text-right"></TableHead>
                    </TableRow>
                  </TableHeader>
                  <TableBody>
                    <TableRow v-for="k in detail?.api_keys || []" :key="k.id">
                      <TableCell>{{ k.label }}</TableCell>
                      <TableCell class="font-mono text-xs">{{ k.prefix }}</TableCell>
                      <TableCell>
                        <StatusBadge :status="k.status" :label="enumLabel('status', k.status)" />
                      </TableCell>
                      <TableCell>{{ k.last_used_at ? fmtTime(k.last_used_at) : "-" }}</TableCell>
                      <TableCell class="text-right">
                        <Button
                          v-if="k.status === 'active'"
                          variant="destructive"
                          size="sm"
                          @click="revokeApiKey(k.id)"
                        >
                          {{ t("users.revoke") }}
                        </Button>
                      </TableCell>
                    </TableRow>
                    <TableEmpty v-if="!(detail?.api_keys || []).length" :colspan="5">
                      {{ t("users.noApiKeys") }}
                    </TableEmpty>
                  </TableBody>
                </Table>
              </div>
            </section>

            <section class="grid gap-3 rounded-lg border p-4">
              <div>
                <h3 class="font-medium">{{ t("users.quotaPolicy") }}</h3>
                <p class="text-sm text-muted-foreground">{{ t("users.quotaSubtitle") }}</p>
              </div>
              <form class="flex flex-wrap items-end gap-3" @submit.prevent="saveQuota">
                <div class="grid gap-2">
                  <Label for="quota-concurrent">{{ t("users.maxConcurrent") }}</Label>
                  <Input
                    id="quota-concurrent"
                    v-model="quotaForm.max_concurrent"
                    type="number"
                    min="1"
                    class="w-36"
                  />
                </div>
                <div class="grid gap-2">
                  <Label for="quota-rpm">{{ t("users.maxRequestsPerMinute") }}</Label>
                  <Input
                    id="quota-rpm"
                    v-model="quotaForm.max_requests_per_minute"
                    type="number"
                    min="1"
                    class="w-44"
                  />
                </div>
                <Button type="submit" variant="outline" :disabled="busy">
                  {{ t("users.saveQuota") }}
                </Button>
              </form>
            </section>
          </TabsContent>

          <TabsContent value="ledger" class="rounded-lg border">
            <Table>
              <TableHeader>
                <TableRow>
                  <TableHead>{{ t("common.time") }}</TableHead>
                  <TableHead>{{ t("common.type") }}</TableHead>
                  <TableHead class="text-right">{{ t("common.amount") }}</TableHead>
                  <TableHead class="text-right">{{ t("common.balanceAfter") }}</TableHead>
                  <TableHead>{{ t("common.idempotencyKey") }}</TableHead>
                  <TableHead>{{ t("common.metadata") }}</TableHead>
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
                  <TableCell class="font-mono text-xs">{{ e.idempotency_key }}</TableCell>
                  <TableCell class="max-w-[360px] font-mono text-xs break-all whitespace-normal">
                    {{ JSON.stringify(e.metadata) }}
                  </TableCell>
                </TableRow>
                <TableEmpty v-if="!ledger.length" :colspan="6">{{ t("users.noLedger") }}</TableEmpty>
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
                  <TableHead>{{ t("common.metadata") }}</TableHead>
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
                  <TableCell class="max-w-[360px] font-mono text-xs break-all whitespace-normal">
                    {{ JSON.stringify(b.metadata) }}
                  </TableCell>
                </TableRow>
                <TableEmpty v-if="!billing.length" :colspan="5">{{ t("users.noBilling") }}</TableEmpty>
              </TableBody>
            </Table>
          </TabsContent>
        </Tabs>
      </CardContent>
    </Card>
  </div>
</template>
