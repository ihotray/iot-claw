#!/usr/bin/env python3
"""End-to-end integration tests for iot-claw using a mock OpenAI server."""

import json
import os
import select
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

CLAW_BIN = os.path.abspath(sys.argv[1]) if len(sys.argv) > 1 else os.path.abspath("./iot-claw")
PROMPT = b"you> "


class MockOpenAIServer:
    def __init__(self):
        self.requests = []
        self._script = []
        self._lock = threading.Lock()
        self._cond = threading.Condition(self._lock)
        self.default_spec = {
            "status": 200,
            "body": {"choices": [{"message": {"role": "assistant", "content": "ok"}}]},
        }
        server = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, fmt, *args):
                pass

            def do_POST(self):
                length = int(self.headers.get("Content-Length", "0") or "0")
                raw = self.rfile.read(length) if length else b""
                try:
                    parsed = json.loads(raw.decode("utf-8")) if raw else None
                except Exception:
                    parsed = None
                record = {
                    "method": "POST",
                    "path": self.path,
                    "headers": {k.lower(): v for k, v in self.headers.items()},
                    "raw_body": raw,
                    "json": parsed,
                }
                with server._lock:
                    server.requests.append(record)
                    if server._script:
                        spec = server._script.pop(0)
                    else:
                        spec = server.default_spec
                    server._cond.notify_all()
                if callable(spec):
                    spec = spec(record)
                if spec is None:
                    spec = server.default_spec
                gate = spec.get("gate")
                if gate is not None:
                    gate.wait(timeout=spec.get("gate_timeout", 5))
                delay = spec.get("delay", 0)
                if delay:
                    time.sleep(delay)
                status = spec.get("status", 200)
                body = spec.get("body", server.default_spec["body"])
                if isinstance(body, (dict, list)):
                    payload = json.dumps(body).encode("utf-8")
                elif isinstance(body, str):
                    payload = body.encode("utf-8")
                else:
                    payload = bytes(body)
                self.send_response(status)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(payload)))
                self.send_header("Connection", "close")
                self.end_headers()
                try:
                    self.wfile.write(payload)
                except BrokenPipeError:
                    pass
                self.close_connection = True

        class Server(ThreadingHTTPServer):
            daemon_threads = True
            allow_reuse_address = True

        self.httpd = Server(("127.0.0.1", 0), Handler)
        self.port = self.httpd.server_address[1]
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)

    @property
    def api_base(self):
        return f"http://127.0.0.1:{self.port}/v1"

    def start(self):
        self.thread.start()
        return self

    def stop(self):
        self.httpd.shutdown()
        self.httpd.server_close()
        self.thread.join(timeout=2)

    def script(self, specs):
        with self._lock:
            self._script = list(specs)

    def request_count(self):
        with self._lock:
            return len(self.requests)

    def get_requests(self):
        with self._lock:
            return list(self.requests)

    def wait_for_requests(self, count, timeout=3.0):
        deadline = time.monotonic() + timeout
        with self._cond:
            while len(self.requests) < count:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise AssertionError(
                        f"timed out waiting for {count} requests, got {len(self.requests)}"
                    )
                self._cond.wait(remaining)
            return list(self.requests)


def text_response(content):
    return {
        "status": 200,
        "body": {"choices": [{"message": {"role": "assistant", "content": content}}]},
    }


def deep_merge(base, extra):
    for key, value in (extra or {}).items():
        if isinstance(value, dict) and isinstance(base.get(key), dict):
            deep_merge(base[key], value)
        else:
            base[key] = value
    return base


class ClawSession:
    def __init__(self, workspace, api_base, overrides=None, env=None, session="test"):
        self.workspace = workspace
        self.session = session
        self._tmpdir = tempfile.mkdtemp(prefix="iot-claw-cfg-")
        cfg = {
            "model": "mock-model",
            "api_base": api_base,
            "api_key": "",
            "tls_ca_file": "/nonexistent/ca.pem",
            "workspace": workspace,
            "session": session,
            "max_tool_iterations": 8,
            "max_history_messages": 40,
            "request_timeout_sec": 5,
            "shell": {
                "enabled": True,
                "timeout_sec": 5,
                "max_output_bytes": 65536,
            },
        }
        deep_merge(cfg, overrides)
        self._cfg_path = os.path.join(self._tmpdir, "config.json")
        with open(self._cfg_path, "w", encoding="utf-8") as f:
            json.dump(cfg, f)
        child_env = os.environ.copy()
        child_env["IOT_CLAW_API_KEY"] = "sk-test-key"
        child_env["NO_PROXY"] = "127.0.0.1,localhost"
        child_env["no_proxy"] = "127.0.0.1,localhost"
        if env:
            child_env.update(env)
        self.proc = subprocess.Popen(
            [CLAW_BIN, "-c", self._cfg_path, "-w", workspace, "-s", session],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            env=child_env,
            bufsize=0,
        )
        self._buf = b""

    def send(self, line):
        self.proc.stdin.write((line + "\n").encode("utf-8"))
        self.proc.stdin.flush()

    def close_stdin(self):
        try:
            self.proc.stdin.close()
        except Exception:
            pass

    def read_until(self, marker, timeout=3.0):
        if isinstance(marker, str):
            marker = marker.encode("utf-8")
        deadline = time.monotonic() + timeout
        fd = self.proc.stdout.fileno()
        while marker not in self._buf:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise AssertionError(
                    f"timeout waiting for {marker!r}; buffered output: {self._buf.decode(errors='replace')!r}"
                )
            ready, _, _ = select.select([fd], [], [], min(remaining, 0.2))
            if ready:
                chunk = os.read(fd, 4096)
                if not chunk:
                    raise AssertionError(
                        f"process ended while waiting for {marker!r}; output: "
                        f"{self._buf.decode(errors='replace')!r}"
                    )
                self._buf += chunk
            elif self.proc.poll() is not None:
                # Final read to flush any remaining bytes.
                try:
                    chunk = os.read(fd, 4096)
                except OSError:
                    chunk = b""
                if chunk:
                    self._buf += chunk
                    continue
                raise AssertionError(
                    f"process exited while waiting for {marker!r}; output: "
                    f"{self._buf.decode(errors='replace')!r}"
                )
        idx = self._buf.index(marker) + len(marker)
        out = self._buf[:idx]
        self._buf = self._buf[idx:]
        return out.decode(errors="replace")

    def read_prompt(self, timeout=3.0):
        return self.read_until(PROMPT, timeout=timeout)

    def wait_and_read(self, timeout=3.0):
        try:
            code = self.proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            code = self.proc.wait()
            raise AssertionError(f"process did not exit; output: {self._buf.decode(errors='replace')!r}")
        rest = b""
        fd = self.proc.stdout.fileno()
        while True:
            ready, _, _ = select.select([fd], [], [], 0.05)
            if not ready:
                break
            chunk = os.read(fd, 4096)
            if not chunk:
                break
            rest += chunk
        return code, (self._buf + rest).decode(errors="replace")

    def close(self):
        if self.proc.poll() is None:
            self.proc.kill()
            self.proc.wait()
        for stream in (self.proc.stdin, self.proc.stdout):
            try:
                if stream:
                    stream.close()
            except Exception:
                pass
        shutil.rmtree(self._tmpdir, ignore_errors=True)


def read_jsonl(path):
    if not os.path.exists(path):
        return []
    items = []
    with open(path, "r", encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if line:
                items.append(json.loads(line))
    return items


class IntegrationTests(unittest.TestCase):
    def setUp(self):
        self.server = MockOpenAIServer().start()
        self.workspace = tempfile.mkdtemp(prefix="iot-claw-ws-")

    def tearDown(self):
        self.server.stop()
        shutil.rmtree(self.workspace, ignore_errors=True)

    def start_session(self, overrides=None, env=None, session="test"):
        cw = ClawSession(self.workspace, self.server.api_base, overrides=overrides, env=env, session=session)
        self.addCleanup(cw.close)
        cw.read_prompt()
        return cw

    def test_plain_chat_and_commands(self):
        self.server.script([text_response("pong")])
        cw = self.start_session()
        cw.send("hi")
        out = cw.read_prompt()
        self.assertIn("assistant> pong", out)
        reqs = self.server.get_requests()
        self.assertEqual(len(reqs), 1)
        req = reqs[0]
        self.assertEqual(req["path"], "/v1/chat/completions")
        self.assertEqual(req["headers"].get("authorization"), "Bearer sk-test-key")
        msgs = req["json"]["messages"]
        self.assertEqual(msgs[0]["role"], "system")
        self.assertEqual(msgs[-1]["role"], "user")
        self.assertEqual(msgs[-1]["content"], "hi")

        cw.send("/help")
        out = cw.read_prompt()
        self.assertIn("/clear", out)
        self.assertIn("/exit", out)
        cw.send("/exit")
        code, _ = cw.wait_and_read()
        self.assertEqual(code, 0)

    def test_memory_persistence_and_clear(self):
        self.server.script([text_response("saved"), text_response("again-ok"), text_response("fresh-ok")])
        cw = self.start_session()
        cw.send("remember-me")
        out = cw.read_prompt()
        self.assertIn("assistant> saved", out)
        cw.send("/exit")
        code, _ = cw.wait_and_read()
        self.assertEqual(code, 0)

        session_file = os.path.join(self.workspace, "sessions", "test.jsonl")
        lines = read_jsonl(session_file)
        self.assertEqual([m["role"] for m in lines], ["user", "assistant"])
        self.assertEqual(lines[0]["content"], "remember-me")
        self.assertEqual(lines[1]["content"], "saved")

        cw = self.start_session()
        cw.send("again")
        out = cw.read_prompt()
        self.assertIn("assistant> again-ok", out)
        req = self.server.get_requests()[-1]
        msgs = req["json"]["messages"]
        contents = [m.get("content") for m in msgs]
        self.assertIn("remember-me", contents)
        self.assertIn("saved", contents)
        self.assertEqual(msgs[-1]["content"], "again")

        cw.send("/clear")
        out = cw.read_prompt()
        self.assertIn("history cleared", out)
        self.assertEqual(os.path.getsize(session_file), 0)

        cw.send("fresh")
        out = cw.read_prompt()
        self.assertIn("assistant> fresh-ok", out)
        req = self.server.get_requests()[-1]
        msgs = req["json"]["messages"]
        self.assertEqual(len(msgs), 2)
        self.assertEqual(msgs[0]["role"], "system")
        self.assertEqual(msgs[1]["role"], "user")
        self.assertEqual(msgs[1]["content"], "fresh")
        cw.send("/exit")
        code, _ = cw.wait_and_read()
        self.assertEqual(code, 0)

    def test_busy_single_task_and_eof_during_task(self):
        gate = threading.Event()
        self.server.script([{"status": 200, "gate": gate,
                             "body": text_response("first-reply")["body"]}])
        cw = self.start_session()
        cw.send("first")
        self.server.wait_for_requests(1)
        cw.send("second")
        out = cw.read_prompt()
        self.assertIn("busy: current task is still running", out)
        gate.set()
        out = cw.read_prompt()
        self.assertIn("assistant> first-reply", out)
        self.assertEqual(self.server.request_count(), 1)
        cw.send("/exit")
        code, _ = cw.wait_and_read()
        self.assertEqual(code, 0)

        # EOF during an active request: reply must still be printed and process exits 0.
        gate2 = threading.Event()
        self.server.script([{"status": 200, "gate": gate2,
                             "body": text_response("eof-reply")["body"]}])
        cw2 = self.start_session()
        cw2.send("first")
        self.server.wait_for_requests(2)
        cw2.close_stdin()
        gate2.set()
        code, out = cw2.wait_and_read(timeout=3)
        self.assertEqual(code, 0)
        self.assertIn("assistant> eof-reply", out)

    def test_provider_errors_recover(self):
        self.server.script([
            {"status": 500, "body": {"error": "boom"}},
            text_response("pong"),
            {"status": 200, "body": "not json"},
            text_response("pong2"),
        ])
        cw = self.start_session()
        cw.send("hi")
        out = cw.read_prompt()
        self.assertIn("error>", out)
        self.assertIn("HTTP 500", out)
        session_file = os.path.join(self.workspace, "sessions", "test.jsonl")
        self.assertEqual(read_jsonl(session_file), [])

        cw.send("again")
        out = cw.read_prompt()
        self.assertIn("assistant> pong", out)
        lines = read_jsonl(session_file)
        self.assertEqual([m["role"] for m in lines], ["user", "assistant"])
        self.assertEqual(lines[0]["content"], "again")

        cw.send("bad")
        out = cw.read_prompt()
        self.assertIn("error>", out)
        self.assertIn("invalid JSON", out)
        cw.send("ok")
        out = cw.read_prompt()
        self.assertIn("assistant> pong2", out)

        cw.send("x" * 5000)
        out = cw.read_prompt()
        self.assertIn("error> input line too long", out)
        cw.send("/exit")
        code, _ = cw.wait_and_read()
        self.assertEqual(code, 0)

        # Timeout path in a fresh session.
        self.server.script([
            {"status": 200, "delay": 2.0, "body": text_response("late")["body"]},
            text_response("after-timeout"),
        ])
        cw2 = self.start_session(overrides={"request_timeout_sec": 1}, session="timeout")
        start = time.monotonic()
        cw2.send("slow")
        out = cw2.read_prompt(timeout=3)
        elapsed = time.monotonic() - start
        self.assertIn("error>", out)
        self.assertLess(elapsed, 3.0)
        cw2.send("next")
        out = cw2.read_prompt(timeout=3)
        self.assertIn("assistant> after-timeout", out)
        cw2.send("/exit")
        code, _ = cw2.wait_and_read()
        self.assertEqual(code, 0)

    def test_cli_help(self):
        res = subprocess.run([CLAW_BIN, "-h"], capture_output=True, text=True, timeout=5)
        self.assertEqual(res.returncode, 0)
        for flag in ("-c", "-w", "-s", "-v"):
            self.assertIn(flag, res.stdout + res.stderr)


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]], verbosity=2)
