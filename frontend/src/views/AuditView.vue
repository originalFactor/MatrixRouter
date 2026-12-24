<script setup lang="ts">
import { onMounted, reactive, ref } from "vue";
import { RefreshCwIcon } from "@lucide/vue";
import { api, fmtTime } from "../api";
import type { AuditEvent, ConfigVersion } from "../types/api";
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

const events = ref<AuditEvent[]>([]);
const filters = reactive({ action: "", limit: 200 });
const loading = ref(false);

const versionQuery = reactive({ entity_type: "", entity_id: "" });
const versions = ref<ConfigVersion[]>([]);
const versionLoading = ref(false);

async function loadAudit(): Promise<void> {
  loading.value = true;
  try {
    const params = new URLSearchParams({ limit: String(filters.limit) });
    if (filters.action.trim()) params.set("action", filters.action.trim());
    const res = await api<{ events?: AuditEvent[] }>(`/api/audit?${params.toString()}`);
    events.value = res.events || [];
  } catch (e: any) {
    toast(e.message, "error");
  } finally {
    loading.value = false;
  }
}

async function loadVersions(): Promise<void> {
  if (!versionQuery.entity_type.trim() || !versionQuery.entity_id.trim()) {
    toast(t("audit.entityRequired"), "error");
    return;
  }
  versionLoading.value = true;
  try {
    const params = new URLSearchParams({
      entity_type: versionQuery.entity_type.trim(),
      entity_id: versionQuery.entity_id.trim(),
    });
    const res = await api<{ versions?: ConfigVersion[] }>(`/api/config-versions?${params.toString()}`);
    versions.value = res.versions || [];
    if (!versions.value.length) toast(t("audit.noVersionsFound"), "info");
  } catch (e: any) {
    toast(e.message, "error");
  } finally {
    versionLoading.value = false;
  }
}

onMounted(loadAudit);
</script>

<template>
  <div class="grid gap-6">
    <Card>
      <CardHeader>
        <CardTitle>{{ t("audit.events") }}</CardTitle>
        <CardDescription>{{ t("audit.eventsSubtitle") }}</CardDescription>
        <CardAction>
          <Button variant="outline" size="sm" :disabled="loading" @click="loadAudit">
            <RefreshCwIcon :class="{ 'animate-spin': loading }" />
            {{ t("common.refresh") }}
          </Button>
        </CardAction>
      </CardHeader>
      <CardContent class="grid gap-4">
        <div class="flex flex-wrap items-end gap-3">
          <div class="grid min-w-52 gap-2">
            <Label for="audit-action">{{ t("audit.actionFilter") }}</Label>
            <Input
              id="audit-action"
              v-model="filters.action"
              :placeholder="t('audit.actionPlaceholder')"
            />
          </div>
          <div class="grid w-28 gap-2">
            <Label for="audit-limit">{{ t("common.limit") }}</Label>
            <Input id="audit-limit" v-model="filters.limit" type="number" min="1" max="500" />
          </div>
          <Button @click="loadAudit">{{ t("common.apply") }}</Button>
        </div>

        <div class="rounded-lg border">
          <Table>
            <TableHeader>
              <TableRow>
                <TableHead>{{ t("common.time") }}</TableHead>
                <TableHead>{{ t("common.actor") }}</TableHead>
                <TableHead>{{ t("common.action") }}</TableHead>
                <TableHead>{{ t("common.object") }}</TableHead>
                <TableHead class="text-right">{{ t("audit.configVersion") }}</TableHead>
                <TableHead>{{ t("common.detail") }}</TableHead>
              </TableRow>
            </TableHeader>
            <TableBody>
              <TableRow v-for="e in events" :key="e.id" class="align-top">
                <TableCell class="align-top">{{ fmtTime(e.created_at) }}</TableCell>
                <TableCell class="align-top text-xs whitespace-normal">
                  {{ enumLabel("role", e.actor_type) }}
                  <span v-if="e.actor_id" class="font-mono">· {{ e.actor_id }}</span>
                </TableCell>
                <TableCell class="align-top font-medium">{{ e.action }}</TableCell>
                <TableCell class="align-top font-mono text-xs whitespace-normal">
                  {{ e.object_type }} · {{ e.object_id }}
                </TableCell>
                <TableCell class="align-top text-right tabular-nums">{{ e.config_version ?? "-" }}</TableCell>
                <TableCell class="min-w-[260px] align-top whitespace-normal">
                  <CodeBlock class="max-h-[120px]">{{ JSON.stringify(e.detail, null, 2) }}</CodeBlock>
                </TableCell>
              </TableRow>
              <TableEmpty v-if="!events.length" :colspan="6">{{ t("audit.noEvents") }}</TableEmpty>
            </TableBody>
          </Table>
        </div>
      </CardContent>
    </Card>

    <Card>
      <CardHeader>
        <CardTitle>{{ t("audit.versionHistory") }}</CardTitle>
        <CardDescription>{{ t("audit.versionSubtitle") }}</CardDescription>
      </CardHeader>
      <CardContent class="grid gap-4">
        <div class="flex flex-wrap items-end gap-3">
          <div class="grid min-w-52 gap-2">
            <Label for="audit-entity-type">{{ t("audit.entityType") }}</Label>
            <Input
              id="audit-entity-type"
              v-model="versionQuery.entity_type"
              placeholder="provider_account"
              list="entity-types"
            />
            <datalist id="entity-types">
              <option value="provider_template"></option>
              <option value="provider_account"></option>
              <option value="routing_policy"></option>
              <option value="price_version"></option>
              <option value="quota_policy"></option>
            </datalist>
          </div>
          <div class="grid min-w-52 gap-2">
            <Label for="audit-entity-id">{{ t("audit.entityId") }}</Label>
            <Input
              id="audit-entity-id"
              v-model="versionQuery.entity_id"
              :placeholder="t('audit.entityIdPlaceholder')"
            />
          </div>
          <Button :disabled="versionLoading" @click="loadVersions">
            {{ t("audit.loadVersions") }}
          </Button>
        </div>

        <div class="rounded-lg border">
          <Table>
            <TableHeader>
              <TableRow>
                <TableHead class="text-right">{{ t("audit.version") }}</TableHead>
                <TableHead>{{ t("common.created") }}</TableHead>
                <TableHead>{{ t("common.actor") }}</TableHead>
                <TableHead>{{ t("common.note") }}</TableHead>
                <TableHead>{{ t("audit.snapshot") }}</TableHead>
              </TableRow>
            </TableHeader>
            <TableBody>
              <TableRow v-for="v in versions" :key="v.id" class="align-top">
                <TableCell class="align-top text-right tabular-nums">{{ v.config_version }}</TableCell>
                <TableCell class="align-top">{{ fmtTime(v.created_at) }}</TableCell>
                <TableCell class="align-top font-mono text-xs">{{ v.actor_id }}</TableCell>
                <TableCell class="align-top whitespace-normal">{{ v.note || "-" }}</TableCell>
                <TableCell class="min-w-[260px] align-top whitespace-normal">
                  <CodeBlock>{{ JSON.stringify(v.snapshot, null, 2) }}</CodeBlock>
                </TableCell>
              </TableRow>
              <TableEmpty v-if="!versions.length" :colspan="5">{{ t("audit.noVersions") }}</TableEmpty>
            </TableBody>
          </Table>
        </div>
      </CardContent>
    </Card>
  </div>
</template>
