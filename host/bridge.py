#!/usr/bin/env python3
"""Send redacted Codex/Claude status directly to the ESP32 display."""

from __future__ import annotations

import argparse
import getpass
import http.client
import json
import ntpath
import os
import queue
import shlex
import shutil
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

MAX_INPUT = 65536
MAX_EVENT = 2048
MAX_ROLLOUT_LINE = 65536
CONFIG_PATH = Path(__file__).with_name("client_config.json")
SOURCES = {"codex", "claude"}
STATES = {"idle", "working", "attention", "done", "error", "offline"}
EVENT_STATES = {
    "SessionStart": "idle",
    "UserPromptSubmit": "working",
    "PermissionRequest": "attention",
    "PostToolUse": "working",
    "PostToolBatch": "working",
    "Notification": "attention",
    "Stop": "done",
    "StopFailure": "error",
    "SessionEnd": "remove",
}
HOOK_EVENTS = {
    "codex": {
        "SessionStart": "startup|resume|clear|compact",
        "UserPromptSubmit": None,
        "PermissionRequest": None,
        "PostToolUse": None,
        "Stop": None,
        "SessionEnd": None,
    },
    "claude": {
        "SessionStart": "startup|resume|clear|compact|fork",
        "UserPromptSubmit": None,
        "PermissionRequest": None,
        "Notification": "permission_prompt",
        "PostToolBatch": None,
        "Stop": None,
        "StopFailure": None,
        "SessionEnd": None,
    },
}


def _text(value: object, limit: int, fallback: str = "") -> str:
    if not isinstance(value, str):
        return fallback
    value = "".join(ch if ch >= " " else "?" for ch in value.strip())
    return value[:limit] or fallback


def normalize_hook(source: str, state: str, payload: dict[str, object]) -> dict[str, object]:
    source = source.lower()
    if source not in SOURCES:
        raise ValueError("unsupported source")
    if state == "auto":
        state = EVENT_STATES.get(_text(payload.get("hook_event_name"), 32), "")
    if state not in STATES | {"remove"}:
        raise ValueError("unsupported state or hook event")
    session_id = _text(payload.get("session_id"), 64)
    if not session_id:
        raise ValueError("missing session_id")
    event: dict[str, object] = {
        "id": session_id,
        "source": source,
        "updated": int(time.time()),
    }
    if state == "remove":
        event["remove"] = True
        return event
    cwd = _text(payload.get("cwd"), 512)
    event.update({
        "project": _text(ntpath.basename(cwd.rstrip("/\\")), 24, "(unknown)"),
        "state": state,
    })
    return event


def _duration_label(minutes: int) -> str:
    if not minutes:
        return "quota"
    if minutes % 10080 == 0:
        return f"{minutes // 10080}w"
    if minutes % 1440 == 0:
        return f"{minutes // 1440}d"
    if minutes % 60 == 0:
        return f"{minutes // 60}h"
    return f"{minutes}m"


def _window(value: object, label: str = "") -> dict[str, int | str] | None:
    if not isinstance(value, dict):
        return None
    percent = value.get("used_percentage", value.get("usedPercent"))
    minutes = value.get("windowDurationMins", 0)
    if not isinstance(percent, (int, float)) or isinstance(percent, bool):
        return None
    if not isinstance(minutes, int) or isinstance(minutes, bool):
        minutes = 0
    minutes = max(0, min(65535, minutes))
    return {"label": _text(label, 8, _duration_label(minutes)), "used": max(0, min(100, round(percent))), "minutes": minutes}


def extract_limits(source: str, payload: dict[str, object]) -> list[dict[str, int | str]] | None:
    if source == "claude":
        rate = payload.get("rate_limits")
        if not isinstance(rate, dict):
            return None
        windows = [_window(rate.get("five_hour"), "5h"), _window(rate.get("seven_day"), "7d")]
        if windows[0]:
            windows[0]["minutes"] = 300
        if windows[1]:
            windows[1]["minutes"] = 10080
    else:
        result = payload.get("result")
        rate = None
        if isinstance(result, dict):
            by_id = result.get("rateLimitsByLimitId")
            if isinstance(by_id, dict):
                rate = by_id.get("codex")
            if not isinstance(rate, dict):
                rate = result.get("rateLimits")
        if not isinstance(rate, dict):
            return None
        windows = [_window(rate.get("primary")), _window(rate.get("secondary"))]
    return [window for window in windows if window][:3] or None


class _CodexAppServer:
    def __init__(self, timeout: float = 1.5):
        executable = shutil.which("codex")
        if not executable:
            raise OSError("codex executable not found")
        self.timeout = timeout
        self.next_id = 1
        self.lines: queue.Queue[str] = queue.Queue()
        self.process = subprocess.Popen(
            [executable, "app-server", "--stdio"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            text=True,
            encoding="utf-8",
            errors="replace",
            bufsize=1,
            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0),
        )
        if not self.process.stdin or not self.process.stdout:
            raise OSError("could not open Codex app-server pipes")

        def read_lines() -> None:
            assert self.process.stdout
            for line in self.process.stdout:
                self.lines.put(line)

        threading.Thread(target=read_lines, daemon=True).start()
        initialized = self.request(
            "initialize",
            {"clientInfo": {"name": "session_sprites", "title": "SessionSprites", "version": "0.1"}},
        )
        if not initialized:
            self.close()
            raise OSError("Codex app-server did not initialize")
        self.notify("initialized", {})

    def _send(self, message: dict[str, object]) -> None:
        assert self.process.stdin
        self.process.stdin.write(json.dumps(message, separators=(",", ":")) + "\n")
        self.process.stdin.flush()

    def notify(self, method: str, params: dict[str, object]) -> None:
        self._send({"method": method, "params": params})

    def request(self, method: str, params: dict[str, object] | None = None) -> dict[str, object] | None:
        request_id = self.next_id
        self.next_id += 1
        message: dict[str, object] = {"method": method, "id": request_id}
        if params is not None:
            message["params"] = params
        self._send(message)
        deadline = time.monotonic() + self.timeout
        while time.monotonic() < deadline:
            try:
                response = json.loads(self.lines.get(timeout=max(0.01, deadline - time.monotonic())))
            except (json.JSONDecodeError, queue.Empty):
                continue
            if isinstance(response, dict) and response.get("id") == request_id:
                return response
        return None

    def close(self) -> None:
        if self.process.poll() is None:
            self.process.terminate()
            try:
                self.process.wait(timeout=0.2)
            except subprocess.TimeoutExpired:
                self.process.kill()

    def __enter__(self) -> _CodexAppServer:
        return self

    def __exit__(self, *_args: object) -> None:
        self.close()


def codex_limits(timeout: float = 1.5) -> list[dict[str, int | str]] | None:
    try:
        with _CodexAppServer(timeout) as server:
            message = server.request("account/rateLimits/read")
            return extract_limits("codex", message) if message else None
    except (OSError, BrokenPipeError):
        return None


def _rollout_event(line: bytes, turn_id: str) -> str:
    try:
        record = json.loads(line)
    except (json.JSONDecodeError, UnicodeDecodeError):
        return ""
    payload = record.get("payload") if isinstance(record, dict) and record.get("type") == "event_msg" else None
    if not isinstance(payload, dict) or payload.get("turn_id") != turn_id:
        return ""
    return _text(payload.get("type"), 32)


def watch_codex_turn(session_id: str, turn_id: str, project: str, transcript_path: str, timeout: float = 21600) -> None:
    try:
        config = load_config()
        limits = codex_limits()
        if limits:
            try:
                post_event({"source": "codex", "limits": limits}, config)
            except Exception:
                pass

        path = Path(transcript_path)
        deadline = time.monotonic() + timeout
        while not path.is_file() and time.monotonic() < deadline:
            time.sleep(0.25)
        with path.open("rb") as rollout:
            rollout.seek(max(0, path.stat().st_size - MAX_ROLLOUT_LINE))
            if rollout.tell():
                rollout.readline(MAX_ROLLOUT_LINE + 1)
            while time.monotonic() < deadline:
                position = rollout.tell()
                line = rollout.readline(MAX_ROLLOUT_LINE + 1)
                if not line:
                    time.sleep(0.25)
                    continue
                if not line.endswith(b"\n"):
                    if len(line) <= MAX_ROLLOUT_LINE:
                        rollout.seek(position)
                        time.sleep(0.25)
                    else:
                        while line and not line.endswith(b"\n"):
                            line = rollout.readline(MAX_ROLLOUT_LINE + 1)
                    continue
                event_type = _rollout_event(line, turn_id)
                if event_type == "task_complete":
                    return
                if event_type == "turn_aborted":
                    event: dict[str, object] = {
                        "id": session_id,
                        "source": "codex",
                        "project": project,
                        "state": "idle",
                        "updated": int(time.time()),
                    }
                    limits = codex_limits()
                    if limits:
                        event["limits"] = limits
                    post_event(event, config)
                    return
    except Exception:
        pass


def _launch_codex_watcher(payload: dict[str, object], event: dict[str, object]) -> None:
    session_id = _text(payload.get("session_id"), 64)
    turn_id = _text(payload.get("turn_id"), 64)
    transcript_path = _text(payload.get("transcript_path"), 2048)
    project = _text(event.get("project"), 24, "(unknown)")
    if not session_id or not turn_id or not transcript_path:
        return
    kwargs: dict[str, object] = {
        "stdin": subprocess.DEVNULL,
        "stdout": subprocess.DEVNULL,
        "stderr": subprocess.DEVNULL,
        "close_fds": True,
    }
    if os.name == "nt":
        kwargs["creationflags"] = getattr(subprocess, "CREATE_NO_WINDOW", 0) | getattr(subprocess, "CREATE_NEW_PROCESS_GROUP", 0)
    else:
        kwargs["start_new_session"] = True
    subprocess.Popen(
        [sys.executable, str(Path(__file__).resolve()), "watch-codex", session_id, turn_id, project, transcript_path],
        **kwargs,
    )


def load_config(path: Path = CONFIG_PATH) -> dict[str, object]:
    raw = path.read_bytes()
    if len(raw) > MAX_EVENT:
        raise ValueError("client config too large")
    config = json.loads(raw)
    if not isinstance(config, dict):
        raise ValueError("invalid client config")
    host = _text(config.get("host"), 253)
    port = config.get("port")
    token = _text(config.get("token"), 128)
    if not host or type(port) is not int or not 1 <= port <= 65535 or len(token) < 20:
        raise ValueError("invalid client config")
    return {"host": host, "port": port, "token": token}


def post_event(event: dict[str, object], config: dict[str, object]) -> None:
    body = json.dumps(event, separators=(",", ":")).encode()
    if len(body) > MAX_EVENT:
        raise ValueError("event too large")
    connection = http.client.HTTPConnection(str(config["host"]), int(config["port"]), timeout=1.0)
    try:
        connection.request(
            "POST",
            "/event",
            body=body,
            headers={"Authorization": f"Bearer {config['token']}", "Content-Type": "application/json"},
        )
        response = connection.getresponse()
        response.read(128)
        if response.status != 200:
            raise OSError(f"display returned HTTP {response.status}")
    finally:
        connection.close()


def _read_stdin() -> dict[str, object]:
    raw = sys.stdin.buffer.read(MAX_INPUT + 1)
    if len(raw) > MAX_INPUT:
        raise ValueError("input too large")
    payload = json.loads(raw)
    if not isinstance(payload, dict):
        raise ValueError("expected object")
    return payload


def emit(source: str, state: str) -> None:
    try:
        payload = _read_stdin()
        event = normalize_hook(source, state, payload)
        if source == "codex" and event.get("state") in {"idle", "done"}:
            limits = codex_limits()
            if limits:
                event["limits"] = limits
        config = load_config()
        try:
            post_event(event, config)
        except Exception:
            pass
        if source == "codex" and event.get("state") == "working":
            _launch_codex_watcher(payload, event)
    except Exception:
        pass
    finally:
        print("{}")


def claude_statusline() -> None:
    line = "Claude"
    try:
        payload = _read_stdin()
        model = payload.get("model")
        if isinstance(model, dict):
            line = _text(model.get("display_name"), 20, line)
        parts = [f"[{line}]"]
        context = payload.get("context_window")
        used = context.get("used_percentage") if isinstance(context, dict) else None
        if isinstance(used, (int, float)) and not isinstance(used, bool):
            parts.append(f"ctx {max(0, min(100, round(used)))}%")
        limits = extract_limits("claude", payload)
        if limits:
            post_event({"source": "claude", "limits": limits}, load_config())
            parts.extend(f"{window['label']} {window['used']}%" for window in limits)
        line = " | ".join(parts)
    except Exception:
        pass
    print(line)


def configure() -> None:
    host = _text(input("Display host [session-sprites.local]: ").strip() or "session-sprites.local", 253)
    port_text = input("Display port [8765]: ").strip() or "8765"
    token = _text(getpass.getpass("Device event token: ").strip(), 128)
    config = {"host": host, "port": int(port_text), "token": token}
    # Validate the exact serialized values before saving the local secret.
    if not host or not 1 <= config["port"] <= 65535 or len(token) < 20:
        raise ValueError("invalid host, port, or token (token must be at least 20 characters)")
    _write_json(CONFIG_PATH, config)
    print(f"Saved {CONFIG_PATH}")


def _command(source: str, action: str = "emit", state: str = "auto") -> str:
    args = [str(Path(sys.executable).resolve()), str(Path(__file__).resolve()), action]
    if action == "emit":
        args += [source, state]
    else:
        args += [source]
    if os.name != "nt":
        return shlex.join(args)
    quoted = " ".join("'" + value.replace("'", "''").replace("\\", "/") + "'" for value in args)
    return f'powershell -NoProfile -Command "& {quoted}"'


def merge_settings(settings: dict[str, object], source: str, replace_statusline: bool = False) -> bool:
    hooks = settings.setdefault("hooks", {})
    if not isinstance(hooks, dict):
        raise ValueError("existing hooks setting is not an object")
    marker = str(Path(__file__).resolve()).replace("\\", "/")
    for event, matcher in HOOK_EVENTS[source].items():
        groups = hooks.setdefault(event, [])
        if not isinstance(groups, list):
            raise ValueError(f"existing {event} hooks setting is not an array")
        for group in groups:
            if isinstance(group, dict) and isinstance(group.get("hooks"), list):
                group["hooks"] = [
                    hook
                    for hook in group["hooks"]
                    if not (isinstance(hook, dict) and marker in str(hook.get("command", "")).replace("\\", "/"))
                ]
        groups[:] = [group for group in groups if not (isinstance(group, dict) and group.get("hooks") == [])]
        hook = {"type": "command", "command": _command(source), "timeout": 3}
        group: dict[str, object] = {"hooks": [hook]}
        if matcher:
            group["matcher"] = matcher
        groups.append(group)

    installed_statusline = False
    if source == "claude" and (replace_statusline or "statusLine" not in settings):
        settings["statusLine"] = {
            "type": "command",
            "command": _command("claude", "statusline"),
            "refreshInterval": 30,
        }
        installed_statusline = True
    return installed_statusline


def _write_json(path: Path, value: dict[str, object]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile("w", encoding="utf-8", dir=path.parent, delete=False) as temporary:
        temporary.write(json.dumps(value, indent=2) + "\n")
        temporary_path = Path(temporary.name)
    try:
        try:
            os.chmod(temporary_path, 0o600)
        except OSError:
            pass
        os.replace(temporary_path, path)
    finally:
        if temporary_path.exists():
            temporary_path.unlink()


def install(source: str, replace_statusline: bool = False) -> None:
    path = Path.home() / (".codex/hooks.json" if source == "codex" else ".claude/settings.json")
    if path.exists():
        raw = path.read_bytes()
        if len(raw) > 1024 * 1024:
            raise ValueError(f"refusing to edit unexpectedly large {path}")
        settings = json.loads(raw)
        if not isinstance(settings, dict):
            raise ValueError(f"{path} is not a JSON object")
    else:
        settings = {}
    installed_statusline = merge_settings(settings, source, replace_statusline)
    _write_json(path, settings)
    print(f"Installed {source} hooks in {path}")
    if source == "claude":
        print("Installed subscription/context status line." if installed_statusline else "Kept the existing Claude statusLine; hooks are installed but limit forwarding is unchanged.")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    emit_parser = commands.add_parser("emit", help="read one lifecycle hook from stdin")
    emit_parser.add_argument("source", choices=sorted(SOURCES))
    emit_parser.add_argument("state", choices=sorted(STATES | {"auto", "remove"}))
    status_parser = commands.add_parser("statusline", help="forward documented subscription limits")
    status_parser.add_argument("source", choices=["claude"])
    commands.add_parser("configure", help="save display address and event token")
    install_parser = commands.add_parser("install", help="merge global lifecycle hooks for this machine")
    install_parser.add_argument("source", choices=sorted(SOURCES))
    install_parser.add_argument("--replace-statusline", action="store_true")
    watch_parser = commands.add_parser("watch-codex", help="monitor one Codex turn (used by hooks)")
    watch_parser.add_argument("session_id")
    watch_parser.add_argument("turn_id")
    watch_parser.add_argument("project")
    watch_parser.add_argument("transcript_path")
    args = parser.parse_args(argv)
    if args.command == "emit":
        emit(args.source, args.state)
    elif args.command == "statusline":
        claude_statusline()
    elif args.command == "configure":
        configure()
    elif args.command == "watch-codex":
        watch_codex_turn(args.session_id, args.turn_id, args.project, args.transcript_path)
    else:
        install(args.source, args.replace_statusline)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
