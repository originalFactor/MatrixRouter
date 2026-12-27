import { fetch, registerTaskForm } from "matrixrouter";

registerTaskForm("checkin", [
  { name: "authorization", label: "Authorization", required: true },
]);
registerTaskForm("balance", [
  { name: "authorization", label: "Authorization", required: true },
]);

function requestFor(task) {
  if (task && task.request && typeof task.request === "object") return task.request;
  return {};
}

export async function onPluginTask(task) {
  const request = requestFor(task);
  const url = typeof request.url === "string" ? request.url : "";
  if (!url) return { ok: false, retryable: false, error: "missing task URL" };

  const options = {};
  if (typeof request.method === "string") options.method = request.method;
  if (request.headers && typeof request.headers === "object") options.headers = request.headers;
  if (request.body !== undefined) options.body = request.body;

  try {
    const response = await fetch(url, options);
    const result = { checked_in: response.ok };
    return {
      ok: response.ok,
      retryable: !response.ok && response.status >= 500,
      httpStatus: response.status,
      result,
      error: response.ok ? "" : `HTTP ${response.status}`,
    };
  } catch (error) {
    return {
      ok: false,
      retryable: true,
      error: String(error),
    };
  }
}
