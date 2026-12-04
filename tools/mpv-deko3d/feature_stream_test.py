#!/usr/bin/env python3
"""Drive the real Switch client through Jellyfin's remote-control API.

Session credentials and the established playback plan are read from private
files; evidence contains event names and playback state, without credentials,
server addresses, media IDs or titles. Run after enabling phone control and
starting the exact production artifact being tested.
"""
import argparse
import json
import ssl
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--session", required=True, type=Path)
    parser.add_argument("--plan", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--cycles", type=int, default=2)
    args = parser.parse_args()
    session = json.loads(args.session.read_text(encoding="utf-8"))
    plan = json.loads(args.plan.read_text(encoding="utf-8"))
    authorization = ('MediaBrowser Client="Jellyfin NX", Device="Nintendo Switch", DeviceId="'
                     + session["deviceId"] + '", Version="0.1.0", Token="' + session["token"] + '"')
    context = ssl.create_default_context()
    active = None

    def request(route, method="GET", query=None, body=None):
        if query:
            route += "?" + urllib.parse.urlencode(query)
        data = json.dumps(body).encode() if body is not None else b"" if method == "POST" else None
        req = urllib.request.Request(session["server"] + route, data=data, method=method,
                                     headers={"Authorization": authorization, "Content-Type": "application/json"})
        with urllib.request.urlopen(req, context=context, timeout=8) as response:
            data = response.read(2 * 1024 * 1024 + 1)
            if len(data) > 2 * 1024 * 1024:
                raise ValueError("Response limit")
            return json.loads(data) if data else None

    def state():
        rows = request("/Sessions", query={"deviceId": session["deviceId"]})
        return next((row for row in rows if row.get("Id") == active), {}) if active else next(
            (row for row in rows if row.get("SupportsMediaControl") and row.get("IsActive")), {})

    def wait(predicate, timeout=35):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            current = state()
            if current and predicate(current):
                return current
            time.sleep(1)
        raise TimeoutError("Playback confirmation timeout")

    def canonical(value):
        return value.replace("-", "").lower()

    args.output.parent.mkdir(parents=True, exist_ok=True)
    with args.output.open("w", encoding="utf-8", buffering=1) as evidence:
        def record(event, snapshot=None, **extra):
            row = {"event": event, **extra}
            if snapshot:
                playback = snapshot.get("PlayState") or {}
                row.update(position=playback.get("PositionTicks", 0) / 1e7,
                           paused=playback.get("IsPaused"), subtitles=playback.get("SubtitleStreamIndex"),
                           method=playback.get("PlayMethod"), can_seek=playback.get("CanSeek"))
            line = json.dumps(row)
            evidence.write(line + "\n")
            print(line, flush=True)

        try:
            ready = wait(lambda row: row.get("SupportsMediaControl"), timeout=120)
            active = ready["Id"]
            record("remote_ready", pass_check=True)
            for cycle, item in enumerate(plan[:max(1, min(args.cycles, 4))]):
                cue = max(0, float(item["subtitle_cue"]))
                route = "/Sessions/" + active
                # Jellyfin binds Play arguments from the query, not JSON.
                request(route + "/Playing", "POST", query={"playCommand": "PlayNow", "itemIds": item["id"],
                        "startPositionTicks": round(cue * 1e7), "subtitleStreamIndex": -1})
                current = wait(lambda row: canonical((row.get("NowPlayingItem") or {}).get("Id", "")) == canonical(item["id"])
                               and (row.get("PlayState") or {}).get("CanSeek"), timeout=60)
                record("stream_started", current, cycle=cycle, pass_check=True)
                request(route + "/Playing/Pause", "POST")
                current = wait(lambda row: (row.get("PlayState") or {}).get("IsPaused") is True)
                record("paused", current, cycle=cycle, pass_check=True)
                target = cue + 20
                request(route + "/Playing/Seek", "POST", query={"seekPositionTicks": round(target * 1e7)})
                current = wait(lambda row: abs((row.get("PlayState") or {}).get("PositionTicks", 0) / 1e7 - target) < 1.5)
                record("seek_forward_paused", current, cycle=cycle, pass_check=True)
                request(route + "/Playing/Unpause", "POST")
                current = wait(lambda row: (row.get("PlayState") or {}).get("IsPaused") is False)
                record("resumed", current, cycle=cycle, pass_check=True)
                index = int(item["subtitle_index"])
                request(route + "/Command", "POST", body={"Name": "SetSubtitleStreamIndex", "Arguments": {"Index": str(index)}})
                current = wait(lambda row: (row.get("PlayState") or {}).get("SubtitleStreamIndex") == index)
                record("subtitles_on", current, cycle=cycle, pass_check=True)
                target = cue + 3
                request(route + "/Playing/Seek", "POST", query={"seekPositionTicks": round(target * 1e7)})
                current = wait(lambda row: target - 1 <= (row.get("PlayState") or {}).get("PositionTicks", 0) / 1e7 <= target + 12)
                record("seek_backward", current, cycle=cycle, pass_check=True)
                request(route + "/Command", "POST", body={"Name": "SetSubtitleStreamIndex", "Arguments": {"Index": "-1"}})
                current = wait(lambda row: (row.get("PlayState") or {}).get("SubtitleStreamIndex") == -1)
                record("subtitles_off", current, cycle=cycle, pass_check=True)
                request(route + "/Playing/Stop", "POST")
                current = wait(lambda row: not row.get("NowPlayingItem"))
                record("stopped", current, cycle=cycle, pass_check=True)
            record("complete", pass_check=True)
            return 0
        except Exception as error:
            record("failed", pass_check=False, kind=type(error).__name__, status=getattr(error, "code", None))
            if active:
                try:
                    request("/Sessions/" + active + "/Playing/Stop", "POST")
                except Exception:
                    pass
            return 1


if __name__ == "__main__":
    raise SystemExit(main())
