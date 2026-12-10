#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the real LAN HTTP listener with a deterministic Jellyfin catalog.

Run in the devkitPro container: python3 tests/test_local_remote.py.
The API fixtures keep this test independent of a live server or account.
"""
import http.client
import json
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import time
from urllib.parse import urlsplit

ROOT = Path(__file__).resolve().parents[1]
KEY = "0123456789abcdef0123456789abcdef"
SECRET = "private-jellyfin-token-never-send-to-phone"

RUNNER = r'''
#include "local_remote.hpp"
#include <cassert>
#include <chrono>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
using Json = nlohmann::json;
namespace jellyfin {
static std::atomic<bool> blockedCatalog{false};
static Item entry(std::string id, std::string name, std::string type, bool folder = false) {
    Item item; item.id = std::move(id); item.name = std::move(name);
    item.type = std::move(type); item.folder = folder; return item;
}
static void check(const Session& session) {
    assert(session.token == "private-jellyfin-token-never-send-to-phone");
    assert(session.userId == "user");
}
Page libraries(const Session& session, const std::atomic<bool>* cancelled) {
    check(session); assert(cancelled && !cancelled->load());
    auto library = entry("library", "TV Library", "CollectionFolder", true);
    library.collection = "tvshows";
    return {{library,
             entry("playlist", "My playlist", "Playlist", true)}, 2};
}
std::vector<Item> resumeItems(const Session& session, int limit, const std::atomic<bool>* cancelled) {
    check(session); assert(limit == 10 && cancelled && !cancelled->load());
    auto episode = entry("episode", "Episode <1> & \"two\"", "Episode");
    episode.episodeNumber = 3;
    return {episode};
}
Item itemById(const Session& session, const std::string& id, const std::atomic<bool>* cancelled) {
    check(session); assert(cancelled && !cancelled->load());
    return entry(id, id, id == "playlist" ? "Playlist" : "Folder", true);
}
Page children(const Session& session, const std::string& parent, int start, int limit,
              const std::string& search, Sort, const std::atomic<bool>* cancelled) {
    check(session); assert(cancelled && !cancelled->load());
    assert(start == 0 && limit == 50 && search.empty());
    if (parent == "blocked") {
        blockedCatalog = true;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!cancelled->load() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        assert(cancelled->load());
        throw Error("Cancelled blocked fixture catalog");
    }
    if (parent == "library") return {{entry("series", "A series", "Series")}, 1};
    if (parent == "series") return {{entry("season", "Season 1", "Season")}, 1};
    if (parent == "season") return {resumeItems(session, 10, cancelled), 1};
    throw Error("fixture backend failure contains private-jellyfin-token-never-send-to-phone");
}
Page playlistTracks(const Session& session, const std::string& id, int start, int limit,
                    const std::atomic<bool>* cancelled) {
    check(session); assert(cancelled && !cancelled->load());
    assert(id == "playlist" && start == 0 && limit == 50);
    return {{entry("track", "A song", "Audio")}, 1};
}
Page searchAll(const Session& session, int start, int limit, const std::string& search, Sort,
               const std::atomic<bool>* cancelled) {
    check(session); assert(cancelled && !cancelled->load());
    assert(limit == 50 && search == "space & stars");
    Page page; page.total = 51;
    for (int i = start; i < std::min(start + limit, page.total); ++i)
        page.items.push_back(entry("episode-" + std::to_string(i), "Search episode", "Episode"));
    return page;
}
}
int main() {
    const auto start = [] { return std::make_unique<jellyfin::LocalRemote>(
        jellyfin::Session{"https://private-server.invalid", "device", "user",
                          "private-jellyfin-token-never-send-to-phone"},
        "0123456789abcdef0123456789abcdef", 0); };
    auto remote = start();
    remote->setStatus({{"active", true}, {"title", "An episode"}, {"position", 12.5}, {"paused", false}});
    assert(remote->pairingKey() == "0123456789abcdef0123456789abcdef");
    assert(remote->pairingUrl() == remote->address() + "/#pair=" + remote->pairingKey());
    std::cout << Json{{"address", remote->address()}}.dump() << std::endl;
    std::string line;
    while (std::getline(std::cin, line)) {
        if (line == "poll") std::cout << Json(remote->poll(64)).dump() << std::endl;
        else if (line.starts_with("poll ")) std::cout << Json(remote->poll(std::stoul(line.substr(5)))).dump() << std::endl;
        else if (line == "blocked") std::cout << Json{{"blocked", jellyfin::blockedCatalog.load()}}.dump() << std::endl;
        else if (line == "start") {
            assert(!remote); remote = start();
            std::cout << Json{{"address", remote->address()}}.dump() << std::endl;
        }
        else if (line == "quit" || line == "stop") {
            auto began = std::chrono::steady_clock::now(); remote.reset();
            auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - began).count();
            std::cout << Json{{"stoppedMs", elapsed}}.dump() << std::endl;
            if (line == "quit") return 0;
        }
    }
}
'''


def main():
    with tempfile.TemporaryDirectory() as directory:
        work = Path(directory)
        runner = work / "runner.cpp"
        runner.write_text(RUNNER)
        binary = work / "local_remote_test"
        subprocess.run([
            os.environ.get("CXX", "c++"), "-std=c++23", "-pthread", "-Wall", "-Wextra", "-Werror",
            "-Isource", "-Ivendor/aurore/library/include/aurore/extern",
            str(runner), "source/local_remote.cpp", "-o", str(binary),
        ], check=True, cwd=ROOT)
        process = subprocess.Popen([str(binary)], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                   stderr=subprocess.PIPE, text=True, bufsize=1)
        try:
            line = process.stdout.readline()
            assert line, process.stderr.read()
            address = json.loads(line)["address"]
            parts = urlsplit(address)
            assert parts.hostname == "127.0.0.1" and parts.port > 0, address
            host = f"127.0.0.1:{parts.port}"

            def control(command):
                process.stdin.write(command + "\n")
                process.stdin.flush()
                return json.loads(process.stdout.readline())

            def request(path, data=None, *, method=None, auth=KEY, headers=None, body=None):
                connection = http.client.HTTPConnection("127.0.0.1", parts.port, timeout=5)
                request_headers = {"Host": host}
                if auth is not None:
                    request_headers["Authorization"] = "Bearer " + auth
                if data is not None:
                    body = json.dumps(data)
                    request_headers["Content-Type"] = "application/json"
                request_headers.update(headers or {})
                try:
                    connection.request(method or ("POST" if body is not None else "GET"), path,
                                       body=body, headers=request_headers)
                    response = connection.getresponse()
                    payload = response.read()
                    assert SECRET.encode() not in payload
                    return response.status, payload, dict(response.getheaders())
                finally:
                    connection.close()

            def document(path):
                status, payload, _ = request(path)
                assert status == 200, (status, payload)
                return json.loads(payload)

            def raw(data):
                with socket.create_connection(("127.0.0.1", parts.port), timeout=5) as sock:
                    sock.sendall(data)
                    sock.shutdown(socket.SHUT_WR)
                    response = sock.recv(4096)
                assert SECRET.encode() not in response
                return response

            status, page, headers = request("/", auth=None)
            assert status == 200
            assert b"Jellyfin NX" in page and b"/api/command" in page
            assert KEY.encode() not in page and b"private-server.invalid" not in page
            assert "no-store" in headers.get("Cache-Control", "")
            assert headers.get("X-Content-Type-Options") == "nosniff"
            assert "default-src 'self'" in headers.get("Content-Security-Policy", "")
            for auth in (None, "wrong", KEY + "x"):
                assert request("/api/status", auth=auth)[0] == 401
            assert document("/api/status") == {
                "active": True, "title": "An episode", "position": 12.5, "paused": False,
            }
            assert request("/api/status", headers={"Host": "rebind.invalid:" + str(parts.port)})[0] in (400, 403)
            assert request("/api/status", headers={"Origin": "https://attacker.invalid"})[0] == 403
            assert request("/api/status", headers={"Origin": address})[0] == 200
            assert request("/api/status", method="OPTIONS", auth=None)[0] != 200

            libraries = document("/api/browse?parent=&search=&start=0")
            assert libraries["total"] == 2 and libraries["items"][0]["id"] == "library"
            assert libraries["items"][0]["collectionType"] == "tvshows"
            for parent, child in (("library", "series"), ("series", "season"), ("season", "episode")):
                item = document(f"/api/browse?parent={parent}&search=&start=0")["items"][0]
                assert item["id"] == child
                assert item["folder"] == (child != "episode")
                if child == "episode":
                    assert item["episodeNumber"] == 3
            resume = document("/api/browse?resume=1")
            assert resume["total"] == 1 and resume["items"] == [item]
            playlist = document("/api/browse?parent=playlist&search=&start=0")
            assert playlist["items"][0]["id"] == "track"
            search = document("/api/browse?parent=&search=space%20%26%20stars&start=0")
            assert search["total"] == 51 and len(search["items"]) == 50
            search = document("/api/browse?parent=&search=space%20%26%20stars&start=50")
            assert [item["id"] for item in search["items"]] == ["episode-50"]
            assert "episodeNumber" not in search["items"][0]
            status, payload, _ = request("/api/browse?parent=broken&start=0")
            assert status >= 400 and SECRET.encode() not in payload
            for path in ("/api/browse?start=-1", "/api/browse?start=1x", "/api/browse?start=1000001",
                         "/api/browse?parent=..", "/api/browse?parent=%2Fetc", "/api/browse?search=%ZZ",
                         "/api/browse?resume=1&parent=season", "/api/browse?resume=2"):
                assert request(path)[0] == 400, path

            assert control("poll") == []
            for data in ({"command": "Play", "id": "episode"}, {"command": "PlayPause"},
                         {"command": "Seek", "seconds": 42.5}, {"command": "Stop"}):
                assert request("/api/command", data)[0] in (200, 202, 204)
            messages = control("poll")
            assert messages[0]["MessageType"] == "Play"
            assert messages[0]["Data"]["ItemIds"] == ["episode"]
            assert messages[0]["Data"]["PlayCommand"] == "PlayNow"
            assert [message["Data"]["Command"] for message in messages[1:]] == ["PlayPause", "Seek", "Stop"]
            assert messages[2]["Data"]["SeekPositionTicks"] == 425000000
            assert all(message["MessageType"] == "Playstate" for message in messages[1:])

            for name, index in (("SetAudioStreamIndex", 0), ("SetSubtitleStreamIndex", -1)):
                assert request("/api/command", {"command": name, "id": "episode", "index": index})[0] == 202
                assert control("poll") == [{"MessageType": "GeneralCommand", "Data": {
                    "Name": name, "ExpectedItemId": "episode", "Arguments": {"Index": str(index)},
                }}]
            assert request("/api/command", {"command": "Resume", "id": "episode"})[0] == 202
            assert control("poll") == [{"MessageType": "Play", "Data": {
                "ItemIds": ["episode"], "PlayCommand": "PlayNow", "ResumeFromBookmark": True,
            }}]

            for data in ({"command": "Delete"}, {"command": "Play", "id": "../bad"},
                         {"command": "Play"}, {"command": "Seek", "seconds": -1},
                         {"command": "Seek", "seconds": "42"}, {"command": "Seek", "seconds": 360000},
                         {"command": "Play", "id": ["episode"]}, {"command": "Resume"},
                         {"command": "SetAudioStreamIndex", "id": "episode", "index": -1},
                         {"command": "SetSubtitleStreamIndex", "id": "episode", "index": 1.5},
                         {"command": "SetAudioStreamIndex", "id": "episode", "index": 2**64 - 1},
                         {"command": "SetSubtitleStreamIndex", "index": 0}, []):
                assert request("/api/command", data)[0] == 400, data
            assert request("/api/command", {"command": "Stop"}, auth=None)[0] == 401
            assert request("/api/command", body="{bad json")[0] == 400
            assert request("/api/command", body="x" * 5000)[0] in (400, 413)
            assert request("/api/command", method="GET")[0] in (404, 405)
            assert request("/missing")[0] == 404
            framing = (f"POST /api/command HTTP/1.1\r\nHost: {host}\r\nAuthorization: Bearer {KEY}\r\n"
                       "Content-Length: 0\r\nContent-Length: 2\r\n\r\n{}").encode()
            assert b" 400 " in raw(framing)
            transfer = (f"POST /api/command HTTP/1.1\r\nHost: {host}\r\nAuthorization: Bearer {KEY}\r\n"
                        "Transfer-Encoding: chunked\r\n\r\n0\r\n\r\n").encode()
            assert b" 400 " in raw(transfer)
            assert control("poll") == [], "Rejected requests must not become playback commands"

            for seconds in range(64):
                assert request("/api/command", {"command": "Seek", "seconds": seconds})[0] == 202
            assert control("poll 0") == []
            assert request("/api/command", {"command": "Stop"})[0] in (429, 503)
            assert [message["Data"]["SeekPositionTicks"] for message in control("poll 1")] == [0]
            assert request("/api/command", {"command": "Seek", "seconds": 64})[0] == 202
            assert [message["Data"]["SeekPositionTicks"] for message in control("poll")] == [
                seconds * 10_000_000 for seconds in range(1, 65)
            ]
            assert control("poll") == []

            idle = socket.create_connection(("127.0.0.1", parts.port), timeout=5)
            try:
                idle.sendall(b"GET / HTTP/1.1\r\n")
                time.sleep(0.05)
                stopped = control("stop")
                assert stopped["stoppedMs"] < 1000, stopped
            finally:
                idle.close()
            with socket.socket() as probe:
                probe.settimeout(1)
                assert probe.connect_ex(("127.0.0.1", parts.port)) != 0, "Idle listener survived shutdown"

            # Restart and stop while an upstream catalog call is genuinely in flight.
            # The fixture will not return until the LocalRemote stop flag reaches it.
            address = control("start")["address"]
            parts = urlsplit(address)
            host = f"127.0.0.1:{parts.port}"
            blocked = socket.create_connection(("127.0.0.1", parts.port), timeout=5)
            try:
                blocked.sendall((f"GET /api/browse?parent=blocked HTTP/1.1\r\nHost: {host}\r\n"
                                 f"Authorization: Bearer {KEY}\r\n\r\n").encode())
                deadline = time.monotonic() + 2
                while not control("blocked")["blocked"]:
                    assert time.monotonic() < deadline, "Catalog request never reached blocked fixture"
                    time.sleep(0.01)
                stopped = control("quit")
                assert stopped["stoppedMs"] < 1000, stopped
            finally:
                blocked.close()
            process.wait(timeout=3)
            assert process.returncode == 0, process.stderr.read()
            with socket.socket() as probe:
                probe.settimeout(1)
                assert probe.connect_ex(("127.0.0.1", parts.port)) != 0, "Listener survived shutdown"
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=3)
    print("LAN remote HTTP, pairing, catalog, commands, framing, queue limits and cancellation/shutdown checks passed.")


if __name__ == "__main__":
    main()
