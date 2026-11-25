#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
import json
import os
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import shlex
import ssl
from string import Formatter
import struct
import subprocess
import sys
import tempfile
from threading import Thread
from time import sleep
from urllib.parse import parse_qs, urlsplit
import zlib

ROOT = Path(__file__).resolve().parents[1]


def catalog_signature(entries):
    return {
        key: catalog_signature(value) if isinstance(value, dict) else
        sorted((field, spec) for _, field, spec, _ in Formatter().parse(value) if field is not None)
        for key, value in entries.items()
    }


def check_catalogs():
    base = ROOT / "resources" / "i18n"
    for name in ("app.json", "music.json", "app_errors.json"):
        english = json.loads((base / "en-US" / name).read_text(encoding="utf-8"))
        spanish = json.loads((base / "es-419" / name).read_text(encoding="utf-8"))
        assert catalog_signature(english) == catalog_signature(spanish), f"Catalog keys or placeholders differ in {name}"


def item(item_id, name, kind, **fields):
    return {"Id": item_id, "Name": name, "Type": kind, **fields}


def poster_png(red, green, blue):
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))

    width, height = 64, 96
    rows = b"".join(b"\0" + bytes((red + y, green + y // 2, blue)) * width for y in range(height))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))


class Jellyfin(BaseHTTPRequestHandler):
    def handle(self):
        try:
            super().handle()
        except (BrokenPipeError, ConnectionResetError):
            pass

    def reply(self, status, value=None):
        body = json.dumps(value).encode() if value is not None else b""
        self.send_response(status)
        if value is not None:
            self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def reply_image(self, colors):
        data = poster_png(*colors)
        self.send_response(200)
        self.send_header("Content-Type", "image/png")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        path = urlsplit(self.path)
        if path.path == "/jellyfin/System/Info/Public":
            return self.reply(200, {"ProductName": "Jellyfin Server", "ServerName": "Mock Cinema", "Version": "10.11.0"})
        if not self.authenticated():
            return self.reply(401)

        query = parse_qs(path.query)
        posters = {"movie-01": (35, 120, 200), "movie-03": (128, 70, 87), "movie-05": (26, 125, 107),
                   "show-1": (21, 90, 122), "album-1": (29, 52, 106)}
        if path.path == "/jellyfin/Users/viewer-id/Images/Primary":
            assert query["maxWidth"] == ["96"] and query["maxHeight"] == ["96"]
            if 'DeviceId="test-failing-shelf"' in self.headers.get("Authorization", ""):
                return self.reply(404)
            return self.reply_image((34, 90, 156))
        poster_id = path.path.removeprefix("/jellyfin/Items/").removesuffix("/Images/Primary")
        if path.path.endswith("/Images/Primary") and poster_id in posters:
            assert query["tag"] == ["mock-cover"]
            assert query["maxWidth"] == ["240"] and query["maxHeight"] == ["360"]
            assert "image/png" in self.headers["Accept"]
            return self.reply_image(posters[poster_id])
        if path.path.endswith("/Images/Primary"):
            return self.reply(404)

        if path.path == "/jellyfin/Items/movie-01/Download":
            payload = b"fixture-video-data"
            self.send_response(200)
            self.send_header("Content-Type", "video/mp4")
            self.send_header("Content-Disposition", 'attachment; filename="../../attempt.mp4"')
            self.send_header("Content-Length", str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)
            return

        if path.path == "/jellyfin/Audio/audio-1/stream.mp3":
            assert self.headers["Accept"] == "audio/mpeg"
            assert query == {"AudioCodec": ["mp3"], "AudioBitRate": ["192000"], "MaxAudioChannels": ["2"],
                             "EnableAutoStreamCopy": ["false"]}
            payload = b"fixture-audio-data"
            self.send_response(200)
            self.send_header("Content-Type", "audio/mpeg")
            self.send_header("Content-Length", str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)
            return
        if path.path == "/jellyfin/Audio/audio-1/Lyrics":
            return self.reply(200, {"Lyrics": [{"Text": "Along the river", "Start": 20_000_000}]})
        if path.path == "/jellyfin/Audio/no-lyrics/Lyrics":
            return self.reply(404)

        assert query["UserId"] == ["viewer-id"]
        prefix = "/jellyfin/Items/movie-"
        number = path.path.removeprefix(prefix)
        if path.path.startswith(prefix) and len(number) == 2 and number.isdecimal() and 1 <= int(number) <= 31:
            item_id = f"movie-{number}"
            versions = [
                {"Id": "version-4k", "Name": "4K", "Container": "mkv", "Size": 12_345_678_901, "MediaStreams": [
                    {"Type": "Video", "Index": 1, "Codec": "hevc"},
                    {"Type": "Audio", "Index": 0, "Language": "eng", "Codec": "dts", "DisplayTitle": "English 5.1"},
                    {"Type": "Audio", "Index": 2, "Language": "spa", "Codec": "aac", "Title": "Latin American Spanish"},
                    {"Type": "Subtitle", "Index": 3, "Language": "spa", "Codec": "subrip"},
                ]},
                {"Id": "version-hd", "Name": "1080p", "Container": "mp4", "Size": 1_234_567_890, "MediaStreams": [
                    {"Type": "Video", "Index": 0, "Codec": "h264"},
                    {"Type": "Audio", "Index": 1, "Language": "eng", "Codec": "aac"},
                ]},
            ]
            return self.reply(200, item(item_id, f"Movie {number}", "Movie", Overview="A more complete synopsis.",
                                        RunTimeTicks=75_600_000_000 if number == "01" else -1,
                                        People=[{"Type": "Actor", "Name": "Greta James", "Role": "Pilot"},
                                                {"Type": "GuestStar", "Name": "Gita Singh"},
                                                {"Type": "Director", "Name": "Ignored Director"}],
                                        MediaSources=versions))
        if path.path == "/jellyfin/Items/episode-1":
            if ('DeviceId="detail-retry-fixture"' in self.headers.get("Authorization", "") and
                    not getattr(self.server, "episode_details_failed", False)):
                self.server.episode_details_failed = True
                return self.reply(503)
            return self.reply(200, item("episode-1", "The First Episode", "Episode", Container="mkv",
                                        SeriesName="Example Show", ParentIndexNumber=1, IndexNumber=3,
                                        RunTimeTicks=25_800_000_000, People=[{"Type": "Actor", "Name": "Lee Reed"}],
                                        MediaStreams=[
                {"Type": "Video", "Index": 0, "Codec": "h264"},
                {"Type": "Audio", "Index": -1, "Language": "eng", "Codec": "aac"},
                {"Type": "Subtitle", "Index": 2, "Language": "spa", "Codec": "subrip"},
            ]))
        if path.path == "/jellyfin/UserViews":
            entries = [
                item("movies", "Movies", "CollectionFolder", CollectionType="movies"),
                item("shows", "Series", "CollectionFolder", CollectionType="tvshows"),
                item("music", "Music", "CollectionFolder", CollectionType="music"),
            ]
            return self.reply(200, {"Items": entries, "TotalRecordCount": len(entries)})

        if path.path == "/jellyfin/UserItems/Resume":
            assert query["MediaTypes"] == ["Video"]
            assert query["Limit"] == ["5"] and query["EnableUserData"] == ["true"]
            entries = [
                item("episode-1", "The First Episode", "Episode", SeriesId="show-1", SeriesName="Example Show",
                     Overview="The crew investigates a new signal as an unexpected arrival changes their plans.",
                     SeriesPrimaryImageTag="mock-cover", UserData={"PlayedPercentage": 42}),
                item("movie-03", "Movie 03", "Movie", RunTimeTicks=10000, UserData={"PlaybackPositionTicks": 2700},
                     ImageTags={"Primary": "mock-cover"}),
            ]
            return self.reply(200, {"Items": entries, "TotalRecordCount": len(entries)})

        if path.path == "/jellyfin/Items/Latest":
            assert query["GroupItems"] == ["false"]
            if query["IncludeItemTypes"] == ["Movie"]:
                assert query["Limit"] == ["5"]
                return self.reply(200, [
                    item("movie-01", "Movie 01", "Movie", ImageTags={"Primary": "mock-cover"}),
                    item("movie-03", "Movie 03", "Movie", ImageTags={"Primary": "mock-cover"}),
                ])
            if query["IncludeItemTypes"] == ["Series"]:
                assert query["Limit"] == ["5"]
                if 'DeviceId="test-failing-shelf"' in self.headers.get("Authorization", ""):
                    return self.reply(503)
                return self.reply(200, [
                    item("show-1", "Example Show", "Series", ImageTags={"Primary": "mock-cover"}),
                    item("show-2", "Another Series", "Series"),
                    item("show-3", "Third Series", "Series"),
                ])
            assert query["IncludeItemTypes"] == ["Series,Episode"] and query["Limit"] == ["20"]
            return self.reply(200, [
                item("episode-2", "Second Episode", "Episode", SeriesId="show-1", SeriesName="Example Show",
                     SeriesPrimaryImageTag="mock-cover"),
                item("show-1", "Example Show", "Series", ImageTags={"Primary": "mock-cover"}),
                item("show-2", "Another Series", "Series"),
            ])

        assert path.path == "/jellyfin/Items", self.path
        if query.get("IsFavorite") == ["true"]:
            assert query["Recursive"] == ["true"] and query["Limit"] == ["5"]
            if 'DeviceId="test-failing-shelf"' in self.headers.get("Authorization", ""):
                return self.reply(503)
            entries = [item("movie-05", "Movie 05", "Movie", ImageTags={"Primary": "mock-cover"})]
            return self.reply(200, {"Items": entries, "TotalRecordCount": len(entries)})

        children = {
            "movies": [item(f"movie-{n:02}", f"Movie {n:02}", "Movie", ProductionYear=2024,
                            Overview="A film description.",
                            ImageTags={"Primary": "mock-cover"} if n in (1, 3, 4, 5) else {}) for n in range(1, 32)],
            "shows": [item("show-1", "Example Show", "Series")],
            "show-1": [item("season-1", "Season 1", "Season")],
            "season-1": [item("episode-1", "The First Episode", "Episode")],
            "music": [item("audio-1", "River", "Audio", AlbumId="album-1", AlbumPrimaryImageTag="mock-cover")],
        }
        entries = children[query["ParentId"][0]]
        start = int(query["StartIndex"][0])
        limit = int(query["Limit"][0])
        if "SearchTerm" in query:
            assert query["Recursive"] == ["true"]
            assert "SortBy" not in query
            term = query["SearchTerm"][0]
            if term == "café & 100%":
                term = "Movie 01"
            entries = [entry for entry in entries if term.casefold() in entry["Name"].casefold()]
        else:
            assert query["SortBy"] == ["IndexNumber,SortName"]
        return self.reply(200, {"Items": entries[start:start + limit], "TotalRecordCount": len(entries)})

    def authenticated(self):
        authorization = self.headers.get("Authorization", "")
        return self.server.signed_in and 'Token="mock-token"' in authorization

    def do_POST(self):
        assert isinstance(self.connection, ssl.SSLSocket)
        authorization = self.headers.get("Authorization", "")
        assert authorization.startswith('MediaBrowser Client="Jellyfin NX"')
        assert 'DeviceId="' in authorization
        if self.path == "/jellyfin/Users/AuthenticateByName":
            body = self.rfile.read(int(self.headers["Content-Length"]))
            if json.loads(body) != {"Username": "viewer", "Pw": 'p"ass'}:
                sleep(0.25)
                return self.reply(401)
            self.server.signed_in = True
            return self.reply(200, {"User": {"Id": "viewer-id"}, "AccessToken": "mock-token"})
        assert self.path == "/jellyfin/Sessions/Logout"
        if not self.authenticated():
            return self.reply(401)
        self.server.signed_in = False
        return self.reply(204)

    def log_message(self, *_args):
        pass


def main():
    check_catalogs()
    ui = Path(sys.argv[1]).resolve() if len(sys.argv) == 2 else None
    with tempfile.TemporaryDirectory() as directory:
        work = Path(directory)
        (work / "romfs:").mkdir()
        ca = work / "romfs:" / "letsencrypt-roots.pem"
        key = work / "key.pem"
        subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
                        "-subj", "/CN=localhost", "-addext", "subjectAltName=DNS:localhost",
                        "-keyout", str(key), "-out", str(ca)], check=True, capture_output=True)
        if ui is None:
            flags = shlex.split(subprocess.check_output(["pkg-config", "--cflags", "--libs", "libcurl"], text=True))
            binary = work / "jellyfin_test"
            subprocess.run([os.environ.get("CXX", "c++"), "-std=c++23", "-Wall", "-Wextra", "-Werror",
                            "-D__SWITCH__", "-Isource", "-Ivendor/aurore/library/include/aurore/extern",
                            "tests/jellyfin_test.cpp", "source/jellyfin.cpp", "source/download.cpp",
                            "-o", str(binary), *flags],
                           check=True, cwd=ROOT)

        with ThreadingHTTPServer(("127.0.0.1", 0), Jellyfin) as secure,              ThreadingHTTPServer(("127.0.0.1", 0), Jellyfin) as plain:
            secure.signed_in = plain.signed_in = False
            context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            context.load_cert_chain(ca, key)
            secure.socket = context.wrap_socket(secure.socket, server_side=True)
            threads = [Thread(target=server.serve_forever) for server in (secure, plain)]
            for thread in threads:
                thread.start()
            try:
                https = f"https://localhost:{secure.server_port}/jellyfin"
                if ui is None:
                    subprocess.run([str(binary), https, f"http://127.0.0.1:{plain.server_port}/jellyfin",
                                    https.replace("localhost", "127.0.0.1")], check=True, cwd=work, timeout=20)
                    assert not secure.signed_in
                else:
                    subprocess.run([str(ui)], env={**os.environ, "JELLYFIN_MOCK_URL": https},
                                   check=True, cwd=work, timeout=80)
                    assert not secure.signed_in
            finally:
                for server, thread in zip((secure, plain), threads):
                    server.shutdown()
                    thread.join()
    print("Jellyfin integration checks passed.")


if __name__ == "__main__":
    main()
