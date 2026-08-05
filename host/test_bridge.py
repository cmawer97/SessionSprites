#!/usr/bin/env python3
import json
import threading
import unittest
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

from bridge import extract_limits, merge_settings, normalize_hook, post_event


FIXTURES = [
    {"session_id": "thr-fixture", "cwd": r"G:\code\SessionSprites", "hook_event_name": "UserPromptSubmit", "prompt": "private prompt"},
    {"session_id": "thr-fixture", "cwd": r"G:\code\SessionSprites", "hook_event_name": "PermissionRequest", "transcript_path": r"C:\private\rollout.jsonl"},
    {"session_id": "thr-fixture", "cwd": r"G:\code\SessionSprites", "hook_event_name": "Stop", "last_assistant_message": "private response"},
    {"session_id": "thr-fixture", "cwd": r"G:\code\SessionSprites", "hook_event_name": "SessionEnd", "reason": "logout"},
]


class Receiver(BaseHTTPRequestHandler):
    events: list[dict[str, object]] = []
    authorization = ""

    def do_POST(self) -> None:  # noqa: N802
        type(self).authorization = self.headers.get("Authorization", "")
        type(self).events.append(json.loads(self.rfile.read(int(self.headers["Content-Length"]))))
        self.send_response(200)
        self.send_header("Content-Length", "2")
        self.end_headers()
        self.wfile.write(b"{}")

    def log_message(self, _format: str, *args: object) -> None:
        pass


class DirectClientTest(unittest.TestCase):
    def test_transitions_limits_redaction_and_hook_merge(self) -> None:
        Receiver.events = []
        server = ThreadingHTTPServer(("127.0.0.1", 0), Receiver)
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        config = {"host": "127.0.0.1", "port": server.server_port, "token": "test-token-at-least-20-characters"}
        try:
            for fixture, expected in zip(FIXTURES, ("working", "attention", "done", "remove"), strict=True):
                event = normalize_hook("codex", "auto", fixture)
                self.assertEqual("remove" if event.get("remove") else event["state"], expected)
                post_event(event, config)
            encoded = json.dumps(Receiver.events)
            self.assertEqual(Receiver.authorization, "Bearer test-token-at-least-20-characters")
            self.assertNotIn("private prompt", encoded)
            self.assertNotIn("rollout.jsonl", encoded)
            self.assertNotIn("private response", encoded)
        finally:
            server.shutdown()
            server.server_close()
            thread.join(timeout=1)

        claude = extract_limits("claude", {"rate_limits": {"five_hour": {"used_percentage": 23.5}, "seven_day": {"used_percentage": 41.2}}})
        codex = extract_limits("codex", {"result": {"rateLimits": {"primary": {"usedPercent": 25, "windowDurationMins": 300}}}})
        self.assertEqual(claude, [{"label": "5h", "used": 24, "minutes": 300}, {"label": "7d", "used": 41, "minutes": 10080}])
        self.assertEqual(codex, [{"label": "5h", "used": 25, "minutes": 300}])

        first = normalize_hook("codex", "working", {"session_id": "one", "cwd": "/tmp/one"})
        second = normalize_hook("codex", "working", {"session_id": "two", "cwd": "/tmp/two"})
        self.assertNotEqual(first["id"], second["id"])

        settings: dict[str, object] = {"hooks": {"Stop": [{"hooks": [{"type": "command", "command": "keep-me"}]}]}, "statusLine": {"command": "keep-me"}}
        self.assertFalse(merge_settings(settings, "claude"))
        self.assertFalse(merge_settings(settings, "claude"))
        self.assertEqual(settings["statusLine"], {"command": "keep-me"})
        stop_groups = settings["hooks"]["Stop"]  # type: ignore[index]
        self.assertEqual(sum(len(group["hooks"]) for group in stop_groups), 2)


if __name__ == "__main__":
    unittest.main()
