<script setup lang="ts">
import { onMounted, onUnmounted, ref } from "vue";
import { RefreshCwIcon } from "@lucide/vue";
import { api, fmtTime, uploadPlugin } from "../api";
import type { PluginInfo, PluginTask } from "../types/api";
import { enumLabel, t } from "../i18n";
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

const plugins = ref<PluginInfo[]>([]);
const tasks = ref<PluginTask[]>([]);
const loading = ref(false);
const installing = ref(false);
const fileInput = ref<HTMLInputElement | null>(null);
let timer: ReturnType<typeof setInterval> | null = null;

async function load(): Promise<void> {
  loading.value = true;
  try {
    const [res, taskRes] = await Promise.all([
      api<{ plugins?: PluginInfo[] }>("/api/plugins"),
      api<{ tasks?: PluginTask[] }>("/api/plugin-tasks?limit=100"),
    ]);
    plugins.value = res.plugins || [];
    tasks.value = taskRes.tasks || [];
  } catch (e: any) {
    toast(e.message, "error");
  } finally {
    loading.value = false;
  }
}

async function action(
  p: PluginInfo,
  kind: "reload" | "unload" | "reset-circuit" | "enable" | "disable",
): Promise<void> {
  try {
    await api(`/api/plugins/${encodeURIComponent(p.id)}/${kind}`, { method: "POST" });
    const key =
      kind === "reload"
        ? "plugins.reloaded"
        : kind === "unload"
          ? p.installed
            ? "plugins.removed"
            : "plugins.unloaded"
          : kind === "enable"
            ? "plugins.enabled"
            : kind === "disable"
              ? "plugins.disabled"
              : "plugins.circuitReset";
    toast(t(key), "success");
    await load();
  } catch (e: any) {
    toast(e.message, "error");
  }
}

async function cancelTask(task: PluginTask): Promise<void> {
  try {
    await api(`/api/plugin-tasks/${encodeURIComponent(task.id)}/cancel`, {
      method: "POST",
    });
    toast(t("plugins.taskCancelled"), "success");
    await load();
  } catch (e: any) {
    toast(e.message, "error");
  }
}

async function installSelected(event: Event): Promise<void> {
  const input = event.target as HTMLInputElement;
  const file = input.files?.[0];
  input.value = "";
  if (!file) return;
  installing.value = true;
  try {
    await uploadPlugin(file);
    toast(t("plugins.installed"), "success");
    await load();
  } catch (e: any) {
    toast(e.message, "error");
  } finally {
    installing.value = false;
  }
}

onMounted(() => {
  load();
  timer = setInterval(load, 5000);
});
onUnmounted(() => {
  if (timer) clearInterval(timer);
});
</script>

<template>
  <div class="grid gap-6">
    <Card>
      <CardHeader>
        <CardTitle>{{ t("plugins.title") }}</CardTitle>
        <CardDescription>{{ t("plugins.subtitle") }}</CardDescription>
        <CardAction>
          <input ref="fileInput" type="file" class="hidden" accept=".zip,.dll,.so,.dylib" @change="installSelected" />
          <Button variant="outline" size="sm" :disabled="installing" @click="fileInput?.click()">
            {{ installing ? t("plugins.installing") : t("plugins.install") }}
          </Button>
          <Button variant="outline" size="sm" :disabled="loading" @click="load">
            <RefreshCwIcon :class="{ 'animate-spin': loading }" />
            {{ t("common.refresh") }}
          </Button>
        </CardAction>
      </CardHeader>
      <CardContent>
        <div class="rounded-lg border">
          <Table>
            <TableHeader>
              <TableRow>
                <TableHead>{{ t("plugins.plugin") }}</TableHead>
                <TableHead>{{ t("plugins.kind") }}</TableHead>
                <TableHead>{{ t("common.status") }}</TableHead>
                <TableHead>{{ t("plugins.failPolicy") }}</TableHead>
                <TableHead>{{ t("plugins.hooks") }}</TableHead>
                <TableHead>{{ t("plugins.requestedCaps") }}</TableHead>
                <TableHead>{{ t("plugins.grantedCaps") }}</TableHead>
                <TableHead>{{ t("plugins.circuit") }}</TableHead>
                <TableHead class="text-right">{{ t("plugins.hookCalls") }}</TableHead>
                <TableHead class="text-right">{{ t("plugins.errors") }}</TableHead>
                <TableHead class="text-right">{{ t("plugins.slow") }}</TableHead>
                <TableHead>{{ t("plugins.actions") }}</TableHead>
              </TableRow>
            </TableHeader>
            <TableBody>
              <TableRow v-for="p in plugins" :key="p.id" class="align-top">
                <TableCell class="min-w-[220px] align-top whitespace-normal">
                  <div class="font-medium">{{ p.display_name || p.id }}</div>
                  <div class="font-mono text-xs text-muted-foreground">{{ p.id }} v{{ p.version }}</div>
                  <div class="font-mono text-xs break-all text-muted-foreground">{{ p.path }}</div>
                </TableCell>
                <TableCell class="align-top">{{ p.kind }}</TableCell>
                <TableCell class="align-top">
                  <StatusBadge
                    :tone="p.status === 'loaded' ? 'success' : 'destructive'"
                    :label="enumLabel('status', p.status)"
                  />
                </TableCell>
                <TableCell class="align-top">{{ enumLabel("failPolicy", p.fail_policy) }}</TableCell>
                <TableCell class="align-top font-mono text-xs whitespace-normal">
                  {{ (p.hooks_registered || []).join(", ") || "-" }}
                </TableCell>
                <TableCell class="align-top font-mono text-xs whitespace-normal">
                  {{ (p.requested_capabilities || []).join(", ") || "-" }}
                </TableCell>
                <TableCell class="align-top font-mono text-xs whitespace-normal">
                  {{ (p.granted_capabilities || []).join(", ") || "-" }}
                </TableCell>
                <TableCell class="align-top text-xs whitespace-normal">
                  <span v-if="p.circuit?.open" class="text-destructive">{{ p.circuit.reason || "open" }}</span>
                  <span v-else class="text-muted-foreground">closed</span>
                </TableCell>
                <TableCell class="align-top text-right tabular-nums">{{ p.hook_calls }}</TableCell>
                <TableCell class="align-top text-right tabular-nums">{{ p.hook_errors }}</TableCell>
                <TableCell class="align-top text-right tabular-nums">{{ p.slow_calls }}</TableCell>
                <TableCell class="align-top">
                  <div class="flex flex-wrap gap-1">
                    <Button
                      v-if="p.kind === 'quickjs'"
                      variant="outline"
                      size="sm"
                      @click="action(p, 'reload')"
                    >
                      {{ t("plugins.reload") }}
                    </Button>
                    <Button
                      variant="outline"
                      size="sm"
                      @click="action(p, p.enabled === false ? 'enable' : 'disable')"
                    >
                      {{ t(p.enabled === false ? "plugins.enable" : "plugins.disable") }}
                    </Button>
                    <Button v-if="p.installed" variant="outline" size="sm" @click="action(p, 'unload')">
                      {{ t("plugins.remove") }}
                    </Button>
                    <Button v-else variant="outline" size="sm" @click="action(p, 'unload')">
                      {{ t("plugins.unload") }}
                    </Button>
                    <Button variant="outline" size="sm" @click="action(p, 'reset-circuit')">
                      {{ t("plugins.resetCircuit") }}
                    </Button>
                  </div>
                </TableCell>
              </TableRow>
              <TableEmpty v-if="!plugins.length" :colspan="12">{{ t("plugins.empty") }}</TableEmpty>
            </TableBody>
          </Table>
        </div>
      </CardContent>
    </Card>

    <Card>
      <CardHeader>
        <CardTitle>{{ t("plugins.tasks") }}</CardTitle>
        <CardDescription>{{ t("plugins.tasksSubtitle") }}</CardDescription>
      </CardHeader>
      <CardContent>
        <div class="rounded-lg border">
          <Table>
            <TableHeader>
              <TableRow>
                <TableHead>{{ t("plugins.task") }}</TableHead>
                <TableHead>{{ t("plugins.taskType") }}</TableHead>
                <TableHead>{{ t("plugins.taskStatus") }}</TableHead>
                <TableHead>{{ t("plugins.taskAttempts") }}</TableHead>
                <TableHead>{{ t("plugins.taskLastError") }}</TableHead>
                <TableHead>{{ t("plugins.taskScheduled") }}</TableHead>
                <TableHead>{{ t("plugins.taskCompleted") }}</TableHead>
                <TableHead></TableHead>
              </TableRow>
            </TableHeader>
            <TableBody>
              <TableRow v-for="task in tasks" :key="task.id" class="align-top">
                <TableCell class="font-mono text-xs">{{ task.id.slice(0, 8) }}</TableCell>
                <TableCell>{{ enumLabel("taskType", task.task_type) }}</TableCell>
                <TableCell>{{ task.status }}</TableCell>
                <TableCell class="tabular-nums">{{ task.attempts }} / {{ task.max_attempts }}</TableCell>
                <TableCell class="max-w-[240px] text-xs whitespace-normal">
                  {{ task.last_error || "-" }}
                </TableCell>
                <TableCell>{{ task.scheduled_at ? fmtTime(task.scheduled_at) : "-" }}</TableCell>
                <TableCell>{{ task.completed_at ? fmtTime(task.completed_at) : "-" }}</TableCell>
                <TableCell>
                  <Button
                    v-if="task.status === 'pending' || task.status === 'running'"
                    variant="outline"
                    size="sm"
                    @click="cancelTask(task)"
                  >
                    {{ t("plugins.taskCancel") }}
                  </Button>
                </TableCell>
              </TableRow>
              <TableEmpty v-if="!tasks.length" :colspan="8">{{ t("plugins.taskNoTasks") }}</TableEmpty>
            </TableBody>
          </Table>
        </div>
      </CardContent>
    </Card>

    <Card>
      <CardHeader>
        <CardTitle>{{ t("plugins.details") }}</CardTitle>
        <CardDescription>{{ t("plugins.detailsSubtitle") }}</CardDescription>
      </CardHeader>
      <CardContent>
        <CodeBlock class="max-h-[420px]">{{ JSON.stringify(plugins, null, 2) }}</CodeBlock>
      </CardContent>
    </Card>
  </div>
</template>
