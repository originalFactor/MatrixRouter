<script setup lang="ts">
import {
  AlertDialog,
  AlertDialogContent,
  AlertDialogDescription,
  AlertDialogFooter,
  AlertDialogHeader,
  AlertDialogTitle,
} from "@/components/ui/alert-dialog";
import { Button } from "@/components/ui/button";
import { confirmState, settleConfirm } from "@/lib/confirm";
import { t } from "@/i18n";

function onOpenChange(open: boolean): void {
  if (!open) settleConfirm(false);
}
</script>

<template>
  <AlertDialog :open="confirmState.open" @update:open="onOpenChange">
    <AlertDialogContent>
      <AlertDialogHeader>
        <AlertDialogTitle>{{ confirmState.title }}</AlertDialogTitle>
        <AlertDialogDescription :class="confirmState.description ? '' : 'sr-only'">
          {{ confirmState.description || confirmState.title }}
        </AlertDialogDescription>
      </AlertDialogHeader>
      <AlertDialogFooter>
        <Button variant="outline" @click="settleConfirm(false)">
          {{ confirmState.cancelText || t("common.cancel") }}
        </Button>
        <Button
          :variant="confirmState.destructive ? 'destructive' : 'default'"
          @click="settleConfirm(true)"
        >
          {{ confirmState.confirmText || t("common.confirm") }}
        </Button>
      </AlertDialogFooter>
    </AlertDialogContent>
  </AlertDialog>
</template>
