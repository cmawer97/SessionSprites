#!/usr/bin/env python3
import io
import json
import threading
import unittest
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from unittest.mock import MagicMock, patch

import bridge
from bridge import _rollout_event, extract_limits, merge_settings, normalize_hook, post_event


FIXTURES = [
    {"session_id": "thr-fixture", "cwd": r"G:\code\SessionSprites", "hook_event_name": "UserPromptSubmit", "prompt": "private prompt"},
    {"session_id": "thr-fixture", "cwd": r"G:\code\SessionSprites", "hook_event_name": "PermissionRequest", "transcript_path": r"C:\private\rollout.jsonl"},
    {"session_id": "thr-fixture", "cwd": r"G:\code\SessionSprites", "hook_event_name": "PostToolUse", "tool_response": "private tool output"},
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
    def test_interrupted_codex_turn_returns_to_idle(self) -> None:
        record = json.dumps({"type": "event_msg", "payload": {"type": "turn_aborted", "turn_id": "turn"}}).encode() + b"\n"
        self.assertEqual(_rollout_event(record, "turn"), "turn_aborted")
        self.assertEqual(_rollout_event(record, "other"), "")
        contents = b'{"type":"response_item","private":"not forwarded"}\n' + record
        path = MagicMock()
        path.is_file.return_value = True
        path.stat.return_value.st_size = len(contents)
        path.open.return_value = io.BytesIO(contents)
        with (
            patch.object(bridge, "Path", return_value=path),
            patch.object(bridge, "load_config", return_value={"host": "display", "port": 8765, "token": "x" * 20}),
            patch.object(bridge, "codex_limits", return_value=[{"label": "1w", "used": 18, "minutes": 10080}]),
            patch.object(bridge, "post_event") as post,
        ):
            bridge.watch_codex_turn("thread", "turn", "project", "rollout.jsonl", 1)
        self.assertEqual(post.call_count, 2)
        event = post.call_args_list[-1].args[0]
        self.assertEqual(event["state"], "idle")
        self.assertEqual(event["limits"], [{"label": "1w", "used": 18, "minutes": 10080}])

    def test_transitions_limits_redaction_and_hook_merge(self) -> None:
        Receiver.events = []
        server = ThreadingHTTPServer(("127.0.0.1", 0), Receiver)
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        config = {"host": "127.0.0.1", "port": server.server_port, "token": "test-token-at-least-20-characters"}
        try:
            for fixture, expected in zip(FIXTURES, ("working", "attention", "working", "done", "remove"), strict=True):
                event = normalize_hook("codex", "auto", fixture)
                self.assertEqual("remove" if event.get("remove") else event["state"], expected)
                post_event(event, config)
            encoded = json.dumps(Receiver.events)
            self.assertEqual(Receiver.authorization, "Bearer test-token-at-least-20-characters")
            self.assertNotIn("private prompt", encoded)
            self.assertNotIn("rollout.jsonl", encoded)
            self.assertNotIn("private response", encoded)
            self.assertNotIn("private tool output", encoded)
        finally:
            server.shutdown()
            server.server_close()
            thread.join(timeout=1)

        claude = extract_limits("claude", {"rate_limits": {"five_hour": {"used_percentage": 23.5}, "seven_day": {"used_percentage": 41.2}}})
        codex = extract_limits("codex", {"result": {
            "rateLimits": {"primary": {"usedPercent": 99, "windowDurationMins": 300}},
            "rateLimitsByLimitId": {"codex": {
                "primary": {"usedPercent": 25, "windowDurationMins": 300},
                "secondary": {"usedPercent": 41, "windowDurationMins": 10080},
            }},
        }})
        self.assertEqual(claude, [{"label": "5h", "used": 24, "minutes": 300}, {"label": "7d", "used": 41, "minutes": 10080}])
        self.assertEqual(codex, [{"label": "5h", "used": 25, "minutes": 300}, {"label": "1w", "used": 41, "minutes": 10080}])

        claude_resumed = normalize_hook("claude", "auto", {
            "session_id": "claude-thread",
            "cwd": "/tmp/project",
            "hook_event_name": "PostToolBatch",
            "tool_calls": [{"tool_response": "private"}],
        })
        self.assertEqual(claude_resumed["state"], "working")
        self.assertNotIn("private", json.dumps(claude_resumed))

        working = {"session_id": "thread", "turn_id": "turn", "transcript_path": "/tmp/rollout.jsonl", "cwd": "/tmp/project", "hook_event_name": "UserPromptSubmit"}
        with (
            patch.object(bridge, "_read_stdin", return_value=working),
            patch.object(bridge, "load_config", return_value=config),
            patch.object(bridge, "post_event", side_effect=TimeoutError),
            patch.object(bridge, "_launch_codex_watcher") as launch,
            patch("builtins.print"),
        ):
            bridge.emit("codex", "auto")
        launch.assert_called_once()

        first = normalize_hook("codex", "working", {"session_id": "one", "cwd": "/tmp/one"})
        second = normalize_hook("codex", "working", {"session_id": "two", "cwd": "/tmp/two"})
        self.assertNotEqual(first["id"], second["id"])

        settings: dict[str, object] = {"hooks": {"Stop": [{"hooks": [{"type": "command", "command": "keep-me"}]}]}, "statusLine": {"command": "keep-me"}}
        self.assertFalse(merge_settings(settings, "claude"))
        self.assertFalse(merge_settings(settings, "claude"))
        self.assertEqual(settings["statusLine"], {"command": "keep-me"})
        stop_groups = settings["hooks"]["Stop"]  # type: ignore[index]
        self.assertEqual(sum(len(group["hooks"]) for group in stop_groups), 2)
        self.assertEqual(len(settings["hooks"]["PostToolBatch"]), 1)  # type: ignore[index]


if __name__ == "__main__":
    unittest.main()
