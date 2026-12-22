"""Exercise runtime failure paths against the test-only --wrap binary."""
import base64
import hashlib
import hmac
import json
import os
from pathlib import Path
import socket
import tempfile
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

    def start(self, fault=None, gateway=False, **config):
        if gateway:
            with socket.socket() as sock:
                sock.bind(("127.0.0.1", 0))
                host = "127.0.0.1:%d" % sock.getsockname()[1]
            self.url = "http://" + host
            config["gateway"] = dict(enabled=True, listen=host, auth_token="local-test",
                                     skill_signing_key="test-key")
        cw = it.ClawSession(str(self.ws), self.server.api_base, overrides=config,
                            env={fault: "1"} if fault else {}, tui_mode=not gateway)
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


if __name__ == "__main__":
    unittest.main(argv=["faults"], verbosity=2)
