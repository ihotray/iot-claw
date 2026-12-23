"""Exercise runtime failure paths against the test-only --wrap binary."""
import base64
import hashlib
import hmac
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import threading
import time
import unittest
import urllib.error
import urllib.request

import test_integration as it


class FaultTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.ws = Path(tmp.name)
        self.server = it.MockOpenAIServer().start()
        self.addCleanup(self.server.stop)

    def start(self, fault=None, gateway=False, fault_value="1", **config):
        if gateway:
            with socket.socket() as sock:
                sock.bind(("127.0.0.1", 0))
                host = "127.0.0.1:%d" % sock.getsockname()[1]
            self.url = "http://" + host
            config["gateway"] = dict(enabled=True, listen=host, auth_token="local-test",
                                     skill_signing_key="test-key")
        cw = it.ClawSession(str(self.ws), self.server.api_base, overrides=config,
                            env={fault: fault_value} if fault else {}, tui_mode=not gateway)
        self.addCleanup(cw.close)
        if gateway:
            cw.read_until("channels=")
        else:
            cw.read_prompt()
        return cw

    def request(self, action, **payload):
        path = "/reload" if action == "reload" else "/api/hermit/command"
        req = urllib.request.Request(self.url + path, data=json.dumps(
            dict(action=action, payload=payload)).encode(),
            headers={"Authorization": "Bearer local-test"})
        try:
            resp = urllib.request.urlopen(req, timeout=4)
        except urllib.error.HTTPError as error:
            resp = error
        with resp:
            return resp.status, json.load(resp)

    def jobs(self, channel, due=1):
        path = self.ws / "cron" / "jobs.json"
        path.parent.mkdir()
        path.write_text(json.dumps([dict(id="job_1", prompt="scheduled", channel=channel,
                                         peer="" if channel == "tui" else "sample", next_run=due)]))
        return path

    def test_disabled_model_requests_and_cron(self):
        path = self.jobs("tui")
        history = self.ws / "sessions" / "test.jsonl"
        history.parent.mkdir()
        history.write_text("".join(json.dumps(dict(role=role, content="old")) + "\n"
                                   for _ in range(3) for role in ("user", "assistant")))
        model = dict(model="off", api_base=self.server.api_base, api_key="local", enabled=False)
        for key in ("", "override"):
            cw = self.start("IOT_CLAW_API_KEY", fault_value=key, model_list=[model],
                            max_history_messages=6)
            cw.send("hello")
            self.assertIn("no usable model enabled", cw.read_prompt())
            cw.send("/compact")
            self.assertIn("failed to compact", cw.read_prompt())
            time.sleep(1.2)
            self.assertEqual(cw.terminate()[0], 0)
            self.assertEqual(self.server.request_count(), 0)
            self.assertEqual(json.loads(path.read_text())[0]["id"], "job_1")

    def test_model_disable_reload_and_reenable(self):
        self.start(gateway=True)
        self.assertEqual(self.request("model_config", enabled=False)[0], 200)
        for step in ("disable", "reload"):
            if step == "reload":
                self.assertEqual(self.request("reload")[0], 200)
            status, body = self.request("model_list")
            self.assertEqual(status, 200)
            self.assertEqual(body["active_model"], "")
            self.assertFalse(body["models"][0]["active"])
            self.assertEqual(self.request("model_ping")[0], 503)
        self.assertEqual(self.server.request_count(), 0)
        self.assertEqual(self.request("model_config", enabled=True)[0], 200)
        self.server.script([it.text_response("ok")])
        self.assertEqual(self.request("model_ping")[0], 200)
        self.assertEqual(self.server.request_count(), 1)

    def test_ping_disabled_override(self):
        self.start(gateway=True, model_list=[
            dict(model=name, api_base=self.server.api_base, api_key="key", enabled=enabled)
            for name, enabled in (("off", False), ("live", True))])
        self.assertEqual(self.request("model_status")[1]["model"], "off")
        self.assertEqual(self.request("model_list")[1]["active_model"], "live")
        self.assertEqual(self.request("model_ping", model="off")[0], 503)
        self.assertEqual(self.server.request_count(), 0)

    def test_config_output_too_large(self):
        cw = self.start(gateway=True, wechat=dict(enabled=True, account_id="review",
                        token="local", base_url="http://127.0.0.1:1"))
        path = Path(cw._cfg_path)
        doc = json.loads(path.read_text())
        doc["metadata"] = "x" * (1024 * 1024 - len(json.dumps(doc)) - 100)
        path.write_text(json.dumps(doc))
        before = path.read_bytes()
        self.assertEqual(self.request("reload")[0], 200)
        for action, payload in [("model_config", dict(model="changed")), ("weixin_unbind", {})]:
            status, body = self.request(action, **payload)
            self.assertEqual(status, 500)
            self.assertIn("too large", body["error"])
            self.assertEqual(path.read_bytes(), before)
            self.assertTrue(self.request("weixin_status")[1]["bound"])
            self.assertEqual(self.request("model_status")[1]["model"], "mock-model")
            self.assertEqual(self.request("reload")[0], 200)

    def test_config_exact_size_limit(self):
        cw = self.start(gateway=True)
        path = Path(cw._cfg_path)
        doc = json.loads(path.read_text())
        doc["padding"] = ""
        path.write_text(json.dumps(doc))
        self.assertEqual(self.request("model_config", model="same")[0], 200)
        doc = json.loads(path.read_text())
        doc["padding"] = "x" * (1024 * 1024 - path.stat().st_size)
        path.write_text(json.dumps(doc, separators=(",", ":")))
        self.assertEqual(self.request("model_config", model="same")[0], 200)
        self.assertEqual(path.stat().st_size, 1024 * 1024)
        self.assertEqual(self.request("reload")[0], 200)
        self.assertEqual(self.request("model_config", model="longer")[0], 500)
        self.assertEqual(self.request("model_status")[1]["model"], "same")

    def test_config_path_too_long(self):
        directory = self.ws / ("a" * 180) / ("b" * 180)
        directory.mkdir(parents=True)
        prefix = directory / ("c" * (510 - len(os.fsencode(directory))))
        path = Path(str(prefix) + ".json")
        path.write_text("{}")
        result = subprocess.run([it.CLAW_BIN, "-c", str(path), "tui"], input="",
                                capture_output=True, text=True, timeout=5)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("config path is too long", result.stderr)
        self.assertFalse(prefix.exists())

    def test_unbind_disabled_account(self):
        path = self.jobs(it.network_scope("wechat", "account", "review"), 2000000000)
        jobs = json.loads(path.read_text())
        jobs.append(dict(jobs[0], id="job_2", name="job_2", every_sec=0,
                         channel=it.network_scope("wechat", "account", "other")))
        path.write_text(json.dumps(jobs))
        cursor = self.ws / "sessions" / ("wechat_sync_buf_" + hashlib.sha256(b"review").hexdigest() + ".txt")
        cursor.parent.mkdir()
        cursor.write_text("old")
        cw = self.start(gateway=True, wechat=dict(enabled=False, account_id="review", token="local"))
        self.assertEqual(self.request("weixin_unbind")[0], 200)
        self.assertEqual(json.loads(path.read_text()), jobs[1:])
        self.assertFalse(cursor.exists())
        saved = json.loads(Path(cw._cfg_path).read_text())["wechat"]
        self.assertEqual(saved["token"], "")
        self.assertNotIn("pending_cleanup", saved)
        self.assertEqual(self.request("weixin_unbind")[0], 200)

    def test_unbind_disabled_legacy_token(self):
        path = self.jobs(it.network_scope("wechat", "token", "legacy"), 2000000000)
        self.start(gateway=True, wechat=dict(enabled=False, token="legacy"))
        self.assertEqual(self.request("weixin_unbind")[0], 200)
        self.assertEqual(json.loads(path.read_text()), [])

    def test_corrupt_cron_commands(self):
        path = self.jobs("tui")
        broken = path.read_bytes()[:-1]
        path.write_bytes(broken)
        cw = self.start()
        for command in ("/cron", "/cron clear"):
            cw.send(command)
            self.assertIn("check cron/jobs.json", cw.read_prompt())
            self.assertEqual(path.read_bytes(), broken)

    def test_cron_retry(self):
        path = self.jobs("tui")
        self.server.script([it.text_response("delivered")])
        cw = self.start("TEST_FAIL_SEND")
        cw.read_until("failed to send request")
        self.assertEqual(self.server.request_count(), 0)
        self.assertEqual(json.loads(path.read_text())[0]["id"], "job_1")
        cw.read_until("delivered")
        self.assertEqual(json.loads(path.read_text()), [])
        self.assertEqual(self.server.request_count(), 1)

    def test_cron_retry_after_summary(self):
        path = self.jobs("tui")
        history = self.ws / "sessions" / "test.jsonl"
        history.parent.mkdir()
        history.write_text("".join(json.dumps(dict(role=role, content="old")) + "\n"
                                   for _ in range(3) for role in ("user", "assistant")))
        self.server.script([it.text_response("summary"), it.text_response("delivered")])
        cw = self.start("TEST_FAIL_SEND", max_history_messages=6)
        cw.read_until("failed to send request", timeout=5)
        self.assertEqual(self.server.request_count(), 1)
        self.assertEqual(json.loads(path.read_text())[0]["id"], "job_1")
        cw.read_until("delivered", timeout=5)
        self.assertEqual(json.loads(path.read_text()), [])
        self.assertEqual(self.server.get_requests()[-1]["json"]["messages"][-1]["content"], "scheduled")

    def test_reload_commit(self):
        cw = self.start("TEST_FAIL_REFRESH", gateway=True)
        cfg = Path(cw._cfg_path)
        cfg.write_text(json.dumps(dict(json.loads(cfg.read_text()), model="new-model")))
        self.server.script([it.text_response("ok"), it.text_response("ok")])
        for status, model in [(500, "mock-model"), (200, "new-model")]:
            self.assertEqual(self.request("reload")[0], status)
            self.assertEqual(self.request("model_ping")[0], 200)
            self.assertEqual(self.server.get_requests()[-1]["json"]["model"], model)

    def test_no_stale_prompt(self):
        path = self.ws / "system_prompt.txt"
        path.write_text("old")
        cw = self.start("TEST_FAIL_REFRESH")
        path.write_text("new prompt")
        cw.send("first")
        self.assertIn("failed to rebuild", cw.read_prompt())
        self.assertEqual(self.server.request_count(), 0)
        self.server.script([it.text_response("ok")])
        cw.send("again")
        cw.read_prompt()
        self.assertIn("new prompt", self.server.get_requests()[0]["json"]["messages"][0]["content"])

    def test_retry_signed_update(self):
        self.start("TEST_FAIL_REFRESH", gateway=True)
        body = b"installed"
        msg = f"skill\nadd\ncheck\n1.0\n{hashlib.sha256(body).hexdigest()}\n"
        payload = dict(skill_id="check", operation="add", version="1.0",
                       content=base64.b64encode(body).decode(),
                       signature=hmac.new(b"test-key", msg.encode(), hashlib.sha256).hexdigest())
        for code, status in [(500, "pending"), (200, "confirmed"), (409, "confirmed")]:
            self.assertEqual(self.request("skill_update", **payload)[0], code)
            self.assertEqual(self.request("update_status", skill_id="check")[1]["status"], status)

    def start_config_fault(self, fail_at="1", **config):
        return self.start("TEST_FAIL_CONFIG_SYNC", gateway=True, fault_value=fail_at, **config)

    def test_model_sync_retry(self):
        cw = self.start_config_fault()
        self.assertEqual(self.request("model_config", model="new-model")[0], 200)
        self.assertEqual(json.loads(Path(cw._cfg_path).read_text())["model"], "new-model")
        self.server.script([it.text_response("ok")])
        self.assertEqual(self.request("model_ping")[0], 200)
        self.assertEqual(self.server.get_requests()[-1]["json"]["model"], "new-model")
        cw.read_until("config sync ok #2")

    def test_policy_sync_retry(self):
        cw = self.start_config_fault()
        self.assertEqual(self.request("security_policy_update", file="commands.allow",
                                      content="logread")[0], 200)
        cw.read_until("config sync ok #2")
        # The second update serializes the first rule from the live policy.
        self.assertEqual(self.request("security_policy_update", file="commands.deny",
                                      content="reboot")[0], 200)
        saved = json.loads(Path(cw._cfg_path).read_text())["security"]
        self.assertEqual(saved["commands_allow"], ["logread"])
        self.assertEqual(saved["commands_deny"], ["reboot"])

    def test_unbind_first_sync_failure(self):
        cw = self.start_config_fault(wechat=dict(enabled=True, account_id="review",
                                     token="local", base_url="http://127.0.0.1:1"))
        self.assertEqual(self.request("weixin_unbind")[0], 200)
        self.assertFalse(self.request("weixin_status")[1]["bound"])
        saved = json.loads(Path(cw._cfg_path).read_text())["wechat"]
        self.assertFalse(saved["enabled"])
        self.assertNotIn("pending_cleanup", saved)

    def test_unbind_sync_retry(self):
        path = self.jobs(it.network_scope("wechat", "account", "review"), 2000000000)
        # Fail both the rename sync and the barrier before deleting jobs.
        cw = self.start_config_fault("first_two", wechat=dict(enabled=True, account_id="review",
                                     token="local", base_url="http://127.0.0.1:1"))
        cfg = Path(cw._cfg_path)
        self.assertEqual(self.request("weixin_unbind")[0], 500)
        self.assertFalse(self.request("weixin_status")[1]["bound"])
        saved = json.loads(cfg.read_text())["wechat"]
        self.assertFalse(saved["enabled"])
        self.assertIn("pending_cleanup", saved)
        self.assertEqual(len(json.loads(path.read_text())), 1)
        self.assertEqual(self.request("weixin_qrcode")[0], 409)
        self.assertEqual(self.request("weixin_unbind")[0], 200)
        self.assertEqual(json.loads(path.read_text()), [])
        self.assertNotIn("pending_cleanup", json.loads(cfg.read_text())["wechat"])

    def test_unbind_final_sync_retry(self):
        cw = self.start_config_fault("3", wechat=dict(enabled=True, account_id="review",
                                     token="local", base_url="http://127.0.0.1:1"))
        self.assertEqual(self.request("weixin_unbind")[0], 200)
        self.assertNotIn("pending_cleanup", json.loads(Path(cw._cfg_path).read_text())["wechat"])
        cw.read_until("config sync ok #4")
        self.assertEqual(self.request("weixin_unbind")[0], 200)

    def test_unbind_recovery(self):
        path = self.jobs(it.network_scope("wechat", "account", "review"), 2000000000)
        cw = self.start(gateway=True, wechat=dict(enabled=True, account_id="review",
                        token="local", base_url="http://127.0.0.1:1"))
        cfg = Path(cw._cfg_path)
        for directory, enabled in [(cfg.parent, True), (path.parent, False)]:
            os.chmod(directory, 0o555)
            try:
                self.assertEqual(self.request("weixin_unbind")[0], 500)
            finally:
                os.chmod(directory, 0o755)
            self.assertEqual(self.request("weixin_status")[1]["bound"], enabled)
            saved = json.loads(cfg.read_text())["wechat"]
            self.assertEqual(saved["enabled"], enabled)
            self.assertEqual(len(json.loads(path.read_text())), 1)
        self.assertIn("pending_cleanup", saved)
        self.assertEqual(self.request("weixin_qrcode")[0], 409)
        self.assertEqual(cw.terminate()[0], 0)
        saved["token"] = "new-login"
        restarted = self.start(gateway=True, wechat=saved)
        self.assertEqual(json.loads(path.read_text()), [])
        recovered = json.loads(Path(restarted._cfg_path).read_text())["wechat"]
        self.assertNotIn("pending_cleanup", recovered)
        self.assertEqual(recovered["token"], "new-login")

    def test_history_sync(self):
        cw = self.start("TEST_FAIL_SYNC")
        self.server.script([it.text_response(s) for s in ("answer", "discard", "kept", "done")])
        cw.send("question")
        cw.read_prompt()
        path = self.ws / "sessions" / "test.jsonl"
        before = path.read_bytes()
        cw.send("/compact")
        self.assertIn("failed to compact", cw.read_prompt())
        self.assertEqual(path.read_bytes(), before)
        cw.send("/compact")
        out = cw.read_prompt()
        self.assertIn("failed to sync parent", out)
        self.assertIn("history compacted", out)
        self.assertIn("kept", path.read_text())
        cw.send("check")
        cw.read_prompt()
        self.assertIn("kept", self.server.get_requests()[-1]["json"]["messages"][1]["content"])

    def test_unbind_recovery_ignores_other_workspace(self):
        root = Path(self.ws)
        dir_a, dir_b = root / "a", root / "b"
        scope = it.network_scope("wechat", "account", "review")
        for d in (dir_a, dir_b):
            jobs_file = d / "workspace" / "cron" / "jobs.json"
            jobs_file.parent.mkdir(parents=True)
            jobs_file.write_text(json.dumps([dict(id="job_1", prompt="scheduled", channel=scope,
                                                  peer="sample", next_run=2000000000)]))
        with socket.socket() as sock:
            sock.bind(("127.0.0.1", 0))
            host = "127.0.0.1:%d" % sock.getsockname()[1]
        self.url = "http://" + host
        cfg_path = root / "shared_config.json"
        cfg_path.write_text(json.dumps(dict(
            model="mock-model", api_base=self.server.api_base, api_key="mock-key",
            workspace="./workspace",
            gateway=dict(enabled=True, listen=host, auth_token="local-test"),
            wechat=dict(enabled=True, account_id="review", token="local", base_url="http://127.0.0.1:1"),
        )))

        def run_in(cwd):
            proc = subprocess.Popen([it.CLAW_BIN, "-c", str(cfg_path)], cwd=str(cwd),
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            self.addCleanup(lambda: (proc.terminate(), proc.wait(timeout=5)) if proc.poll() is None else None)
            deadline = time.time() + 5
            while time.time() < deadline:
                try:
                    with urllib.request.urlopen(self.url + "/health", timeout=1) as resp:
                        if resp.status == 200:
                            return proc
                except Exception:
                    time.sleep(0.05)
            raise AssertionError("gateway did not start")

        proc_a = run_in(dir_a)
        cron_a = dir_a / "workspace" / "cron"
        os.chmod(cron_a, 0o555)
        try:
            self.assertEqual(self.request("weixin_unbind")[0], 500)
        finally:
            os.chmod(cron_a, 0o755)
        proc_a.terminate()
        proc_a.wait(timeout=5)
        self.assertIn("pending_cleanup", json.loads(cfg_path.read_text())["wechat"])

        proc_b = run_in(dir_b)
        time.sleep(0.2)
        self.assertEqual(len(json.loads((dir_b / "workspace" / "cron" / "jobs.json").read_text())), 1)
        self.assertIn("pending_cleanup", json.loads(cfg_path.read_text())["wechat"])
        proc_b.terminate()
        proc_b.wait(timeout=5)

        proc_a2 = run_in(dir_a)
        time.sleep(0.2)
        self.assertEqual(json.loads((dir_a / "workspace" / "cron" / "jobs.json").read_text()), [])
        self.assertEqual(len(json.loads((dir_b / "workspace" / "cron" / "jobs.json").read_text())), 1)
        self.assertNotIn("pending_cleanup", json.loads(cfg_path.read_text())["wechat"])
        proc_a2.terminate()
        proc_a2.wait(timeout=5)

    def test_wechat_rebind_failure_keeps_channel(self):
        confirmed = threading.Event()

        class MockWx(BaseHTTPRequestHandler):
            def log_message(self, fmt, *args):
                pass

            def _send(self, obj):
                body = json.dumps(obj).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def do_POST(self):
                n = int(self.headers.get("Content-Length", "0"))
                if n > 0:
                    self.rfile.read(n)
                if self.path.startswith("/ilink/bot/get_bot_qrcode"):
                    self._send(dict(qrcode="qr1", qrcode_img_content="https://example.invalid/qr1"))
                elif self.path.startswith("/ilink/bot/getupdates"):
                    self._send(dict(ret=0, msgs=[], get_updates_buf="c1"))
                else:
                    self.send_response(404)
                    self.end_headers()

            def do_GET(self):
                if self.path.startswith("/ilink/bot/get_qrcode_status"):
                    confirmed.set()
                    self._send(dict(status="confirmed", bot_token="new-tok",
                                    baseurl=f"http://127.0.0.1:{wx_port}", ilink_bot_id="new-acct"))
                else:
                    self.send_response(404)
                    self.end_headers()

        srv = ThreadingHTTPServer(("127.0.0.1", 0), MockWx)
        wx_port = srv.server_address[1]
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        self.addCleanup(srv.server_close)
        self.addCleanup(srv.shutdown)

        cw = self.start(gateway=True, wechat=dict(enabled=True, account_id="orig-acct",
                        token="orig-tok", base_url=f"http://127.0.0.1:{wx_port}", poll_timeout_sec=2))
        cfg = Path(cw._cfg_path)
        os.chmod(cfg.parent, 0o555)
        try:
            self.assertEqual(self.request("weixin_qrcode")[0], 200)
            self.assertTrue(confirmed.wait(timeout=5))
            cw.read_until("failed to save wechat binding", timeout=5)
        finally:
            os.chmod(cfg.parent, 0o755)
        status_code, status_body = self.request("weixin_status")
        self.assertEqual(status_code, 200)
        self.assertTrue(status_body["bound"])
        self.assertEqual(status_body["account_id"], "orig-acct")
        with urllib.request.urlopen(self.url + "/ready", timeout=4) as resp:
            self.assertEqual(resp.status, 200)
            self.assertTrue(json.load(resp)["checks"]["channels"]["wechat"])

    def test_mqtt_switch_failure_keeps_connection(self):
        srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", 0))
        mqtt_port = srv.getsockname()[1]
        srv.listen(2)
        srv.settimeout(5)
        self.addCleanup(srv.close)
        stop = threading.Event()
        closed = threading.Event()

        def broker():
            try:
                conn, _ = srv.accept()
            except OSError:
                return
            with conn:
                conn.settimeout(0.5)
                try:
                    data = conn.recv(1024)
                    if not data:
                        return
                    conn.sendall(bytes([0x20, 0x03, 0x00, 0x00, 0x00]))
                    while not stop.is_set():
                        try:
                            chunk = conn.recv(1024)
                            if not chunk:
                                closed.set()
                                return
                        except socket.timeout:
                            continue
                except OSError:
                    closed.set()

        t = threading.Thread(target=broker, daemon=True)
        t.start()
        self.addCleanup(lambda: (stop.set(), t.join(timeout=2)))

        self.start(gateway=True)
        code, body = self.request("mqtt_connect", broker=f"tcp://127.0.0.1:{mqtt_port}", agent_id="dev1")
        self.assertEqual(code, 200, body)
        with urllib.request.urlopen(self.url + "/ready", timeout=4) as resp:
            self.assertEqual(resp.status, 200)
            self.assertTrue(json.load(resp)["checks"]["channels"]["mqtt"])

        # Connect to a closed port -> must fail with 502 and keep existing connection alive.
        with socket.socket() as unused:
            unused.bind(("127.0.0.1", 0))
            dead_port = unused.getsockname()[1]
        code2, _ = self.request("mqtt_connect", broker=f"tcp://127.0.0.1:{dead_port}", agent_id="dev2")
        self.assertEqual(code2, 502)
        self.assertFalse(closed.is_set())
        with urllib.request.urlopen(self.url + "/ready", timeout=4) as resp:
            self.assertEqual(resp.status, 200)
            self.assertTrue(json.load(resp)["checks"]["channels"]["mqtt"])

    def test_overdue_calendar_cron_fires_once(self):
        path = self.ws / "cron" / "jobs.json"
        path.parent.mkdir()
        path.write_text(json.dumps([dict(id="job_1", name="daily", prompt="daily-check",
                                         channel="tui", cron_expr="0 9 * * *", every_sec=0, next_run=1)]))
        self.server.script([it.text_response("daily-done")])
        cw = self.start()
        cw.read_until("daily-done", timeout=5)
        self.assertEqual(self.server.request_count(), 1)
        saved = json.loads(path.read_text())
        self.assertEqual(len(saved), 1)
        self.assertGreater(saved[0]["next_run"], int(time.time()))


if __name__ == "__main__":
    unittest.main(argv=["faults"], verbosity=2)
