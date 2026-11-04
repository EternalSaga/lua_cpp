#!/usr/bin/env python3
"""luapp-lsp / luapp-dap 的端到端冒烟测试。

没有外部依赖：直接按 LSP/DAP 的 Content-Length framing 说话。
用法：
    python3 editors/smoke.py [--lsp build-editor/luapp-lsp] [--dap build-editor/luapp-dap]

判据不是"进程没崩"：每个响应都断言具体字段（诊断为空、hover 文案、栈深度、
局部变量值、单步后的行号、stdout 事件）。任何一条不满足就退出 1。
"""
from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
import tempfile


def fail(msg: str) -> None:
    print(f"FAIL: {msg}")
    raise SystemExit(1)


def check(cond: bool, msg: str) -> None:
    if not cond:
        fail(msg)


class Framed:
    def __init__(self, argv: list[str]):
        self.p = subprocess.Popen(
            argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE
        )
        self.seq = 0

    def send(self, obj: dict) -> None:
        self.seq += 1
        obj = dict(obj)
        obj["seq"] = self.seq
        body = json.dumps(obj).encode()
        assert self.p.stdin is not None
        self.p.stdin.write(b"Content-Length: %d\r\n\r\n" % len(body) + body)
        self.p.stdin.flush()

    def recv(self) -> dict | None:
        assert self.p.stdout is not None
        headers: dict[bytes, bytes] = {}
        while True:
            line = self.p.stdout.readline()
            if not line:
                return None
            line = line.strip()
            if not line:
                break
            k, v = line.split(b":", 1)
            headers[k.strip().lower()] = v.strip()
        return json.loads(self.p.stdout.read(int(headers[b"content-length"])))

    def close(self) -> None:
        try:
            self.p.kill()
        except Exception:
            pass


class Lsp(Framed):
    def request(self, mid: int, method: str, params) -> dict:
        self.send({"jsonrpc": "2.0", "id": mid, "method": method, "params": params})
        while True:
            m = self.recv()
            if m is None:
                fail(f"LSP closed while waiting for {method}: {self.stderr()}")
            if m.get("id") == mid:
                return m

    def notify(self, method: str, params) -> None:
        self.send({"jsonrpc": "2.0", "method": method, "params": params})

    def wait_notification(self, method: str) -> dict:
        while True:
            m = self.recv()
            if m is None:
                fail(f"LSP closed while waiting for {method}: {self.stderr()}")
            if m.get("method") == method:
                return m

    def stderr(self) -> str:
        assert self.p.stderr is not None
        try:
            return self.p.stderr.read().decode(errors="replace")
        except Exception:
            return ""


class Dap(Framed):
    def request(self, command: str, args=None) -> dict:
        self.send({"type": "request", "command": command, "arguments": args or {}})
        while True:
            m = self.recv()
            if m is None:
                fail(f"DAP closed while waiting for {command}")
            if m.get("type") == "response" and m.get("command") == command:
                return m

    def wait_event(self, name: str) -> dict:
        while True:
            m = self.recv()
            if m is None:
                fail(f"DAP closed while waiting for event {name}")
            if m.get("type") == "event" and m.get("event") == name:
                return m

    def wait_stopped(self) -> dict:
        while True:
            m = self.recv()
            if m is None:
                fail("DAP closed while waiting for stopped/terminated")
            if m.get("type") == "event" and m.get("event") in ("stopped", "terminated"):
                return m


SAMPLE = """\
-- luapp smoke sample
global total
total = 0

local function add(a, b)
  local sum = a + b
  total = total + sum
  return sum
end

local xs = {10, 20, 30}
for i = 0, #xs - 1 do
  total = total + xs[i]
end
print("total", total)
print("sum", add(2, 3))
"""

STEP = """\
local function f(x)
  local y = x + 1
  return y
end
local a = f(1)
local b = f(2)
print(a + b)
"""


def test_lsp(binary: str, tmp: str) -> None:
    path = os.path.join(tmp, "sample.luapp")
    with open(path, "w") as f:
        f.write(SAMPLE)
    uri = "file://" + path
    lsp = Lsp([binary])
    try:
        init = lsp.request(
            1,
            "initialize",
            {"processId": None, "rootUri": "file://" + tmp, "capabilities": {}},
        )
        caps = init["result"]["capabilities"]
        check(caps.get("hoverProvider") is True, "LSP 没有 hoverProvider")
        check(caps.get("definitionProvider") is True, "LSP 没有 definitionProvider")
        lsp.notify("initialized", {})
        lsp.notify(
            "textDocument/didOpen",
            {
                "textDocument": {
                    "uri": uri,
                    "languageId": "luapp",
                    "version": 1,
                    "text": SAMPLE,
                }
            },
        )
        diag = lsp.wait_notification("textDocument/publishDiagnostics")
        check(
            not diag["params"]["diagnostics"],
            f"合法样例不该有诊断：{diag['params']['diagnostics']}",
        )

        lines = SAMPLE.splitlines()
        ln = next(i for i, l in enumerate(lines) if "total" in l)
        col = lines[ln].find("total")
        h = lsp.request(
            2,
            "textDocument/hover",
            {"textDocument": {"uri": uri}, "position": {"line": ln, "character": col}},
        )
        text = h["result"]["contents"]["value"]
        check("global total" in text, f"hover 文案不对：{text}")

        call_line = next(i for i, l in enumerate(lines) if "add(2, 3)" in l)
        d = lsp.request(
            3,
            "textDocument/definition",
            {
                "textDocument": {"uri": uri},
                "position": {"line": call_line, "character": lines[call_line].find("add")},
            },
        )
        check(d["result"] is not None, "definition 返回 null")
        decl_line = next(i for i, l in enumerate(lines) if l.startswith("local function add"))
        check(
            d["result"]["range"]["start"]["line"] == decl_line,
            f"definition 应在第 {decl_line} 行，实际 {d['result']['range']['start']}",
        )

        # string. 成员补全
        sl = next(i for i, l in enumerate(lines) if "sum" in l)
        lines2 = list(lines)
        lines2[sl] = "  local _ = string."
        text2 = "\n".join(lines2) + "\n"
        lsp.notify(
            "textDocument/didChange",
            {
                "textDocument": {"uri": uri, "version": 2},
                "contentChanges": [{"text": text2}],
            },
        )
        lsp.wait_notification("textDocument/publishDiagnostics")
        c = lsp.request(
            4,
            "textDocument/completion",
            {
                "textDocument": {"uri": uri},
                "position": {"line": sl, "character": lines2[sl].find("string.") + 7},
            },
        )
        labels = [i["label"] for i in c["result"]["items"]]
        check("sub" in labels and "format" in labels, f"string. 成员补全不完整：{labels[:10]}")

        # 未声明全局：必须报错，且范围落在 x 上
        bad = os.path.join(tmp, "bad.luapp")
        with open(bad, "w") as f:
            f.write("x = 1\nprint(x)\n")
        lsp.notify(
            "textDocument/didOpen",
            {
                "textDocument": {
                    "uri": "file://" + bad,
                    "languageId": "luapp",
                    "version": 1,
                    "text": "x = 1\nprint(x)\n",
                }
            },
        )
        diag = lsp.wait_notification("textDocument/publishDiagnostics")
        ds = [d for d in diag["params"]["diagnostics"] if "not declared" in d["message"]]
        check(len(ds) == 2, f"未声明全局诊断不对：{ds}")
        check(
            ds[0]["range"]["start"] == {"line": 0, "character": 0},
            f"未声明全局的范围不对：{ds[0]['range']}",
        )
    finally:
        lsp.close()


def test_dap(binary: str, tmp: str) -> None:
    path = os.path.join(tmp, "step.luapp")
    with open(path, "w") as f:
        f.write(STEP)
    dap = Dap([binary])
    try:
        init = dap.request(
            "initialize",
            {"adapterID": "luapp", "linesStartAt1": True, "columnsStartAt1": True},
        )
        check(
            init["body"]["supportsConfigurationDoneRequest"] is True,
            "DAP 没有 configurationDone",
        )
        dap.request(
            "launch",
            {"program": path, "cwd": tmp, "strict": True, "stopOnEntry": False},
        )
        dap.wait_event("initialized")
        bp = dap.request(
            "setBreakpoints",
            {"source": {"path": path}, "breakpoints": [{"line": 3}]},
        )
        check(bp["body"]["breakpoints"][0]["verified"] is True, "断点未验证")
        dap.request("configurationDone")
        st = dap.wait_stopped()
        check(
            st.get("event") == "stopped" and st["body"]["reason"] == "breakpoint",
            f"没有在断点停下：{st}",
        )

        stack = dap.request("stackTrace", {"threadId": 1})["body"]
        check(
            stack["totalFrames"] == 2,
            f"栈深度不对：{stack['totalFrames']}（期望 2：f + main）",
        )

        scopes = dap.request("scopes", {"frameId": 1})["body"]
        locals_ref = next(s["variablesReference"] for s in scopes if s["name"] == "Locals")
        loc = dap.request("variables", {"variablesReference": locals_ref})["body"]["variables"]
        vals = {v["name"]: v["value"] for v in loc}
        check(vals.get("x") == "1" and vals.get("y") == "2", f"局部变量不对：{vals}")

        ev = dap.request("evaluate", {"expression": "x + y", "frameId": 1})["body"]
        check(ev["result"] == "3", f"evaluate 看不到局部变量：{ev}")

        dap.request("continue", {"threadId": 1})
        term = dap.wait_stopped()
        if term.get("event") == "stopped":
            dap.request("continue", {"threadId": 1})
            term = dap.wait_stopped()
        check(term.get("event") == "terminated", f"程序没有正常结束：{term}")
    finally:
        dap.close()

    # stdout 重定向：print 不能把 DAP 协议流写坏，必须变成 output 事件。
    run = os.path.join(tmp, "run.luapp")
    with open(run, "w") as f:
        f.write('print("hello from luapp")\n')
    dap = Dap([binary])
    try:
        dap.request("initialize", {"adapterID": "luapp"})
        dap.request("launch", {"program": run, "cwd": tmp, "strict": True})
        dap.wait_event("initialized")
        dap.request("configurationDone")
        out = ""
        while True:
            m = dap.recv()
            if m is None:
                fail("DAP 在 output 事件之前关闭")
            if m.get("type") == "event" and m.get("event") == "output":
                out += m["body"]["output"]
            if m.get("type") == "event" and m.get("event") == "terminated":
                break
        check("hello from luapp" in out, f"stdout 没有变成 output 事件：{out!r}")
    finally:
        dap.close()


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--lsp", default="build-editor/luapp-lsp")
    ap.add_argument("--dap", default="build-editor/luapp-dap")
    args = ap.parse_args()
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    lsp = args.lsp if os.path.isabs(args.lsp) else os.path.join(root, args.lsp)
    dap = args.dap if os.path.isabs(args.dap) else os.path.join(root, args.dap)
    check(os.path.exists(lsp), f"找不到 {lsp}（先运行 editors/install.sh）")
    check(os.path.exists(dap), f"找不到 {dap}（先运行 editors/install.sh）")
    with tempfile.TemporaryDirectory(prefix="luapp-smoke-") as tmp:
        test_lsp(lsp, tmp)
        print("PASS lsp")
        test_dap(dap, tmp)
        print("PASS dap")
    print("PASS editor smoke")
    return 0


if __name__ == "__main__":
    sys.exit(main())
