#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Host persistence proof for the actual header-only Switch client state store."""
import json
import os
from pathlib import Path
import stat
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
PROGRAM = r'''
#include "client_state.hpp"
#include <cassert>
#include <limits>
#include <thread>
#include <vector>
using S = ClientState;
bool failFlush = false;
bool failInstall = false;
extern "C" int __real_fsync(int);
extern "C" int __real_rename(const char*, const char*);
extern "C" int __wrap_fsync(int fd) {
    if (failFlush) { errno = EIO; return -1; }
    return __real_fsync(fd);
}
extern "C" int __wrap_rename(const char* from, const char* to) {
    if (failInstall && std::string_view(from).ends_with(".tmp")) { errno = EIO; return -1; }
    return __real_rename(from, to);
}
template<class F> void rejected(F operation) {
    bool caught = false;
    try { operation(); } catch (const jellyfin::Error&) { caught = true; }
    assert(caught);
}
int main(int argc, char** argv) {
    assert(argc == 2);
    const jellyfin::Session a{"https://media.example", "device", "alice", "secret-token"};
    const jellyfin::Session b{"https://media.example", "device", "bob", "other-token"};
    jellyfin::Item item; item.id = "video-1"; item.name = "Offline video"; item.runtimeSeconds = 120;
    const std::string mode = argv[1];
    if (mode == "create") {
        assert(S::accounts().empty());
        S::remember({a, "Alice"}); S::remember({b, "Bob"}); S::remember({a, "Alice updated"});
        assert(S::accounts().size() == 2 && S::accounts().back().username == "Alice updated");
        S::setDelay(a, item.id, -1.5); assert(S::delay(a, item.id) == -1.5 && S::delay(b, item.id) == 0);
        S::registerDownload(a, item, "sdmc:/switch/jellyfin_nx/downloads/test.mp4");
        assert(S::offline("test.mp4")["itemId"] == item.id);
        rejected([&]{ S::registerDownload(b, item, "test.mp4"); });
        rejected([&]{ S::setPosition("test.mp4", std::numeric_limits<double>::quiet_NaN(), false); });
        rejected([&]{ S::setDelay(a, item.id, 601); });
        rejected([&]{ S::offline(".."); });
        S::setPosition("test.mp4", 30, false);
        auto update = S::pending(a).at(0);
        assert(S::pending(b).empty());
        S::setPosition("test.mp4", 50, false); S::markSynced(update);
        assert(!S::pending(a).empty());
        S::setPosition("test.mp4", 30, true); S::markSynced(update);
        assert(!S::pending(a).empty()); // same position, newer played/revision
        S::markSynced(S::pending(a).at(0));
        assert(S::pending(a).empty()); S::setPosition("test.mp4", 200, true);
        assert(S::offline("test.mp4")["position"] == 120);
    } else if (mode == "verify") {
        assert(S::accounts().size() == 2);
        assert(S::delay(a, item.id) == -1.5);
        const auto pending = S::pending(a); assert(pending.size() == 1);
        assert(pending[0]["position"] == 120 && pending[0]["played"] == true);
    } else if (mode == "fail-flush" || mode == "fail-install") {
        failFlush = mode == "fail-flush";
        failInstall = mode == "fail-install";
        rejected([&]{ S::setDelay(a, item.id, 2); });
    } else if (mode == "concurrent") {
        std::vector<std::thread> threads;
        for (int worker = 0; worker < 4; ++worker) threads.emplace_back([&, worker] {
            for (int n = 0; n < 8; ++n) S::setDelay(a, "worker-" + std::to_string(worker) + "-" + std::to_string(n), n);
        });
        for (auto& thread : threads) thread.join();
        for (int worker = 0; worker < 4; ++worker)
            for (int n = 0; n < 8; ++n) assert(S::delay(a, "worker-" + std::to_string(worker) + "-" + std::to_string(n)) == n);
    } else if (mode == "delete") {
        const auto old = S::pending(a).at(0);
        S::eraseDownload("test.mp4");
        assert(S::offline("test.mp4").empty() && S::pending(a).at(0) == old);
        S::registerDownload(a, item, "test.mp4");
        assert(S::offline("test.mp4") == old);
        S::setPosition("test.mp4", 120, false);
        S::eraseDownload("test.mp4"); assert(S::offline("test.mp4").empty());
        S::markSynced(old);
        assert(S::pending(a).size() == 1 && S::pending(a).at(0)["played"] == false);
        S::registerDownload(b, item, "test.mp4");
        const auto pendingRevision = S::pending(a).at(0)["revision"].get<std::uint64_t>();
        for (std::uint64_t revision = 0; revision < pendingRevision; ++revision)
            S::setPosition("test.mp4", 120, false);
    } else if (mode == "acknowledge") {
        const auto queued = S::pending(a);
        assert(queued.size() == 1 && queued.at(0)["position"] == 120 && queued.at(0)["played"] == false);
        S::markSynced(queued.at(0));
        assert(S::pending(a).empty() && S::pending(b).at(0)["revision"] == queued.at(0)["revision"]);
        S::markSynced(S::pending(b).at(0));
        S::eraseDownload("test.mp4");
        assert(S::offline("test.mp4").empty() && S::pending(b).empty());
    } else if (mode == "forget") {
        S::forgetAccount(a); assert(S::accounts().size() == 1);
        for (int n = 0; n < 12; ++n) { auto account = a; account.userId = "u" + std::to_string(n); S::remember({account, "User"}); }
        assert(S::accounts().size() == 8 && S::accounts().front().session.userId == "u4");
    } else if (mode == "limit") {
        rejected([&]{ S::setDelay(a, "overflow", 2); });
    } else if (mode == "damaged") {
        rejected([&]{ S::accounts(); });
    } else assert(false);
}
'''


def main():
    with tempfile.TemporaryDirectory(prefix="jellyfin-state-test-") as directory:
        work = Path(directory)
        state_root = work / "state"
        source, binary = work / "probe.cpp", work / "probe"
        source.write_text(PROGRAM, encoding="utf-8")
        subprocess.run([os.environ.get("CXX", "c++"), "-std=c++23", "-Wall", "-Wextra", "-Werror", "-pthread",
                        f'-DCLIENT_STATE_ROOT="{state_root.as_posix()}"', "-I", str(ROOT / "source"),
                        "-I", str(ROOT / "vendor/aurore/library/include/aurore/extern"),
                        str(source), "-Wl,--wrap=fsync", "-Wl,--wrap=rename", "-o", str(binary)], check=True)
        def run(mode):
            subprocess.run([str(binary), mode], check=True)
        run("create")
        path = state_root / "client-state.json"
        pristine = path.read_bytes()
        assert "password" not in path.read_text()
        if os.name != "nt":
            assert stat.S_IMODE(path.stat().st_mode) == 0o600
        run("verify")  # a fresh process reads the saved state
        legacy = json.loads(pristine)
        del legacy["deletedDownloads"]
        path.write_text(json.dumps(legacy))
        run("verify")
        backup = state_root / "client-state.json.bak"
        temporary = state_root / "client-state.json.tmp"
        backup.write_bytes(pristine)
        path.write_text("{broken")
        run("verify")
        run("fail-install")
        run("verify")
        path.unlink()
        temporary.write_bytes(pristine)
        run("verify")  # interrupted first save has only its complete temp file
        run("fail-flush")
        run("verify")
        path.unlink()
        temporary.write_bytes(pristine)
        run("verify")
        path.write_bytes(pristine)
        temporary.unlink()
        run("concurrent")
        run("delete")
        run("acknowledge")
        run("forget")
        assert not backup.exists() and not temporary.exists()
        before = json.loads(pristine)
        before["delays"] = [{"server": "https://media.example", "userId": "alice", "itemId": str(i), "seconds": 1} for i in range(2047)]
        path.write_text(json.dumps(before))  # 2047 delays plus one download
        limited = path.read_bytes()
        run("limit")
        assert path.read_bytes() == limited
        path.write_bytes(b"x" * (2 * 1024 * 1024 + 1))
        run("damaged")
        path.write_text('{"version": 1, "accounts": "bad"}')
        run("damaged")
    print("Client state tests passed: persistence, identity isolation, revisions, concurrent updates, recovery, permissions and bounds.")


if __name__ == "__main__":
    main()
