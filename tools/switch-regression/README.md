# Switch regression controls for 8db52b7

This builds a separate instrumented app from Git commit
`8db52b758a44a4b56b4d493391adb801f390bf21`. It does not replace the production
NRO or edit production sources. Logs and state use
`/switch/jellyfin_nx/regression-app`; the test NRO is
`/switch/jellyfin_nx/jellyfin_regression_app.nro`.

The generated source overlay adds authenticated test commands, scheduled main
thread actions, queue dispatch/poll logging, heartbeat snapshots, and an extra
test certificate. The local fixture has a CA and a separate server certificate;
the harness imports the CA's DER certificate into each native libnx TLS context
and records the import result. TLS certificate verification stays enabled. The production
request, queue, playback, download, persistence, and retry implementations run
unchanged apart from their isolated SD paths.

## Current fixture setup

Generated fixtures, private credentials, certificate and build artifacts are
under `build/hardware-tests/8db52b7-verification/`. Credentials and pairing keys
must remain there and must not be committed. The Jellyfin container is
`jellyfin-nx-8db52b7-test`, pinned by digest in `test-server/server-version.json`.
It contains generated music with distinct lyrics and three disposable videos.
The local HTTPS proxy uses `192.168.1.124:8443`; its private key stays on the host.

1. Start the test Jellyfin container and run `python tools/switch-regression/fixture_server.py`.
2. Build with `docker exec -w /workspace jellyfin-nx-playback-fix python3 tools/switch-regression/build_app.py`.
3. With Switch FTP running, run `python tools/switch-regression/control.py stage`.
4. Launch the separate test NRO with nxlink in application mode.
5. Run `python tools/switch-regression/run_music.py` for repeated starts/skips.
6. Pair a real phone from Settings before the phone-queue check. Run
   `python tools/switch-regression/run_queue.py` to stress the same authenticated
   command API. The stress driver is a host client; record the phone pairing
   separately. Do not describe host-generated commands as phone-generated.
7. Exit the app normally, enable FTP, and run
   `python tools/switch-regression/control.py capture run-label`.

`control.py status` reads live snapshots. `control.py command` accepts a JSON
command, including ordinary Play/Seek/Stop commands and authenticated Test
actions. Test actions are dispatched on the UI thread: download, play_offline,
seek, stop, delete, snapshot, schedule, boot_script, wireless, relaunch, quit,
interrupt_when_writing, unrelated_part, hold_poll, and show_pairing. The wireless
action records the service result and connection status: an unsuccessful radio
request does not prove a physical disconnect. Abrupt exit records actual partial
files and bytes already written; retrieve the SD directory before relaunch.

`control.py live run-label` retrieves authenticated live app/dispatch logs,
without returning saved accounts or pairing keys. `run_offline.py` downloads the
two test videos and schedules disconnect/play/seek/normal-stop/delete/offline
relaunch/reconnect. `run_interrupt.py` arms an abrupt exit after receiving 8 MiB
of the real interruption video. Both require inspecting the resulting evidence;
the drivers do not themselves declare those checks PASS.

The probe compiles a private copy of the pinned Aurore Switch wrapper with
`nifm:a` access for the physical Wi-Fi toggle. The checked-out submodule stays
unchanged. Relocating the SD directory also rebases the fixed path-length
offsets used by the original local-file whitelist; its single-filename
restriction stays intact.

## Collected results

The current report is
`build/hardware-tests/8db52b7-verification/report.txt` and `report.json`.
Five checks have passing hardware evidence. The offline-progress/deletion
check is blocked: its first attempt exposed the harness relocation error, and
FTP/NetLoader became unavailable before the corrected NRO could be installed.
Run only that full check next. The corrected build is ready locally, with its
hash in `automation/manifest.json`. Do not re-run passing checks without a new
reason. Test services were stopped; start the fixture container and local HTTPS
listener when resuming. The actual test server was Jellyfin 12.4.0 on firmware
22.5.0. Details and probe-exit qualifications are retained in the report.

The fixture server's mode file controls delayed lyrics, slow item requests,
download throttling, and failed offline progress POSTs. It logs request start/end
times and progress positions without authorization headers, tokens, or URL query
strings. Capture sanitizes the test token and pairing key from SD logs.

## Evidence gates

- Music PASS needs overlapping audio/lyrics request intervals, actual playback,
  correct per-track lyrics, and continuing UI ticks. The driver's completion
  alone does not prove request overlap.
- Queue PASS needs accepted HTTP 202 commands to match SD dispatches exactly
  once and in order, a poll with `incoming > room > 0`, and separate HTTP 429
  records. The driver only records receipts; it does not declare queue PASS.
- Offline PASS needs an actual disconnected session and offline relaunch,
  persistence after deletion and a failed sync, and both the server position and
  cleared pending state after success. A server 503 alone is not a physical
  disconnect.
- Cleanup PASS needs a real interrupted write and SD `.part` observation before
  startup, followed by removal with both sentinels intact.

Do not change assertions or label incomplete checks PASS. Source instrumentation
and real Switch execution are reported separately from the untouched production
build and host-only checks.
