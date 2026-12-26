export const SESSION_PREFIX = "telegram.session.v1.";
export const META_PREFIX = "telegram.account.v1.";
export const PENDING_PREFIX = "telegram.pending.v1.";

export function accountKey(prefix, account) {
  return prefix + account;
}

export function floodWaitSeconds(error) {
  const text = String(error?.errorMessage || error?.message || "");
  const match = text.match(/FLOOD(?:_PREMIUM)?_WAIT_(\d+)/i);
  const rawSeconds = error?.seconds ?? match?.[1];
  if (rawSeconds === undefined || rawSeconds === null || rawSeconds === "") return null;
  const seconds = Number(rawSeconds);
  return Number.isSafeInteger(seconds) && seconds >= 0 ? seconds : null;
}

export function selectReply(messages, afterId, buttonText) {
  for (const message of messages || []) {
    const id = Number(message?.id);
    if (!Number.isSafeInteger(id) || id <= afterId) continue;
    if (buttonText === undefined) return message;
    const buttons = (message?.buttons || []).flat ? message.buttons.flat() : [];
    if (buttons.some((button) => String(button?.text || "") === buttonText)) return message;
  }
  return null;
}

export function statusState(authorized) {
  return authorized ? "authorized" : "logged_out";
}

export function checkinResult(replyText, clickedButton) {
  return {
    ok: true,
    replyText,
    text: replyText,
    ...(clickedButton === undefined ? {} : { clickedButton })
  };
}
