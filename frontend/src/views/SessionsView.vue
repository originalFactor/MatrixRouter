<script setup lang="ts">
import { onMounted, reactive, ref } from "vue";
import { Loader2Icon, RefreshCwIcon } from "@lucide/vue";
import { api, fmtTime, protocolLabel } from "../api";
import type { SessionDetail, SessionRecord } from "../types/api";
import { enumLabel, t, yesNo } from "../i18n";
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

const sessions = ref<SessionRecord[]>([]);
const filters = reactive({ user_id: "", limit: 100 });
const selected = ref("");
const detail = ref<SessionDetail | null>(null);
const loading = ref(false);
const compacting = ref(false);

async function load(): Promise<void> {
  loading.value = true;
  try {
    const params = new URLSearchParams({ limit: String(filters.limit) });
    if (filters.user_id.trim()) params.set("user_id", filters.user_id.trim());
    const res = await api<{ sessions?: SessionRecord[] }>(`/api/sessions?${params.toString()}`);
    sessions.value = res.sessions || [];
  } catch (e: any) {
    toast(e.message, "error");
  } finally {
    loading.value = false;
  }
}

async function open(id: string): Promise<void> {
  selected.value = id;
  try {
    detail.value = await api<SessionDetail>(`/api/sessions/${id}`);
  } catch (e: any) {
    toast(e.message, "error");
  }
}

async function compactNow(): Promise<void> {
  if (!detail.value || compacting.value) return;
  const id = detail.value.session.id;
  compacting.value = true;
  try {
    const res = await api<{
      ok: boolean;
      level?: string;
      before_items?: number;
      after_items?: number;
      warning?: string;
      error_message?: string;
    }>(`/api/sessions/${id}/compact`, { method: "POST" });
    if (res.ok) {
      toast(
        t("sessions.compactDone", {
          level: res.level || "-",
          before: res.before_items ?? "-",
          after: res.after_items ?? "-",
        }),
        "success",
      );
    } else {
      toast(
        t("sessions.compactFailed", { message: res.error_message || res.warning || "-" }),
        "error",
      );
    }
    await open(id);
    await load();
  } catch (e: any) {
    toast(t("sessions.compactFailed", { message: e.message }), "error");
  } finally {
    compacting.value = false;
  }
}

async function remove(s: { id: string }): Promise<void> {
  const ok = await confirmDialog({
    title: t("sessions.deleteConfirm", { id: s.id.slice(0, 8) }),
    confirmText: t("common.delete"),
  });
  if (!ok) return;
  try {
    await api(`/api/sessions/${s.id}`, { method: "DELETE" });
    toast(t("sessions.deleted"), "success");
    if (selected.value === s.id) {
      selected.value = "";
      detail.value = null;
    }
    await load();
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
        <CardTitle>{{ t("sessions.title") }}</CardTitle>
        <CardDescription>{{ t("sessions.subtitle") }}</CardDescription>
        <CardAction>
          <Button variant="outline" size="sm" :disabled="loading" @click="load">
            <RefreshCwIcon :class="{ 'animate-spin': loading }" />
            {{ t("common.refresh") }}
          </Button>
        </CardAction>
      </CardHeader>
      <CardContent class="grid gap-4">
        <div class="flex flex-wrap items-end gap-3">
          <div class="grid min-w-52 gap-2">
            <Label for="sess-user">{{ t("common.userId") }}</Label>
            <Input id="sess-user" v-model="filters.user_id" :placeholder="t('common.optional')" />
          </div>
          <div class="grid w-28 gap-2">
            <Label for="sess-limit">{{ t("common.limit") }}</Label>
            <Input id="sess-limit" v-model="filters.limit" type="number" min="1" max="500" />
          </div>
          <Button @click="load">{{ t("requests.applyFilters") }}</Button>
        </div>

        <div class="rounded-lg border">
          <Table>
            <TableHeader>
              <TableRow>
                <TableHead>{{ t("common.updated") }}</TableHead>
                <TableHead>{{ t("sessions.session") }}</TableHead>
                <TableHead>{{ t("common.user") }}</TableHead>
                <TableHead>{{ t("common.protocol") }}</TableHead>
                <TableHead>{{ t("common.model") }}</TableHead>
                <TableHead>{{ t("common.title") }}</TableHead>
                <TableHead>{{ t("common.status") }}</TableHead>
                <TableHead>{{ t("common.expires") }}</TableHead>
                <TableHead class="text-right"></TableHead>
              </TableRow>
            </TableHeader>
            <TableBody>
              <TableRow
                v-for="s in sessions"
                :key="s.id"
                class="cursor-pointer"
                :class="selected === s.id ? 'bg-muted/70' : ''"
                @click="open(s.id)"
              >
                <TableCell>{{ fmtTime(s.updated_at) }}</TableCell>
                <TableCell class="font-mono text-xs">{{ s.id.slice(0, 8) }}…</TableCell>
                <TableCell>{{ s.username || s.user_id.slice(0, 8) + "…" }}</TableCell>
                <TableCell>{{ protocolLabel(s.protocol) }}</TableCell>
                <TableCell>{{ s.model }}</TableCell>
                <TableCell>{{ s.title || "-" }}</TableCell>
                <TableCell>
                  <StatusBadge :status="s.status" :label="enumLabel('status', s.status)" />
                </TableCell>
                <TableCell>{{ fmtTime(s.expires_at) }}</TableCell>
                <TableCell class="text-right">
                  <Button variant="destructive" size="sm" @click.stop="remove(s)">
                    {{ t("common.delete") }}
                  </Button>
                </TableCell>
              </TableRow>
              <TableEmpty v-if="!sessions.length" :colspan="9">
                {{ t("sessions.noSessions") }}
              </TableEmpty>
            </TableBody>
          </Table>
        </div>
      </CardContent>
    </Card>

    <Card v-if="detail">
      <CardHeader>
        <CardTitle>{{ t("sessions.messagesTitle") }}</CardTitle>
        <CardDescription class="font-mono text-xs">{{ detail.session.id }}</CardDescription>
        <CardAction>
          <div class="flex flex-wrap items-center gap-2">
            <Button variant="outline" size="sm" :disabled="compacting" @click="compactNow">
              <Loader2Icon v-if="compacting" class="animate-spin" />
              {{ compacting ? t("sessions.compacting") : t("sessions.compactNow") }}
            </Button>
            <Button variant="destructive" size="sm" @click="remove(detail.session)">
              {{ t("sessions.deleteSession") }}
            </Button>
          </div>
        </CardAction>
      </CardHeader>
      <CardContent class="grid gap-4">
        <dl class="grid gap-x-4 gap-y-2 text-sm sm:grid-cols-[160px_1fr]">
          <dt class="text-muted-foreground">{{ t("common.user") }}</dt>
          <dd class="font-mono text-xs break-all">{{ detail.session.user_id }}</dd>
          <dt class="text-muted-foreground">{{ t("sessions.protocolModel") }}</dt>
          <dd>{{ protocolLabel(detail.session.protocol) }} · {{ detail.session.model }}</dd>
          <dt class="text-muted-foreground">{{ t("common.title") }}</dt>
          <dd>{{ detail.session.title || "-" }}</dd>
          <dt class="text-muted-foreground">{{ t("sessions.createdUpdated") }}</dt>
          <dd>{{ fmtTime(detail.session.created_at) }} → {{ fmtTime(detail.session.updated_at) }}</dd>
          <dt class="text-muted-foreground">{{ t("common.expires") }}</dt>
          <dd>{{ fmtTime(detail.session.expires_at) }}</dd>
          <template v-if="detail.compaction_cache">
            <dt class="text-muted-foreground">{{ t("sessions.compactionCache") }}</dt>
            <dd class="font-mono text-xs break-all">
              {{ detail.compaction_cache.level }} · {{ detail.compaction_cache.replaced_count }}
              items · {{ detail.compaction_cache.prefix_hash.slice(0, 16) }} ·
              {{ t("sessions.cacheExpires") }} {{ fmtTime(detail.compaction_cache.expires_at) }}
            </dd>
          </template>
        </dl>

        <div class="rounded-lg border">
          <Table>
            <TableHeader>
              <TableRow>
                <TableHead class="text-right">{{ t("sessions.seq") }}</TableHead>
                <TableHead>{{ t("sessions.role") }}</TableHead>
                <TableHead>{{ t("sessions.source") }}</TableHead>
                <TableHead>{{ t("sessions.active") }}</TableHead>
                <TableHead>{{ t("sessions.content") }}</TableHead>
                <TableHead>{{ t("common.created") }}</TableHead>
              </TableRow>
            </TableHeader>
            <TableBody>
              <TableRow v-for="m in detail.messages || []" :key="m.id" class="align-top">
                <TableCell class="text-right align-top tabular-nums">{{ m.seq }}</TableCell>
                <TableCell class="align-top">{{ m.role }}</TableCell>
                <TableCell class="align-top">{{ m.source }}</TableCell>
                <TableCell class="align-top">
                  {{ m.active ? yesNo(true) : t("sessions.compacted") }}
                </TableCell>
                <TableCell class="min-w-[260px] align-top whitespace-normal">
                  <CodeBlock class="max-h-[200px]">{{ JSON.stringify(m.content, null, 2) }}</CodeBlock>
                </TableCell>
                <TableCell class="align-top">{{ fmtTime(m.created_at) }}</TableCell>
              </TableRow>
              <TableEmpty v-if="!(detail.messages || []).length" :colspan="6">
                {{ t("sessions.noMessages") }}
              </TableEmpty>
            </TableBody>
          </Table>
        </div>
      </CardContent>
    </Card>
  </div>
</template>
