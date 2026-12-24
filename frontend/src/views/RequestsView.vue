<script setup lang="ts">
import { onMounted, reactive, ref } from "vue";
import { ChevronDownIcon, RefreshCwIcon } from "@lucide/vue";
import { api, fmtMicros, fmtNumber, fmtTime, protocolLabel } from "../api";
import type { RequestDetail, RequestRecord } from "../types/api";
import { enumLabel, t, yesNo } from "../i18n";
import { toast } from "../store";
import { Button } from "@/components/ui/button";
import {
  Card,
  CardAction,
  CardContent,
  CardDescription,
  CardHeader,
  CardTitle,
} from "@/components/ui/card";
import {
  Collapsible,
  CollapsibleContent,
  CollapsibleTrigger,
} from "@/components/ui/collapsible";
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
import CodeBlock from "../components/CodeBlock.vue";
import StatusBadge from "../components/StatusBadge.vue";

const requests = ref<RequestRecord[]>([]);
const filters = reactive({ status: "all", user_id: "", limit: 100 });
const selected = ref<string | null>(null);
const detail = ref<RequestDetail | null>(null);
const loading = ref(false);

async function load(): Promise<void> {
  loading.value = true;
  try {
    const params = new URLSearchParams({ limit: String(filters.limit) });
    if (filters.status && filters.status !== "all") params.set("status", filters.status);
    if (filters.user_id.trim()) params.set("user_id", filters.user_id.trim());
    const res = await api<{ requests?: RequestRecord[] }>(`/api/requests?${params.toString()}`);
    requests.value = res.requests || [];
  } catch (e: any) {
    toast(e.message, "error");
  } finally {
    loading.value = false;
  }
}

async function open(id: string): Promise<void> {
  selected.value = id;
  try {
    detail.value = await api<RequestDetail>(`/api/requests/${id}`);
  } catch (e: any) {
    toast(e.message, "error");
  }
}

onMounted(load);
</script>

<template>
  <div class="grid gap-6">
    <Card>
      <CardHeader>
        <CardTitle>{{ t("requests.title") }}</CardTitle>
        <CardDescription>{{ t("requests.subtitle") }}</CardDescription>
        <CardAction>
          <Button variant="outline" size="sm" :disabled="loading" @click="load">
            <RefreshCwIcon :class="{ 'animate-spin': loading }" />
            {{ t("common.refresh") }}
          </Button>
        </CardAction>
      </CardHeader>
      <CardContent class="grid gap-4">
        <div class="flex flex-wrap items-end gap-3">
          <div class="grid gap-2">
            <Label for="req-status">{{ t("common.status") }}</Label>
            <Select v-model="filters.status">
              <SelectTrigger id="req-status" class="w-40">
                <SelectValue />
              </SelectTrigger>
              <SelectContent>
                <SelectItem value="all">{{ t("common.all") }}</SelectItem>
                <SelectItem value="pending">{{ enumLabel("status", "pending") }}</SelectItem>
                <SelectItem value="succeeded">{{ enumLabel("status", "succeeded") }}</SelectItem>
                <SelectItem value="failed">{{ enumLabel("status", "failed") }}</SelectItem>
                <SelectItem value="cancelled">{{ enumLabel("status", "cancelled") }}</SelectItem>
                <SelectItem value="partial">{{ enumLabel("status", "partial") }}</SelectItem>
              </SelectContent>
            </Select>
          </div>
          <div class="grid min-w-52 gap-2">
            <Label for="req-user">{{ t("common.userId") }}</Label>
            <Input id="req-user" v-model="filters.user_id" :placeholder="t('common.optional')" />
          </div>
          <div class="grid w-28 gap-2">
            <Label for="req-limit">{{ t("common.limit") }}</Label>
            <Input id="req-limit" v-model="filters.limit" type="number" min="1" max="500" />
          </div>
          <Button @click="load">{{ t("requests.applyFilters") }}</Button>
        </div>

        <div class="rounded-lg border">
          <Table>
            <TableHeader>
              <TableRow>
                <TableHead>{{ t("requests.created") }}</TableHead>
                <TableHead>{{ t("common.request") }}</TableHead>
                <TableHead>{{ t("common.user") }}</TableHead>
                <TableHead>{{ t("common.model") }}</TableHead>
                <TableHead>{{ t("common.protocol") }}</TableHead>
                <TableHead>{{ t("common.status") }}</TableHead>
                <TableHead class="text-right">{{ t("common.http") }}</TableHead>
                <TableHead>{{ t("requests.finish") }}</TableHead>
                <TableHead>{{ t("requests.committed") }}</TableHead>
              </TableRow>
            </TableHeader>
            <TableBody>
              <TableRow
                v-for="r in requests"
                :key="r.id"
                class="cursor-pointer"
                :class="selected === r.id ? 'bg-muted/70' : ''"
                @click="open(r.id)"
              >
                <TableCell>{{ fmtTime(r.created_at) }}</TableCell>
                <TableCell class="font-mono text-xs">{{ r.id.slice(0, 8) }}…</TableCell>
                <TableCell class="font-mono text-xs">{{ r.user_id.slice(0, 8) }}…</TableCell>
                <TableCell>{{ r.model }}</TableCell>
                <TableCell>
                  {{ protocolLabel(r.protocol) }}
                  <span
                    v-if="r.upstream_protocol && r.upstream_protocol !== r.protocol"
                    class="text-xs text-muted-foreground"
                  >
                    → {{ protocolLabel(r.upstream_protocol) }}
                  </span>
                </TableCell>
                <TableCell>
                  <StatusBadge :status="r.status" :label="enumLabel('status', r.status)" />
                </TableCell>
                <TableCell class="text-right tabular-nums">{{ r.client_status_code || "-" }}</TableCell>
                <TableCell>{{ r.finish_reason || "-" }}</TableCell>
                <TableCell>{{ yesNo(r.committed) }}</TableCell>
              </TableRow>
              <TableEmpty v-if="!requests.length" :colspan="9">
                {{ t("requests.noMatch") }}
              </TableEmpty>
            </TableBody>
          </Table>
        </div>
      </CardContent>
    </Card>

    <Card v-if="detail">
      <CardHeader>
        <CardTitle>{{ t("requests.detailTitle") }}</CardTitle>
        <CardDescription class="font-mono text-xs">{{ detail.request.id }}</CardDescription>
        <CardAction>
          <StatusBadge
            :status="detail.request.status"
            :label="enumLabel('status', detail.request.status)"
          />
        </CardAction>
      </CardHeader>
      <CardContent class="grid gap-5">
        <dl class="grid gap-x-4 gap-y-2 text-sm sm:grid-cols-[160px_1fr]">
          <dt class="text-muted-foreground">{{ t("requests.userCredential") }}</dt>
          <dd class="font-mono text-xs break-all">
            {{ detail.request.user_id }} / {{ detail.request.credential_id }}
          </dd>
          <dt class="text-muted-foreground">{{ t("requests.session") }}</dt>
          <dd class="font-mono text-xs break-all">{{ detail.request.session_id || "-" }}</dd>
          <dt class="text-muted-foreground">{{ t("common.model") }}</dt>
          <dd>
            {{ detail.request.model }} ({{ protocolLabel(detail.request.protocol) }} →
            {{ protocolLabel(detail.request.upstream_protocol) }})
          </dd>
          <dt class="text-muted-foreground">{{ t("requests.stream") }}</dt>
          <dd>{{ yesNo(detail.request.is_stream) }}</dd>
          <dt class="text-muted-foreground">{{ t("requests.traceId") }}</dt>
          <dd class="font-mono text-xs break-all">{{ detail.request.trace_id }}</dd>
          <dt class="text-muted-foreground">{{ t("requests.routePolicy") }}</dt>
          <dd class="font-mono text-xs break-all">{{ detail.request.route_policy_id || "-" }}</dd>
          <dt class="text-muted-foreground">{{ t("requests.priceVersion") }}</dt>
          <dd class="font-mono text-xs break-all">{{ detail.request.price_version_id || "-" }}</dd>
          <dt class="text-muted-foreground">{{ t("common.provider") }}</dt>
          <dd class="font-mono text-xs break-all">
            {{
              t("requests.providerSummary", {
                template: detail.request.provider_template_id || "-",
                account: detail.request.provider_account_id || "-",
                key: detail.request.provider_key_id || "-",
              })
            }}
          </dd>
          <dt class="text-muted-foreground">{{ t("common.error") }}</dt>
          <dd class="break-words">
            <StatusBadge
              v-if="detail.request.error_category"
              tone="destructive"
              :label="detail.request.error_category"
            />
            {{ detail.request.error_message || "-" }}
          </dd>
          <dt class="text-muted-foreground">{{ t("requests.startedFinished") }}</dt>
          <dd>{{ fmtTime(detail.request.started_at) }} → {{ fmtTime(detail.request.finished_at) }}</dd>
        </dl>

        <section class="grid gap-2">
          <h3 class="font-medium">{{ t("requests.attempts") }}</h3>
          <div class="rounded-lg border">
            <Table>
              <TableHeader>
                <TableRow>
                  <TableHead class="text-right">#</TableHead>
                  <TableHead>{{ t("common.status") }}</TableHead>
                  <TableHead>{{ t("common.provider") }}</TableHead>
                  <TableHead>{{ t("common.model") }}</TableHead>
                  <TableHead>{{ t("common.upstream") }}</TableHead>
                  <TableHead class="text-right">{{ t("common.http") }}</TableHead>
                  <TableHead>{{ t("common.error") }}</TableHead>
                  <TableHead>{{ t("requests.committed") }}</TableHead>
                  <TableHead>{{ t("common.started") }}</TableHead>
                </TableRow>
              </TableHeader>
              <TableBody>
                <TableRow v-for="a in detail.attempts || []" :key="a.id">
                  <TableCell class="text-right tabular-nums">{{ a.attempt_no }}</TableCell>
                  <TableCell>
                    <StatusBadge :status="a.status" :label="enumLabel('status', a.status)" />
                  </TableCell>
                  <TableCell class="font-mono text-xs">
                    {{ (a.provider_account_id || "-").slice(0, 8) }} /
                    {{ (a.provider_key_id || "-").slice(0, 8) }}
                  </TableCell>
                  <TableCell>{{ a.model }}</TableCell>
                  <TableCell>{{ protocolLabel(a.upstream_protocol) }}</TableCell>
                  <TableCell class="text-right tabular-nums">{{ a.http_status || "-" }}</TableCell>
                  <TableCell class="text-xs whitespace-normal">
                    {{ a.error_category }} {{ a.error_message }}
                  </TableCell>
                  <TableCell>{{ yesNo(a.committed) }}</TableCell>
                  <TableCell>{{ fmtTime(a.started_at) }}</TableCell>
                </TableRow>
                <TableEmpty v-if="!(detail.attempts || []).length" :colspan="9">
                  {{ t("requests.noAttempts") }}
                </TableEmpty>
              </TableBody>
            </Table>
          </div>
        </section>

        <div class="grid gap-4 md:grid-cols-2">
          <section class="grid gap-3 rounded-lg border p-4">
            <h3 class="font-medium">{{ t("requests.usageTitle") }}</h3>
            <dl v-if="detail.usage" class="grid gap-x-4 gap-y-2 text-sm sm:grid-cols-[150px_1fr]">
              <dt class="text-muted-foreground">{{ t("common.source") }}</dt>
              <dd>{{ enumLabel("usageSource", detail.usage.usage_source) }}</dd>
              <dt class="text-muted-foreground">{{ t("requests.tokens") }}</dt>
              <dd>
                {{
                  t("requests.tokensSummary", {
                    prompt: fmtNumber(detail.usage.prompt_tokens),
                    completion: fmtNumber(detail.usage.completion_tokens),
                    total: fmtNumber(detail.usage.total_tokens),
                  })
                }}
              </dd>
              <dt class="text-muted-foreground">{{ t("requests.cacheReasoning") }}</dt>
              <dd>
                {{
                  t("requests.cacheReasoningSummary", {
                    read: fmtNumber(detail.usage.cache_read_tokens),
                    write: fmtNumber(detail.usage.cache_write_tokens),
                    reasoning: fmtNumber(detail.usage.reasoning_tokens),
                  })
                }}
              </dd>
              <dt class="text-muted-foreground">{{ t("requests.priceVersion") }}</dt>
              <dd class="font-mono text-xs break-all">{{ detail.usage.price_version_id || "-" }}</dd>
            </dl>
            <div v-else class="text-sm text-muted-foreground">{{ t("requests.noUsage") }}</div>
          </section>

          <section class="grid gap-3 rounded-lg border p-4">
            <h3 class="font-medium">{{ t("requests.billingTitle") }}</h3>
            <dl v-if="detail.billing" class="grid gap-x-4 gap-y-2 text-sm sm:grid-cols-[150px_1fr]">
              <dt class="text-muted-foreground">{{ t("common.status") }}</dt>
              <dd>
                <StatusBadge
                  :status="detail.billing.status"
                  :label="enumLabel('status', detail.billing.status)"
                />
              </dd>
              <dt class="text-muted-foreground">{{ t("common.amount") }}</dt>
              <dd class="font-semibold">
                {{ fmtMicros(detail.billing.amount_micros, detail.billing.currency) }}
              </dd>
              <dt class="text-muted-foreground">{{ t("requests.priceVersion") }}</dt>
              <dd class="font-mono text-xs break-all">{{ detail.billing.price_version_id || "-" }}</dd>
              <dt class="text-muted-foreground">{{ t("common.created") }}</dt>
              <dd>{{ fmtTime(detail.billing.created_at) }}</dd>
            </dl>
            <div v-else class="text-sm text-muted-foreground">{{ t("requests.noBilling") }}</div>
          </section>
        </div>

        <Collapsible class="grid gap-2">
          <CollapsibleTrigger as-child>
            <Button
              variant="ghost"
              size="sm"
              class="w-fit gap-1.5 px-0 text-muted-foreground hover:bg-transparent"
            >
              <ChevronDownIcon />
              {{ t("requests.rawJson") }}
            </Button>
          </CollapsibleTrigger>
          <CollapsibleContent>
            <CodeBlock class="mt-2">{{ JSON.stringify(detail, null, 2) }}</CodeBlock>
          </CollapsibleContent>
        </Collapsible>
      </CardContent>
    </Card>
  </div>
</template>
