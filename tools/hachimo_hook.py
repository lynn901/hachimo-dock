#!/usr/bin/env python3
"""Fail-open lifecycle hook forwarder for AGY and WorkBuddy -> HachimoDock.

Reads hook JSON from stdin, pushes a short status update to the local
HachimoDock HTTP bridge (http://127.0.0.1:18484/agent) with a sub-second
timeout, and always emits valid hook JSON on stdout with exit code 0.
"""

from __future__ import annotations

import json
import os
import sys
import urllib.request
from typing import Any

BRIDGE_URL = os.environ.get("HACHIMO_BRIDGE_URL", "http://127.0.0.1:18484/agent")
REQUEST_TIMEOUT_SEC = 0.35


def read_stdin_json() -> dict[str, Any]:
    try:
        raw = sys.stdin.read()
        if not raw.strip():
            return {}
        data = json.loads(raw)
        return data if isinstance(data, dict) else {}
    except Exception:
        return {}


def extract_tool_name(payload: dict[str, Any]) -> str:
    tc = payload.get("toolCall")
    if isinstance(tc, dict) and isinstance(tc.get("name"), str) and tc["name"]:
        return tc["name"][:24]
    for key in ("tool_name", "toolName", "tool"):
        val = payload.get(key)
        if isinstance(val, str) and val:
            return val[:24]
    return "tool"


def map_event(agent: str, event: str, payload: dict[str, Any]) -> dict[str, Any] | None:
    ev = event.strip()
    if agent == "agy":
        slot, name = 0, "AGY"
        if ev == "SessionStart":
            return {"slot": slot, "name": name, "state": "idle", "bubble": "AGY 新会话已就绪", "active": True}
        if ev == "PreInvocation":
            return {"slot": slot, "name": name, "state": "thinking", "bubble": "AGY 正在思考回复…", "active": True}
        if ev == "PostToolUse":
            tool = extract_tool_name(payload)
            err = payload.get("error")
            if isinstance(err, str) and err.strip():
                return {"slot": slot, "name": name, "state": "error", "bubble": f"AGY 工具异常: {tool}", "active": True}
            return {"slot": slot, "name": name, "state": "working", "bubble": f"AGY 正在执行: {tool}", "active": True}
        if ev == "Stop":
            reason = str(payload.get("terminationReason") or "")
            err = payload.get("error")
            if reason == "ERROR" or (isinstance(err, str) and err.strip()):
                return {"slot": slot, "name": name, "state": "error", "bubble": "AGY 本轮执行出现异常", "active": True}
            if reason == "USER_CANCELED":
                return {"slot": slot, "name": name, "state": "idle", "bubble": "AGY 已取消，待命中", "active": True}
            return {"slot": slot, "name": name, "state": "done", "bubble": "AGY 本轮任务已完成！", "active": True}
        return None

    if agent == "workbuddy":
        slot, name = 1, "WorkBuddy"
        if ev == "SessionStart":
            return {"slot": slot, "name": name, "state": "idle", "bubble": "WorkBuddy 会话已就绪", "active": True}
        if ev == "UserPromptSubmit":
            return {"slot": slot, "name": name, "state": "thinking", "bubble": "WorkBuddy 正在思考回复…", "active": True}
        if ev == "PreToolUse":
            tool = extract_tool_name(payload)
            return {"slot": slot, "name": name, "state": "working", "bubble": f"WorkBuddy 正在调用: {tool}", "active": True}
        if ev == "PostToolUse":
            return {"slot": slot, "name": name, "state": "working", "bubble": "WorkBuddy 正在处理结果…", "active": True}
        if ev == "Stop":
            return {"slot": slot, "name": name, "state": "done", "bubble": "WorkBuddy 本轮任务已完成！", "active": True}
        return None

    return None


def post_nonblocking(update: dict[str, Any]) -> None:
    try:
        body = json.dumps(update, ensure_ascii=False).encode("utf-8")
        req = urllib.request.Request(
            BRIDGE_URL,
            data=body,
            headers={"Content-Type": "application/json"},
            method="POST",
        )
        with urllib.request.urlopen(req, timeout=REQUEST_TIMEOUT_SEC) as resp:
            resp.read(64)
    except Exception:
        pass


def main() -> int:
    agent = sys.argv[1].lower() if len(sys.argv) > 1 else ""
    event = sys.argv[2] if len(sys.argv) > 2 else ""
    payload = read_stdin_json()
    update = map_event(agent, event, payload)
    if update is not None:
        post_nonblocking(update)

    if agent == "agy" and event == "Stop":
        print('{"decision":""}')
    else:
        print("{}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
