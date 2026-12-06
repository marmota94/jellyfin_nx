#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Smoke-test the production Switch browser remote and actual playback controls.

Supply the pairing code through a private file, never a command-line argument.
The output contains playback measurements, never pairing codes or media metadata.
Jellyfin NX must be open, signed in, and have phone control enabled.
"""
import argparse
from datetime import datetime, timezone
import ipaddress
import json
import math
from pathlib import Path
import re
import sys
import time
from urllib.error import HTTPError, URLError
from urllib.parse import urlencode, urlsplit
from urllib.request import HTTPRedirectHandler, ProxyHandler, Request, build_opener


class Failure(Exception):
    """A deliberately sanitized diagnostic safe for the test report."""


class NoRedirect(HTTPRedirectHandler):
    def redirect_request(self, request, fp, code, message, headers, new_url):
        return None


class Remote:
    def __init__(self, address, key):
        self.address = address
        self.key = key
        self.opener = build_opener(ProxyHandler({}), NoRedirect)

    def request(self, path, data=None, *, authenticated=True):
        headers = {"Cache-Control": "no-store"}
        if authenticated:
            headers["Authorization"] = "Bearer " + self.key
        body = None
        if data is not None:
            body = json.dumps(data).encode()
            headers["Content-Type"] = "application/json"
        request = Request(self.address + path, data=body, headers=headers)
        try:
            with self.opener.open(request, timeout=12) as response:
                return response.status, response.read(1024 * 1024 + 1)
        except HTTPError as error:
            # URLs and bodies may contain media IDs. Do not copy them into errors.
            return error.code, b""
        except (URLError, TimeoutError, OSError):
            raise Failure("Could not reach the Switch remote") from None

    def json(self, path, data=None):
        status, body = self.request(path, data)
        if status not in (200, 202):
            raise Failure(f"Remote API returned HTTP {status}")
        try:
            return json.loads(body)
        except (ValueError, UnicodeError):
            raise Failure("Remote API returned invalid JSON") from None

    def status(self):
        status = self.json("/api/status")
        if not isinstance(status, dict) or not isinstance(status.get("title"), str):
            raise Failure("Playback status is missing expected fields")
        for name in ("position", "duration"):
            value = status.get(name)
            if isinstance(value, bool) or not isinstance(value, (float, int)) or not math.isfinite(value):
                raise Failure("Playback status has an invalid measurement")
        return status

    def command(self, name, **fields):
        return self.json("/api/command", {"command": name, **fields})


def snapshot(status):
    return {"active": bool(status.get("active")), "paused": bool(status.get("paused")),
            "position": round(status.get("position", 0), 3),
            "duration": round(status.get("duration", 0), 3)}


def wait_status(remote, predicate, description, *, timeout=40):
    deadline = time.monotonic() + timeout
    while True:
        state = remote.status()
        if predicate(state):
            return state
        if time.monotonic() >= deadline:
            raise Failure("Timed out waiting for " + description)
        time.sleep(1)


def library_priority(item):
    name = item.get("name", "").casefold()
    kind = item.get("type", "")
    if kind in ("Series", "Season"):
        return 0
    if any(term in name for term in ("tv", "series", "television", "televisión")):
        return 1
    if any(term in name for term in ("movie", "película")):
        return 2
    return 3


def select_media(remote, wanted=None):
    # Read only the catalog needed to find a title; no account/session enumeration.
    pending = [("", 0, 0)]
    visited = set()
    fallback = None
    requests = 0
    while pending and requests < 40:
        parent, start, depth = pending.pop()
        if (parent, start) in visited:
            continue
        visited.add((parent, start))
        path = "/api/browse?" + urlencode({"parent": parent, "search": "", "start": start})
        page = remote.json(path)
        requests += 1
        if not isinstance(page, dict) or not isinstance(page.get("items"), list):
            raise Failure("Catalog response is invalid")
        items = page["items"]
        for item in items:
            if not isinstance(item, dict):
                raise Failure("Catalog entry is invalid")
            if wanted is not None:
                if item.get("id") == wanted and item.get("playable"):
                    return item, requests
            elif item.get("playable"):
                if item.get("type") == "Episode":
                    return item, requests
                if item.get("type") in ("Movie", "Audio") and fallback is None:
                    fallback = item
        if items and start + len(items) < page.get("total", 0):
            pending.append((parent, start + 50, depth))
        if depth < 8:
            folders = sorted((item for item in items if item.get("folder")), key=library_priority)
            pending.extend((item["id"], 0, depth + 1) for item in reversed(folders))
    if fallback is not None and wanted is None:
        return fallback, requests
    raise Failure("No suitable playable item found within the bounded catalog traversal")


def advances(remote, title):
    first = remote.status()
    began = time.monotonic()
    deadline = began + 40
    while True:
        time.sleep(1)
        state = remote.status()
        if not state.get("active") or state.get("title") != title:
            raise Failure("Selected playback stopped before its position advanced")
        if time.monotonic() - began >= 2 and state["position"] >= first["position"] + 1:
            return state
        if time.monotonic() >= deadline:
            raise Failure("Playback position did not advance")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--address", required=True, help="http://Switch-IP:8080")
    parser.add_argument("--key-file", type=Path, required=True, help="Private file containing pairing code")
    parser.add_argument("--output", type=Path, required=True, help="Sanitized JSONL report")
    parser.add_argument("--item-id-file", type=Path, help="Optional private file selecting a catalog item")
    args = parser.parse_args()
    stage = "setup"
    started = False
    remote = None
    passed = False
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with args.output.open("w", encoding="utf-8") as report:
        def event(name, **fields):
            record = {"time": datetime.now(timezone.utc).isoformat(), "event": name, **fields}
            report.write(json.dumps(record, ensure_ascii=True) + "\n")
            report.flush()
            print(name, flush=True)

        try:
            address = urlsplit(args.address)
            if (address.scheme != "http" or address.username or address.password or
                    address.path not in ("", "/") or address.query or address.fragment or not address.port):
                raise Failure("Address must be an HTTP IPv4 address with an explicit port")
            try:
                ipaddress.IPv4Address(address.hostname)
            except ValueError:
                raise Failure("Address must use the Switch IPv4 address") from None
            key = args.key_file.read_text(encoding="utf-8").strip()
            if not re.fullmatch(r"[0-9a-fA-F]{32}", key):
                raise Failure("Pairing code file must contain exactly 32 hex characters")
            wanted = None
            if args.item_id_file:
                wanted = args.item_id_file.read_text(encoding="utf-8").strip()
                if not re.fullmatch(r"[A-Za-z0-9_.-]{1,128}", wanted) or wanted in (".", ".."):
                    raise Failure("Selected item file has an invalid ID")
            remote = Remote(args.address.rstrip("/"), key)

            stage = "public_page"
            code, body = remote.request("/", authenticated=False)
            if code != 200 or b"Jellyfin NX" not in body:
                raise Failure("Public remote page check failed")
            event(stage, http_status=code)

            stage = "pairing"
            code, _ = remote.request("/api/status", authenticated=False)
            if code != 401:
                raise Failure("Unauthenticated status was not rejected")
            state = remote.status()
            event(stage, unauthenticated_http_status=code, status=snapshot(state))

            stage = "browse"
            item, count = select_media(remote, wanted)
            title = item.get("name")
            if not isinstance(title, str) or not title or not isinstance(item.get("id"), str):
                raise Failure("Selected catalog entry is missing its name or ID")
            event(stage, media_type=item.get("type"), requests=count)

            stage = "play"
            started = True
            remote.command("Play", id=item["id"])
            wait_status(remote, lambda s: s.get("active") and s.get("title") == title, "selected playback")
            state = advances(remote, title)
            event(stage, status=snapshot(state))

            stage = "pause"
            remote.command("Pause")
            wait_status(remote, lambda s: s.get("active") and s.get("paused"), "pause")
            time.sleep(1)
            before = remote.status()
            time.sleep(2)
            state = remote.status()
            if (not state.get("paused") or not state.get("active") or
                    abs(state["position"] - before["position"]) > 0.75):
                raise Failure("Paused position did not remain stable")
            event(stage, status=snapshot(state), position_change=round(state["position"] - before["position"], 3))

            stage = "seek"
            duration = state["duration"]
            target = 30.0 if duration > 35 else 5.0
            if 0 < duration <= 7:
                target = max(0, duration / 2)
            if duration > 20 and abs(target - state["position"]) < 3:
                target = 15.0
            remote.command("Seek", seconds=target)
            state = wait_status(remote, lambda s: s.get("active") and s.get("paused") and
                                abs(s["position"] - target) <= 2, "seek position")
            event(stage, target=target, status=snapshot(state))

            stage = "resume"
            remote.command("Unpause")
            wait_status(remote, lambda s: s.get("active") and not s.get("paused"), "resume")
            state = advances(remote, title)
            event(stage, status=snapshot(state))

            stage = "stop"
            remote.command("Stop")
            state = wait_status(remote, lambda s: not s.get("active"), "stop")
            started = False
            event(stage, status=snapshot(state))
            passed = True
            event("passed")
        except Exception as error:
            # Never print repr(error): urllib errors include complete media URLs.
            diagnostic = str(error) if isinstance(error, Failure) else type(error).__name__
            event("failed", stage=stage, error=diagnostic)
        finally:
            if started and remote is not None:
                try:
                    remote.command("Stop")
                    state = wait_status(remote, lambda s: not s.get("active"), "cleanup stop")
                    event("cleanup_stop", status=snapshot(state))
                except Exception:
                    event("cleanup_stop_failed")
    return 0 if passed else 1


if __name__ == "__main__":
    sys.exit(main())
