#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the actual remote transport against a local authenticated TLS server.

Run in the SDK container: python3 tests/test_remote_control.py. The host links
OpenSSL-backed ABI shims for the SDK's two crypto helpers and randomGet; source
transport/framing/authentication/cancellation code is compiled without edits.
"""
import base64
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import shlex
import socket
import ssl
import struct
import subprocess
import tempfile
from threading import Thread
import time

ROOT = Path(__file__).resolve().parents[1]

RUNNER = r'''
#include "remote_control.hpp"
#include <curl/curl.h>
#include <cassert>
#include <chrono>
#include <thread>
int main(int, char** argv) {
    assert(curl_global_init(CURL_GLOBAL_DEFAULT)==CURLE_OK);
    const int expected=std::stoi(argv[2]);
    std::size_t count=0;
    auto stopped=std::chrono::steady_clock::now();
    {
        jellyfin::RemoteControl remote({argv[1],"device","user","token"});
        for(int i=0;i<70;++i) {
            for(auto& message:remote.poll()) {
                assert(message.is_object());
                assert(message["MessageType"]=="Playstate" ||
                       message["MessageType"]=="GeneralCommand" || message["MessageType"]=="Play");
                ++count;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        assert(count==static_cast<std::size_t>(expected));
        stopped=std::chrono::steady_clock::now();
    }
    assert(std::chrono::steady_clock::now()-stopped<std::chrono::milliseconds(500));
    bool rejected=false;
    try {jellyfin::RemoteControl bad({"http://localhost","device","user","token"});}
    catch(const jellyfin::Error&) {rejected=true;}
    assert(rejected);
}
'''

SHIM = r'''
#include <mbedtls/base64.h>
#include <mbedtls/sha1.h>
extern "C" unsigned char* SHA1(const unsigned char*,size_t,unsigned char*);
extern "C" int EVP_EncodeBlock(unsigned char*,const unsigned char*,int);
extern "C" int RAND_bytes(unsigned char*,int);
extern "C" int mbedtls_sha1_ret(const unsigned char* p,size_t n,unsigned char out[20]) {
    return SHA1(p,n,out)?0:-1;
}
extern "C" int mbedtls_base64_encode(unsigned char* d,size_t n,size_t* o,const unsigned char* s,size_t z) {
    *o=4*((z+2)/3);if(n<*o+1)return -1;EVP_EncodeBlock(d,s,static_cast<int>(z));return 0;
}
extern "C" void randomGet(void* p,size_t n) {if(RAND_bytes(static_cast<unsigned char*>(p),n)!=1)std::terminate();}
'''


def frame(opcode, payload=b"", final=True):
    if isinstance(payload, str):
        payload = payload.encode()
    size = len(payload)
    length = (bytes([size]) if size < 126 else b"\x7e" + struct.pack("!H", size)
              if size < 65536 else b"\x7f" + struct.pack("!Q", size))
    return bytes([(128 if final else 0) | opcode]) + length + payload


class RemoteServer(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *_args):
        pass

    def handle(self):
        try:
            super().handle()
        except (BrokenPipeError, ConnectionResetError, ssl.SSLError):
            pass

    def check_auth(self):
        auth = self.headers.get("Authorization", "")
        assert 'Token="token"' in auth and 'DeviceId="device"' in auth
        assert "api_key=" not in self.path

    def do_POST(self):
        self.check_auth()
        mode = self.path.split("/")[1]
        assert self.path == f"/{mode}/Sessions/Capabilities/Full"
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        assert body == {"PlayableMediaTypes": ["Video", "Audio"],
                        "SupportedCommands": ["SetAudioStreamIndex", "SetSubtitleStreamIndex"],
                        "SupportsMediaControl": True, "SupportsPersistentIdentifier": True}
        self.server.capabilities.add(mode)
        self.send_response(204)
        self.end_headers()

    def do_GET(self):
        self.check_auth()
        mode = self.path.split("/")[1]
        assert self.path == f"/{mode}/socket"
        self.server.connected.add(mode)
        if mode == "silent":
            # Stop during a pending HTTP upgrade, without waiting for its timeout.
            self.connection.settimeout(2)
            assert self.connection.recv(1) == b""
            self.server.closed.add(mode)
            return
        key = self.headers["Sec-WebSocket-Key"]
        assert len(base64.b64decode(key)) == 16
        accept = base64.b64encode(hashlib.sha1(
            (key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()).decode()
        self.send_response(101)
        self.send_header("Upgrade", "websocket")
        self.send_header("Connection", "Upgrade")
        self.send_header("Sec-WebSocket-Accept", "invalid" if mode == "badaccept" else accept)
        self.end_headers()
        command = frame(1, '{"MessageType":"Playstate","Data":{"Command":"Pause"}}')
        if mode == "good":
            data = (frame(1, '{"MessageType":"ForceKeepAlive","Data":60}') +
                    frame(1, '{"MessageType":"Playstate",', False) + frame(9, "hello") +
                    frame(0, '"Data":{"Command":"Pause"}}') +
                    frame(1, '{"MessageType":"GeneralCommand","Data":{"Name":"SetSubtitleStreamIndex"}}') +
                    frame(1, '{"MessageType":"Play","Data":{"ItemIds":["item"]}}'))
        elif mode == "masked":
            data = b"\x81\x80\0\0\0\0" + command
        elif mode == "oversize":
            data = b"\x81\x7f" + struct.pack("!Q", 256 * 1024 + 1) + command
        elif mode == "fragment":
            data = frame(1, b"x" * (128 * 1024), False) + frame(0, b"y" * (128 * 1024 + 1)) + command
        elif mode == "queue":
            data = command * 65
        else:
            data = b""
        if data:
            self.connection.sendall(data)
        self.connection.settimeout(2)

        def exact(size):
            output = b""
            while len(output) < size:
                chunk = self.connection.recv(size - len(output))
                if not chunk:
                    raise EOFError
                output += chunk
            return output

        try:
            while True:
                header = exact(2)
                assert header[1] & 128, "Client frames must be masked"
                size = header[1] & 127
                if size == 126:
                    size = struct.unpack("!H", exact(2))[0]
                assert size <= 125
                mask = exact(4)
                payload = exact(size)
                payload = bytes(value ^ mask[i % 4] for i, value in enumerate(payload))
                opcode = header[0] & 15
                if opcode == 10:
                    assert payload == b"hello"
                    self.server.pong = True
                elif opcode == 1:
                    assert json.loads(payload)["MessageType"] == "KeepAlive"
                    self.server.keepalive = True
        except (EOFError, ConnectionResetError, ssl.SSLError):
            self.server.closed.add(mode)
        except socket.timeout:
            raise AssertionError(f"Transport failed to close {mode}")


def main():
    sdk = Path(os.environ.get("DEVKITPRO", "/opt/devkitpro"))
    with tempfile.TemporaryDirectory() as directory:
        work = Path(directory)
        (work / "romfs:").mkdir()
        ca = work / "romfs:" / "letsencrypt-roots.pem"
        key = work / "key.pem"
        subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
                        "-subj", "/CN=localhost", "-addext", "subjectAltName=DNS:localhost",
                        "-keyout", str(key), "-out", str(ca)], check=True, capture_output=True)
        runner = work / "runner.cpp"
        runner.write_text(RUNNER)
        shim = work / "shim.cpp"
        shim.write_text("#include <exception>\n" + SHIM)
        flags = shlex.split(subprocess.check_output(["pkg-config", "--cflags", "--libs", "libcurl"], text=True))
        binary = work / "remote_test"
        subprocess.run([os.environ.get("CXX", "c++"), "-std=c++23", "-pthread", "-Wall", "-Wextra", "-Werror",
                        "-D__SWITCH__", "-Isource", "-Ivendor/aurore/library/include/aurore/extern",
                        "-idirafter", str(sdk / "portlibs/switch/include"),
                        "-idirafter", str(sdk / "libnx/include"), str(runner), str(shim),
                        "source/remote_control.cpp", "source/jellyfin.cpp", "source/diagnostics.cpp",
                        "-o", str(binary), "-l:libcrypto.so.3", *flags], check=True, cwd=ROOT)
        with ThreadingHTTPServer(("127.0.0.1", 0), RemoteServer) as server:
            server.connected, server.closed, server.capabilities = set(), set(), set()
            server.keepalive = server.pong = False
            context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            context.load_cert_chain(ca, key)
            server.socket = context.wrap_socket(server.socket, server_side=True)
            thread = Thread(target=server.serve_forever)
            thread.start()
            try:
                modes = {"good": 3, "badaccept": 0, "masked": 0, "oversize": 0,
                         "fragment": 0, "queue": 64, "idle": 0, "silent": 0}
                for mode, expected in modes.items():
                    subprocess.run([str(binary), f"https://localhost:{server.server_port}/{mode}", str(expected)],
                                   check=True, cwd=work, timeout=8)
                deadline = time.monotonic() + 2
                while server.closed != set(modes) and time.monotonic() < deadline:
                    time.sleep(0.01)
                assert server.connected == set(modes)
                assert server.closed == set(modes), server.closed
                assert server.capabilities == set(modes) - {"badaccept", "silent"}
                assert server.keepalive and server.pong
            finally:
                server.shutdown()
                thread.join()
    print("Remote TLS, auth, framing, limits, queue and cancellation checks passed.")


if __name__ == "__main__":
    main()
