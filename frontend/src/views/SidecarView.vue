<script setup>
import { onMounted, onUnmounted, reactive, ref } from "vue";
import { RefreshCwIcon } from "@lucide/vue";
import { api, fmtTime } from "../api.js";
import { enumLabel, t } from "../i18n.js";
import { toast } from "../store.js";
import { confirmDialog } from "../lib/confirm.js";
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
import StatCard from "../components/StatCard.vue";
import StatusBadge from "../components/StatusBadge.vue";

const tasks = ref([]);
const state = ref(null);
const enabled = ref(false);
const filters = reactive({ status: "all", limit: 200 });
const loading = ref(false);
let timer = null;

async function load() {
  loading.value = true;
  try {
    const params = new URLSearchParams({ limit: String(filters.limit) });
    if (filters.status && filters.status !== "all") params.set("status", filters.status);
    const res = await api(`/admin/api/sidecar/tasks?${params.toString()}`);
    tasks.value = res.tasks || [];
    state.value = res.state || null;
    enabled.value = Boolean(res.enabled);
  } catch (e) {
    toast(e.message, "error");
  } finally {
    loading.value = false;
  }
}

async function cancel(task) {
  const ok = await confirmDialog({
    title: t("sidecar.cancelConfirm", { id: task.id.slice(0, 8) }),
    confirmText: t("common.confirm"),
  });
  if (!ok) return;
  try {
    await api(`/admin/api/sidecar/tasks/${task.id}/cancel`, { method: "POST", body: {} });
    toast(t("sidecar.taskCancelled"), "success");
    await load();
  } catch (e) {
    toast(e.message, "error");
  }
}

onMounted(() => {
  load();
  timer = window.setInterval(load, 5000);
});
onUnmounted(() => {
  if (timer) window.clearInterval(timer);
});
</script>

<template>
  <div class="grid gap-6">
    <div class="grid grid-cols-[repeat(auto-fit,minmax(200px,1fr))] gap-4">
      <StatCard
        :label="t('sidecar.api')"
        :value="enabled ? t('sidecar.enabled') : t('sidecar.disabled')"
        :hint="t('sidecar.loopbackHint')"
      />
      <StatCard :label="t('sidecar.heartbeat')">
        <template #value>
          <StatusBadge
            :tone="state?.stale ? 'destructive' : 'success'"
            :label="state?.stale ? t('sidecar.stale') : t('sidecar.healthy')"
          />
        </template>
        <template #hint>
          {{ state?.last_heartbeat_at ? fmtTime(state.last_heartbeat_at) : t("sidecar.noHeartbeat") }}
        </template>
      </StatCard>
      <StatCard
        :label="t('sidecar.queuedTasks')"
        :value="state?.queued_tasks ?? 0"
        :hint="t('sidecar.heartbeatHint')"
      />
      <StatCard
        :label="t('sidecar.lastClaim')"
        :value="state?.last_claim_at ? fmtTime(state.last_claim_at) : '-'"
        :hint="t('sidecar.version', { version: state?.version || '-' })"
        value-class="text-base sm:text-lg"
      />
    </div>

    <Card>
      <CardHeader>
        <CardTitle>{{ t("sidecar.tasks") }}</CardTitle>
        <CardDescription>{{ t("sidecar.tasksSubtitle") }}</CardDescription>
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
            <Label for="sidecar-status">{{ t("common.status") }}</Label>
            <Select v-model="filters.status">
              <SelectTrigger id="sidecar-status" class="w-40">
                <SelectValue />
              </SelectTrigger>
              <SelectContent>
                <SelectItem value="all">{{ t("common.all") }}</SelectItem>
                <SelectItem value="pending">{{ enumLabel("status", "pending") }}</SelectItem>
                <SelectItem value="leased">{{ enumLabel("status", "leased") }}</SelectItem>
                <SelectItem value="completed">{{ enumLabel("status", "completed") }}</SelectItem>
                <SelectItem value="failed">{{ enumLabel("status", "failed") }}</SelectItem>
                <SelectItem value="cancelled">{{ enumLabel("status", "cancelled") }}</SelectItem>
              </SelectContent>
            </Select>
          </div>
          <div class="grid w-28 gap-2">
            <Label for="sidecar-limit">{{ t("common.limit") }}</Label>
            <Input id="sidecar-limit" v-model="filters.limit" type="number" min="1" max="500" />
          </div>
          <Button @click="load">{{ t("common.apply") }}</Button>
        </div>

        <div class="rounded-lg border">
          <Table>
            <TableHeader>
              <TableRow>
                <TableHead>{{ t("sidecar.task") }}</TableHead>
                <TableHead>{{ t("sidecar.type") }}</TableHead>
                <TableHead>{{ t("common.status") }}</TableHead>
                <TableHead>{{ t("sidecar.account") }}</TableHead>
                <TableHead class="text-right">{{ t("sidecar.attempts") }}</TableHead>
                <TableHead>{{ t("sidecar.lastError") }}</TableHead>
                <TableHead>{{ t("sidecar.scheduled") }}</TableHead>
                <TableHead>{{ t("common.updated") }}</TableHead>
                <TableHead>{{ t("sidecar.completed") }}</TableHead>
                <TableHead class="text-right"></TableHead>
              </TableRow>
            </TableHeader>
            <TableBody>
              <TableRow v-for="task in tasks" :key="task.id">
                <TableCell class="font-mono text-xs">{{ task.id.slice(0, 8) }}…</TableCell>
                <TableCell>{{ enumLabel("taskType", task.task_type) }}</TableCell>
                <TableCell>
                  <StatusBadge :status="task.status" :label="enumLabel('status', task.status)" />
                </TableCell>
                <TableCell class="font-mono text-xs">{{ task.account_id.slice(0, 8) }}…</TableCell>
                <TableCell class="text-right tabular-nums">
                  {{ task.attempts }} / {{ task.max_attempts }}
                </TableCell>
                <TableCell class="max-w-[240px] truncate text-xs" :title="task.last_error || ''">
                  {{ task.last_error || "-" }}
                </TableCell>
                <TableCell>{{ fmtTime(task.scheduled_at) }}</TableCell>
                <TableCell>{{ fmtTime(task.updated_at) }}</TableCell>
                <TableCell>{{ task.completed_at ? fmtTime(task.completed_at) : "-" }}</TableCell>
                <TableCell class="text-right">
                  <Button
                    v-if="['pending', 'leased'].includes(task.status)"
                    variant="destructive"
                    size="sm"
                    @click="cancel(task)"
                  >
                    {{ t("common.cancel") }}
                  </Button>
                </TableCell>
              </TableRow>
              <TableEmpty v-if="!tasks.length" :colspan="10">{{ t("sidecar.noTasks") }}</TableEmpty>
            </TableBody>
          </Table>
        </div>
      </CardContent>
    </Card>
  </div>
</template>
