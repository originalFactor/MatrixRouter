import { reactive } from "vue";

export interface ConfirmState {
  open: boolean;
  title: string;
  description: string;
  confirmText: string;
  cancelText: string;
  destructive: boolean;
}

export interface ConfirmOptions {
  title?: string;
  description?: string;
  confirmText?: string;
  cancelText?: string;
  destructive?: boolean;
}

export const confirmState = reactive<ConfirmState>({
  open: false,
  title: "",
  description: "",
  confirmText: "",
  cancelText: "",
  destructive: true,
});

let resolver: ((value: boolean) => void) | null = null;

export function confirmDialog(options: ConfirmOptions = {}): Promise<boolean> {
  if (resolver) {
    resolver(false);
    resolver = null;
  }
  const { promise, resolve } = Promise.withResolvers<boolean>();
  resolver = resolve;
  Object.assign(confirmState, {
    open: true,
    title: options.title || "",
    description: options.description || "",
    confirmText: options.confirmText || "",
    cancelText: options.cancelText || "",
    destructive: options.destructive !== false,
  });
  return promise;
}

export function settleConfirm(value: boolean): void {
  confirmState.open = false;
  if (resolver) {
    resolver(value);
    resolver = null;
  }
}
