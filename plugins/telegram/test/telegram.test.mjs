import test from "node:test";
import assert from "node:assert/strict";
import {
  SESSION_PREFIX,
  META_PREFIX,
  PENDING_PREFIX,
  accountKey,
  floodWaitSeconds,
  selectReply,
  statusState,
  checkinResult
} from "../src/state.js";

test("session KV keys are account-scoped and distinct", () => {
  assert.equal(accountKey(SESSION_PREFIX, "work"), "telegram.session.v1.work");
  assert.equal(accountKey(META_PREFIX, "work"), "telegram.account.v1.work");
  assert.equal(accountKey(PENDING_PREFIX, "work"), "telegram.pending.v1.work");
  assert.notEqual(accountKey(SESSION_PREFIX, "work"), accountKey(SESSION_PREFIX, "home"));
});

test("status state machine has explicit authorized and logged-out states", () => {
  assert.equal(statusState(true), "authorized");
  assert.equal(statusState(false), "logged_out");
});

test("FloodWait is surfaced without a retry", () => {
  assert.equal(floodWaitSeconds({ errorMessage: "FLOOD_WAIT_17" }), 17);
  assert.equal(floodWaitSeconds({ message: "FLOOD_PREMIUM_WAIT_8" }), 8);
  assert.equal(floodWaitSeconds({ errorMessage: "AUTH_KEY_UNREGISTERED" }), null);
});

test("recorded check-in reply selects a text response and exact inline button", () => {
  const replay = [
    { id: 40, message: "old" },
    { id: 41, message: "签到成功" },
    { id: 42, message: "选择动作", buttons: [[{ text: "签到", data: "recorded" }]] }
  ];
  assert.equal(selectReply(replay, 40).message, "签到成功");
  assert.equal(selectReply(replay, 41, "签到").id, 42);
  assert.equal(selectReply(replay, 41, "领取"), null);
});

test("recorded check-in failure remains a timeout branch", () => {
  assert.equal(selectReply([{ id: 2, message: "unrelated" }], 2, "签到"), null);
});

test("check-in success always includes replyText and reports the clicked button", () => {
  assert.deepEqual(checkinResult("已签到", "签到"), {
    ok: true,
    replyText: "已签到",
    text: "已签到",
    clickedButton: "签到"
  });
  assert.equal(checkinResult("完成").replyText, "完成");
  assert.equal(Object.hasOwn(checkinResult("完成"), "clickedButton"), false);
});
