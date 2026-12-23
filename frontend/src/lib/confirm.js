import { reactive } from "vue";

export const confirmState = reactive({
  open: false,
  title: "",
  description: "",
  confirmText: "",
  cancelText: "",
  destructive: true,
});

let resolver = null;

export function confirmDialog(options = {}) {
  if (resolver) {
    resolver(false);
    resolver = null;
  }
  return new Promise((resolve) => {
    resolver = resolve;
    Object.assign(confirmState, {
      open: true,
      title: options.title || "",
      description: options.description || "",
      confirmText: options.confirmText || "",
      cancelText: options.cancelText || "",
      destructive: options.destructive !== false,
    });
  });
}

export function settleConfirm(value) {
  confirmState.open = false;
  if (resolver) {
    resolver(value);
    resolver = null;
  }
}
