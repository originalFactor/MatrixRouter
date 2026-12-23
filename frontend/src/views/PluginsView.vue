<script setup>
import { onMounted, ref } from "vue";
import { RefreshCwIcon } from "@lucide/vue";
import { api, fmtTime } from "../api.js";
import { enumLabel, t } from "../i18n.js";
import { toast } from "../store.js";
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

const plugins = ref([]);
const loading = ref(false);

async function load() {
  loading.value = true;
  try {
    const res = await api("/admin/api/plugins");
    plugins.value = res.plugins || [];
  } catch (e) {
    toast(e.message, "error");
  } finally {
    loading.value = false;
  }
}

onMounted(load);
</script>

<template>
  <div class="grid gap-6">
    <Card>
      <CardHeader>
        <CardTitle>{{ t("plugins.title") }}</CardTitle>
        <CardDescription>{{ t("plugins.subtitle") }}</CardDescription>
        <CardAction>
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
                <TableHead>{{ t("common.status") }}</TableHead>
                <TableHead>{{ t("plugins.failPolicy") }}</TableHead>
                <TableHead>{{ t("plugins.requestedCaps") }}</TableHead>
                <TableHead>{{ t("plugins.grantedCaps") }}</TableHead>
                <TableHead class="text-right">{{ t("plugins.hookCalls") }}</TableHead>
                <TableHead class="text-right">{{ t("plugins.errors") }}</TableHead>
                <TableHead class="text-right">{{ t("plugins.slow") }}</TableHead>
                <TableHead class="text-right">{{ t("plugins.active") }}</TableHead>
                <TableHead>{{ t("plugins.loadedAt") }}</TableHead>
                <TableHead>{{ t("common.error") }}</TableHead>
              </TableRow>
            </TableHeader>
            <TableBody>
              <TableRow v-for="p in plugins" :key="p.id" class="align-top">
                <TableCell class="min-w-[220px] align-top whitespace-normal">
                  <div class="font-medium">{{ p.display_name || p.id }}</div>
                  <div class="font-mono text-xs text-muted-foreground">{{ p.id }} v{{ p.version }}</div>
                  <div class="font-mono text-xs break-all text-muted-foreground">{{ p.path }}</div>
                </TableCell>
                <TableCell class="align-top">
                  <StatusBadge
                    :tone="p.status === 'loaded' ? 'success' : 'destructive'"
                    :label="enumLabel('status', p.status)"
                  />
                </TableCell>
                <TableCell class="align-top">{{ enumLabel("failPolicy", p.fail_policy) }}</TableCell>
                <TableCell class="align-top font-mono text-xs whitespace-normal">
                  {{ (p.requested_capabilities || []).join(", ") || "-" }}
                </TableCell>
                <TableCell class="align-top font-mono text-xs whitespace-normal">
                  {{ (p.granted_capabilities || []).join(", ") || "-" }}
                </TableCell>
                <TableCell class="align-top text-right tabular-nums">{{ p.hook_calls }}</TableCell>
                <TableCell class="align-top text-right tabular-nums">{{ p.hook_errors }}</TableCell>
                <TableCell class="align-top text-right tabular-nums">{{ p.slow_calls }}</TableCell>
                <TableCell class="align-top text-right tabular-nums">{{ p.active_calls }}</TableCell>
                <TableCell class="align-top">{{ p.loaded_at ? fmtTime(p.loaded_at) : "-" }}</TableCell>
                <TableCell class="max-w-[240px] align-top text-xs whitespace-normal">
                  {{ p.error || "-" }}
                </TableCell>
              </TableRow>
              <TableEmpty v-if="!plugins.length" :colspan="11">{{ t("plugins.empty") }}</TableEmpty>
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
