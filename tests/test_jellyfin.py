#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
import json
import os
import random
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
    for name in ("app.json", "music.json", "video.json", "app_errors.json"):
        english = json.loads((base / "en-US" / name).read_text(encoding="utf-8"))
        spanish = json.loads((base / "es-419" / name).read_text(encoding="utf-8"))
        assert catalog_signature(english) == catalog_signature(spanish), f"Catalog keys or placeholders differ in {name}"


def item(item_id, name, kind, **fields):
    return {"Id": item_id, "Name": name, "Type": kind, **fields}


def poster_png(red, green, blue, profile=False):
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))

    width, height = (512, 512) if profile else (64, 96)
    if profile:
        # An original account image larger than the old byte/dimension limits.
        pixels = random.Random(42).randbytes(width * height * 3)
        rows = b"".join(b"\0" + pixels[y * width * 3:(y + 1) * width * 3] for y in range(height))
    else:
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

    def reply_image(self, colors, profile=False):
        data = poster_png(*colors, profile=profile)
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
        if path.path == "/jellyfin/Playlists/playlist-order/Items":
            assert query["UserId"] == ["viewer-id"]
            assert query["Fields"] == ["Overview"] and query["EnableUserData"] == ["true"]
            assert set(query) == {"UserId", "StartIndex", "Limit", "Fields", "EnableUserData"}
            start, limit = int(query["StartIndex"][0]), int(query["Limit"][0])
            entries = [item("track-b", "B", "Audio"), item("track-a", "A", "Audio"),
                       item("track-b", "B", "Audio")]
            return self.reply(200, {"Items": entries[start:start + limit], "TotalRecordCount": 3})
        if path.path == "/jellyfin/Items/metadata-item":
            profile = {"Width": 160, "Height": 90, "TileWidth": 2, "TileHeight": 2,
                       "ThumbnailCount": 8, "Interval": 10000}
            return self.reply(200, item("metadata-item", "Metadata", "Movie", RunTimeTicks=6_000_000_000,
                UserData=self.user_data("metadata-item"),
                Chapters=[{"StartPositionTicks": 0, "Name": "Opening", "ImageTag": "chapter-tag"},
                          {"StartPositionTicks": -1},
                          {"StartPositionTicks": 1_200_000_000, "ImageTag": "chapter-tag-2"},
                          {"StartPositionTicks": 1_300_000_000, "ImageTag": "bad&tag"},
                          {"StartPositionTicks": 100}, {"StartPositionTicks": 6_000_000_000}],
                Trickplay={"source-id": {"160": profile, "161": profile,
                           "320": {**profile, "Width": 320, "TileWidth": 20},
                           "0": {**profile, "Width": 0}}, "bad&source": {"160": profile}}))
        if path.path == "/jellyfin/Items/AABBCCDD-1122-3344-5566-778899AABBCC":
            return self.reply(200, item("aabbccdd112233445566778899aabbcc", "UUID", "Movie"))
        if path.path == "/jellyfin/MediaSegments/missing":
            return self.reply(404)
        if path.path == "/jellyfin/MediaSegments/metadata-item":
            return self.reply(200, {"Items": [
                {"Id": "outro", "Type": "Outro", "StartTicks": 5_000_000_000, "EndTicks": 6_000_000_000},
                {"Id": "intro", "Type": "Intro", "StartTicks": 0, "EndTicks": 100_000_000},
                {"Id": "invalid", "Type": "Intro", "StartTicks": 20, "EndTicks": 10},
                {"Id": "negative", "Type": "Intro", "StartTicks": -1, "EndTicks": 10},
                {"Id": "unknown", "Type": "Unknown", "StartTicks": 0, "EndTicks": 10},
                {"Id": "bad&id", "Type": "Intro", "StartTicks": 0, "EndTicks": 10}]})
        if path.path.startswith("/jellyfin/Items/metadata-item/Images/Chapter/"):
            index = path.path.rsplit("/", 1)[1]
            assert index in ("0", "2")
            assert query == {"tag": ["chapter-tag" if index == "0" else "chapter-tag-2"], "maxWidth": ["320"], "maxHeight": ["180"],
                             "quality": ["80"], "format": ["Jpg"]}
            return self.reply_image((20, 40, 80))
        if path.path.startswith("/jellyfin/Items/missing/Images/Chapter/"):
            return self.reply(404)
        if path.path.startswith("/jellyfin/Items/oversized/Images/Chapter/"):
            return self.reply(200, "x" * (300 * 1024))
        if path.path.startswith("/jellyfin/Videos/metadata-item/Trickplay/"):
            assert path.path == "/jellyfin/Videos/metadata-item/Trickplay/160/1.jpg"
            assert query == {"mediaSourceId": ["source-id"]}
            return self.reply_image((20, 40, 80))
        if path.path.startswith("/jellyfin/Videos/missing/Trickplay/"):
            return self.reply(404)
        posters = {"movie-01": (35, 120, 200), "movie-03": (128, 70, 87), "movie-05": (26, 125, 107),
                   "show-1": (21, 90, 122), "album-1": (29, 52, 106), "actor-1": (14, 37, 83),
                   "episode-1": (58, 41, 92)}
        if path.path == "/jellyfin/UserImage":
            assert query == {"userId": ["viewer-id"], "format": ["Jpg"]}
            authorization = self.headers.get("Authorization", "")
            if any(f'DeviceId="{device}"' in authorization for device in ("test-failing-shelf", "test-legacy-avatar")):
                return self.reply(404)
            return self.reply_image((34, 90, 156), profile=True)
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
        if path.path == "/jellyfin/Items/movie-01/Images/Backdrop/0":
            assert query["tag"] == ["mock-backdrop"]
            assert query["maxWidth"] == ["720"] and query["maxHeight"] == ["400"]
            return self.reply_image((35, 90, 135))
        if path.path.endswith("/Images/Backdrop/0"):
            return self.reply(404)

        if path.path == "/jellyfin/Videos/movie-01/version-hd/Subtitles/0/0/Stream.srt":
            assert query == {"CopyTimestamps": ["true"]}
            assert "application/x-subrip" in self.headers["Accept"]
            payload = b"1\n00:00:17,250 --> 00:00:20,000\nFixture subtitles\n"
            self.send_response(200)
            self.send_header("Content-Length", str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)
            return

        if path.path == "/jellyfin/Items/movie-01/Download":
            original = b"fixture-video-data"
            requested_range = self.headers.get("Range")
            assert requested_range in (None, "bytes=0-0")
            payload = original[:1] if requested_range else original
            self.send_response(206 if requested_range else 200)
            self.send_header("Content-Type", "video/mp4")
            self.send_header("Content-Disposition", 'attachment; filename="../../attempt.mp4"')
            self.send_header("Content-Length", str(len(payload)))
            if requested_range:
                self.send_header("Content-Range", f"bytes 0-0/{len(original)}")
            self.end_headers()
            self.wfile.write(payload)
            return
        if path.path == "/jellyfin/Items/blocked-movie/Download":
            return self.reply(403)
        if path.path == "/jellyfin/Videos/movie-01/stream.mp4":
            assert self.headers.get("Range") is None
            assert all(query[key] == ["false"] for key in
                       ("EnableAutoStreamCopy", "AllowVideoStreamCopy", "AllowAudioStreamCopy"))
            assert query["VideoCodec"] == ["h264"] and query["AudioCodec"] == ["aac"]
            heights = {"720": ("1280", "3000000"), "1080": ("1920", "6000000")}
            height = query["MaxHeight"][0]
            width, bitrate = heights[height]
            assert query["MaxWidth"] == [width] and query["VideoBitRate"] == [bitrate]
            payload = f"fixture-{height}p-video".encode()
            self.send_response(200)
            self.send_header("Content-Type", "video/mp4")
            self.send_header("Content-Length", str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)
            return

        if path.path in ("/jellyfin/Items/audio-1", "/jellyfin/Items/audio-direct"):
            direct = path.path.endswith("audio-direct")
            track_id = path.path.rsplit("/", 1)[-1]
            return self.reply(200, item(track_id, "River", "Audio", MediaSources=[{
                "Id": track_id, "Container": "mp3", "Size": 100, "MediaStreams": [
                    {"Type": "Audio", "Codec": "mp3", "Channels": 2, "SampleRate": 48000 if direct else 44100}
                ]
            }]))
        if path.path in ("/jellyfin/Audio/audio-1/stream.mp3", "/jellyfin/Audio/audio-direct/stream.mp3"):
            assert self.headers["Accept"] == "audio/mpeg"
            if "/audio-direct/" in path.path:
                assert query == {"Static": ["true"], "MediaSourceId": ["audio-direct"]}
                payload = b"fixture-direct-audio"
            else:
                assert query == {"AudioCodec": ["mp3"], "AudioBitRate": ["192000"], "MaxAudioChannels": ["2"],
                                 "EnableAutoStreamCopy": ["false"], "AudioSampleRate": ["48000"]}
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
                    {"Type": "Video", "Index": 1, "Codec": "hevc", "Width": 3840, "Height": 2160,
                     "VideoRange": "HDR", "VideoRangeType": "HDR10"},
                    {"Type": "Audio", "Index": 0, "Language": "eng", "Codec": "dts", "Channels": 6,
                     "DisplayTitle": "English 5.1"},
                    {"Type": "Audio", "Index": 2, "Language": "spa", "Codec": "aac", "Title": "Latin American Spanish"},
                    {"Type": "Subtitle", "Index": 3, "Language": "spa", "Codec": "subrip"},
                ]},
                {"Id": "version-hd", "Name": "1080p", "Container": "mp4", "Size": 1_234_567_890, "MediaStreams": [
                    {"Type": "Video", "Index": 2, "Codec": "h264", "Width": 1920, "Height": 1080,
                     "VideoRange": "SDR"},
                    {"Type": "Audio", "Index": 1, "Language": "eng", "Codec": "aac", "Channels": 2},
                    {"Type": "Subtitle", "Index": 0, "Language": "eng", "Codec": "subrip"},
                ]},
            ]
            return self.reply(200, item(item_id, f"Movie {number}", "Movie", Overview="A more complete synopsis.",
                                        OriginalTitle="Original Movie", ProductionYear=2024, OfficialRating="PG-13",
                                        CommunityRating=8.4, UserData=self.user_data(item_id),
                                        RunTimeTicks=75_600_000_000 if number == "01" else -1,
                                        People=[{"Type": "Actor", "Name": "Greta James", "Role": "Pilot",
                                                 "Id": "actor-1", "PrimaryImageTag": "mock-cover"},
                                                {"Type": "GuestStar", "Name": "Gita Singh"},
                                                {"Type": "Director", "Name": "Ignored Director"}],
                                        RemoteTrailers=[{"Url": "file:///unsafe"}, {"Url": "https://bad@invalid"},
                                                        {"Url": "https://trailers.example.test/watch?movie=01"}],
                                        MediaSources=versions))
        if path.path == "/jellyfin/Items/show-1":
            return self.reply(200, item("show-1", "Example Show", "Series",
                                        Overview="A mystery unfolds across the city.", ProductionYear=2022,
                                        People=[{"Type": "Actor", "Name": "Greta James", "Role": "Pilot",
                                                 "Id": "actor-1", "PrimaryImageTag": "mock-cover"}],
                                        UserData=self.user_data("show-1", 3)))
        if path.path == "/jellyfin/Items/show-1/ThemeSongs":
            return self.reply(200, {"Items": [item("audio-1", "River", "Audio")], "TotalRecordCount": 1})
        if path.path == "/jellyfin/Items/movie-01/ThemeSongs":
            return self.reply(200, {"Items": [], "TotalRecordCount": 0})
        if path.path == "/jellyfin/Items/episode-1":
            if ('DeviceId="detail-retry-fixture"' in self.headers.get("Authorization", "") and
                    not getattr(self.server, "episode_details_failed", False)):
                self.server.episode_details_failed = True
                return self.reply(503)
            return self.reply(200, item("episode-1", "The First Episode", "Episode", Container="mkv",
                                        SeriesId="show-1", SeriesName="Example Show", ParentIndexNumber=1, IndexNumber=3,
                                        RunTimeTicks=25_802_500_000, People=[{"Type": "Actor", "Name": "Lee Reed"}],
                                        UserData=self.user_data("episode-1"),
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
            assert 3 <= int(query["Limit"][0]) <= 10 and query["EnableUserData"] == ["true"]
            entries = [
                item("episode-1", "The First Episode", "Episode", SeriesId="show-1", SeriesName="Example Show",
                     Overview="The crew investigates a new signal as an unexpected arrival changes their plans.",
                     ParentIndexNumber=1, SeriesPrimaryImageTag="mock-cover", UserData={"PlayedPercentage": 42}),
                item("movie-03", "Movie 03", "Movie", RunTimeTicks=10000, UserData={"PlaybackPositionTicks": 2700},
                     ImageTags={"Primary": "mock-cover"}),
            ]
            return self.reply(200, {"Items": entries, "TotalRecordCount": len(entries)})

        if path.path == "/jellyfin/Shows/NextUp":
            assert 3 <= int(query["Limit"][0]) <= 10
            assert query["EnableResumable"] == ["false"] and query["EnableUserData"] == ["true"]
            entries = [item("episode-1", "The First Episode", "Episode", SeriesId="show-1",
                            SeriesName="Example Show", IndexNumber=3, SeriesPrimaryImageTag="mock-cover")]
            return self.reply(200, {"Items": entries, "TotalRecordCount": len(entries)})

        if path.path == "/jellyfin/Shows/show-1/Episodes":
            assert query["IsMissing"] == ["false"] and query["EnableUserData"] == ["true"]
            assert query["StartIndex"] == ["1"] and query["Limit"] == ["16"]
            episodes = [
                item("episode-1", "The First Episode", "Episode", SeriesId="show-1", ParentIndexNumber=1),
                item("episode-special", "Special Episode", "Episode", SeriesId="show-1", ParentIndexNumber=0),
                item("episode-2", "Second Episode", "Episode", SeriesId="show-1", ParentIndexNumber=2, IndexNumber=1),
            ]
            first = next(index for index, episode in enumerate(episodes) if episode["Id"] == query["StartItemId"][0])
            return self.reply(200, {"Items": episodes[first + 1:], "TotalRecordCount": len(episodes) - first})

        if path.path == "/jellyfin/Items/Latest":
            assert query["GroupItems"] == ["false"]
            if query["IncludeItemTypes"] == ["Movie"]:
                assert 3 <= int(query["Limit"][0]) <= 10
                if 'DeviceId="carousel-empty-fixture"' in self.headers.get("Authorization", ""):
                    return self.reply(200, [])
                return self.reply(200, [
                    item("movie-01", "Movie 01", "Movie", ProductionYear=2024,
                         Overview="A film description.", BackdropImageTags=["mock-backdrop"],
                         ImageTags={"Primary": "mock-cover"}),
                    item("movie-03", "Movie 03", "Movie", ProductionYear=2022,
                         Overview="Another film description.", ImageTags={"Primary": "mock-cover"}),
                ])
            if query["IncludeItemTypes"] == ["Series"]:
                assert 3 <= int(query["Limit"][0]) <= 10
                if 'DeviceId="test-failing-shelf"' in self.headers.get("Authorization", ""):
                    return self.reply(503)
                return self.reply(200, [
                    item("show-1", "Example Show", "Series", ImageTags={"Primary": "mock-cover"}),
                    item("show-2", "Another Series", "Series"),
                    item("show-3", "Third Series", "Series"),
                ])
            assert query["IncludeItemTypes"] == ["Series,Episode"] and 12 <= int(query["Limit"][0]) <= 40
            return self.reply(200, [
                item("episode-2", "Second Episode", "Episode", SeriesId="show-1", SeriesName="Example Show",
                     SeriesPrimaryImageTag="mock-cover"),
                item("show-1", "Example Show", "Series", ImageTags={"Primary": "mock-cover"}),
                item("show-2", "Another Series", "Series"),
            ])

        assert path.path == "/jellyfin/Items", self.path
        if query.get("IsFavorite") == ["true"]:
            assert query["Recursive"] == ["true"] and 3 <= int(query["Limit"][0]) <= 10
            if 'DeviceId="test-failing-shelf"' in self.headers.get("Authorization", ""):
                return self.reply(503)
            entries = [item("movie-05", "Movie 05", "Movie", ImageTags={"Primary": "mock-cover"})]
            return self.reply(200, {"Items": entries, "TotalRecordCount": len(entries)})

        children = {
            "movies": [item(f"movie-{n:02}", f"Movie {n:02}", "Movie", ProductionYear=2024,
                            Overview="A film description.",
                            ImageTags={"Primary": "mock-cover"} if n in (1, 3, 4, 5) else {}) for n in range(1, 32)],
            "shows": [item("show-1", "Example Show", "Series", BackdropImageTags=["show-backdrop"],
                           ImageTags={"Primary": "mock-cover"}, UserData=self.user_data("show-1", 3))],
            "show-1": [item("season-1", "Season 1", "Season", UserData=self.user_data("season-1", 1))],
            "season-1": [item("episode-1", "The First Episode", "Episode", IndexNumber=3,
                              Overview="The crew investigates a signal.", ImageTags={"Primary": "mock-cover"},
                              UserData=self.user_data("episode-1"))],
            "music": [item("audio-1", "River", "Audio", AlbumId="album-1", AlbumPrimaryImageTag="mock-cover",
                           RunTimeTicks=1_215_000_000)],
        }
        if "ParentId" in query:
            entries = children[query["ParentId"][0]]
        else:
            assert query["IncludeItemTypes"] == ["Movie,Series,Episode,MusicAlbum,MusicArtist,Audio,MusicVideo,Video"]
            entries = [entry for library in children.values() for entry in library]
        start = int(query["StartIndex"][0])
        limit = int(query["Limit"][0])
        if "SearchTerm" in query:
            assert query["Recursive"] == ["true"]
            term = query["SearchTerm"][0]
            if term == "café & 100%":
                term = "Movie 01"
            entries = [entry for entry in entries if term.casefold() in entry["Name"].casefold()]
        order = query.get("SortBy", [""])[0]
        if order in {"DateCreated", "ProductionYear", "CommunityRating"}:
            assert query["SortOrder"] == ["Descending"]
            entries = list(reversed(entries))
        elif order == "SortName":
            assert query["SortOrder"] == ["Ascending"]
            entries = sorted(entries, key=lambda entry: entry["Name"])
        elif "SearchTerm" not in query:
            assert order == "IndexNumber,SortName"
        return self.reply(200, {"Items": entries[start:start + limit], "TotalRecordCount": len(entries)})

    def user_data(self, item_id, pending=None):
        flags = getattr(self.server, "user_flags", {})
        state = {"Played": flags.get(("PlayedItems", item_id), False),
                 "IsFavorite": flags.get(("FavoriteItems", item_id), False)}
        positions = getattr(self.server, "playback_positions", {})
        if item_id in positions:
            state["PlaybackPositionTicks"] = positions[item_id]
        if pending is not None:
            state["UnplayedItemCount"] = 0 if state["Played"] else pending
        return state

    def update_flag(self, enabled):
        parts = urlsplit(self.path).path.split("/")
        if len(parts) != 6 or parts[:4] != ["", "jellyfin", "Users", "viewer-id"]:
            return False
        route, item_id = parts[4:6]
        assert route in ("PlayedItems", "FavoriteItems")
        if not self.authenticated():
            self.reply(401)
            return True
        if not hasattr(self.server, "user_flags"):
            self.server.user_flags = {}
        self.server.user_flags[(route, item_id)] = enabled
        self.reply(200, self.user_data(item_id))
        return True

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
        if 'DeviceId="metadata-fixture"' in authorization and self.path == "/jellyfin/Sessions/Playing/Stopped":
            body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            assert body == {"ItemId": "metadata-item", "PositionTicks": 125_000_000, "Failed": False}
            self.server.offline_stops = getattr(self.server, "offline_stops", 0) + 1
            return self.reply(204)
        if 'DeviceId="metadata-fixture"' in authorization and self.path.endswith("/PlaybackInfo"):
            body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            profile = body["DeviceProfile"]["DirectPlayProfiles"][0]
            assert profile["VideoCodec"] == "hevc" and profile["AudioCodec"] == "aac"
            assert body["MediaSourceId"] == "source-id"
            self.server.hevc_requests = getattr(self.server, "hevc_requests", 0) + 1
            return self.reply(200, {"PlaySessionId": "hevc-session", "MediaSources": [
                {"Id": "source-id", "SupportsDirectPlay": True}]})
        playback_fixture = 'DeviceId="device"' in authorization
        if self.path.endswith("/PlaybackInfo"):
            assert self.authenticated()
            body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            if not playback_fixture:
                return self.reply(404)
            assert self.path in ("/jellyfin/Items/movie-01/PlaybackInfo", "/jellyfin/Items/movie-02/PlaybackInfo",
                                 "/jellyfin/Items/movie-03/PlaybackInfo")
            assert body["MediaSourceId"] == "version-hd"
            assert body["EnableDirectPlay"] and not body["EnableTranscoding"]
            assert body["StartTimeTicks"] == 122500000
            assert body["AudioStreamIndex"] == 1 and body["SubtitleStreamIndex"] == -1
            profiles = body["DeviceProfile"]["DirectPlayProfiles"]
            assert profiles[0]["VideoCodec"] == "h264"
            assert profiles[0]["Container"] == ("mkv" if self.path.endswith("movie-03/PlaybackInfo") else "mp4")
            if self.path.endswith("movie-02/PlaybackInfo"):
                return self.reply(200, {"PlaySessionId": "remote-id", "MediaSources": [
                    {"Id": "version-hd", "SupportsDirectPlay": True, "IsRemote": True},
                ]})
            return self.reply(200, {"PlaySessionId": "fixture-play-session", "MediaSources": [
                {"Id": "other", "SupportsDirectPlay": True},
                {"Id": "version-hd", "SupportsDirectPlay": True, "DirectStreamUrl": "https://example.invalid/",
                 "DefaultAudioStreamIndex": 1, "DefaultSubtitleStreamIndex": 0},
            ]})
        if self.path in ("/jellyfin/Sessions/Playing", "/jellyfin/Sessions/Playing/Progress",
                         "/jellyfin/Sessions/Playing/Stopped"):
            assert self.authenticated()
            body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            if not playback_fixture:
                return self.reply(204)
            assert body["MediaSourceId"] == "version-hd" and body["PlaySessionId"] == "fixture-play-session"
            assert body["ItemId"] == "movie-01" and body["PlayMethod"] == "DirectPlay"
            assert body["CanSeek"] and body["AudioStreamIndex"] == 1 and body["SubtitleStreamIndex"] == -1
            position, paused = {
                "/jellyfin/Sessions/Playing": (122500000, False),
                "/jellyfin/Sessions/Playing/Progress": (200000000, True),
                "/jellyfin/Sessions/Playing/Stopped": (300000000, False),
            }[self.path]
            assert body["PositionTicks"] == position and body["IsPaused"] == paused
            if self.path.endswith("/Stopped"):
                self.server.playback_positions = {body["ItemId"]: position}
            return self.reply(204)
        if self.update_flag(True):
            return
        assert self.path == "/jellyfin/Sessions/Logout"
        if not self.authenticated():
            return self.reply(401)
        self.server.signed_in = False
        return self.reply(204)

    def do_DELETE(self):
        assert isinstance(self.connection, ssl.SSLSocket)
        assert self.update_flag(False)

    def log_message(self, *_args):
        pass



METADATA_TEST = r"""
#include "jellyfin.hpp"
#include <curl/curl.h>
#include <cassert>
#include <limits>
int main(int, char** argv) {
    assert(curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK);
    auto session = jellyfin::signIn(argv[1], "metadata-fixture", "viewer", "p\"ass");
    const auto playlist=jellyfin::playlistTracks(session,"playlist-order",0,3);
    assert(playlist.total==3 && playlist.items.size()==3);
    assert(playlist.items[0].id=="track-b" && playlist.items[1].id=="track-a" && playlist.items[2].id=="track-b");
    for(int i=0;i<3;++i)assert(playlist.items[i].queuePosition==i);
    const auto nextPage=jellyfin::playlistTracks(session,"playlist-order",1,2);
    assert(nextPage.total==3 && nextPage.items.size()==2);
    assert(nextPage.items[0].id=="track-a" && nextPage.items[0].queuePosition==1);
    assert(nextPage.items[1].id=="track-b" && nextPage.items[1].queuePosition==2);
    for(const auto& [start,limit]: {std::pair{-1,1},std::pair{1000001,1},std::pair{0,0},std::pair{0,101}}){
        bool rejected=false;try{jellyfin::playlistTracks(session,"playlist-order",start,limit);}
        catch(const jellyfin::Error&){rejected=true;}assert(rejected);
    }
    auto item = jellyfin::itemById(session, "metadata-item");
    auto details = jellyfin::mediaDetails(session, item);
    assert(details.chapters.size() == 3 && details.chapters[0].index == 0);
    assert(details.chapters[1].index == 2 && details.chapters[1].startSeconds == 120);
    assert(details.chapters[1].name == "Chapter 3" && details.chapters[2].imageTag.empty());
    assert(jellyfin::chapterImage(session, item, details.chapters[0]).starts_with("\x89PNG"));
    assert(jellyfin::chapterImage(session, item, details.chapters[1]).starts_with("\x89PNG"));
    assert(jellyfin::chapterImage(session, item, details.chapters[2]).empty());
    auto missing = item; missing.id = "missing";
    assert(jellyfin::chapterImage(session, missing, details.chapters[0]).empty());
    auto oversized = item; oversized.id = "oversized";
    bool failed = false;
    try { jellyfin::chapterImage(session, oversized, details.chapters[0]); } catch (const jellyfin::Error&) { failed=true; }
    assert(failed);
    auto segments = jellyfin::mediaSegments(session, item);
    assert(segments.size()==2 && segments[0].type=="Intro" && segments[0].startSeconds==0);
    assert(segments[1].type=="Outro" && segments[1].endSeconds==600);
    assert(jellyfin::mediaSegments(session, missing).empty());
    assert(jellyfin::itemById(session,"AABBCCDD-1122-3344-5566-778899AABBCC").id=="aabbccdd112233445566778899aabbcc");
    assert(details.trickplay.size()==1);
    auto profile = details.trickplay[0];
    assert(profile.width==160 && profile.tileWidth==2 && profile.intervalMs==10000);
    assert(jellyfin::trickplayImage(session,item,profile,1).starts_with("\x89PNG"));
    assert(jellyfin::trickplayImage(session,item,profile,2).empty());
    assert(jellyfin::trickplayImage(session,missing,profile,0).empty());
    auto badProfile=profile;badProfile.tileWidth=std::numeric_limits<int>::max();
    assert(jellyfin::trickplayImage(session,item,badProfile,0).empty());
    std::atomic<bool> cancel{true};
    for(int test=0;test<5;++test){failed=false;try {
        if(test==0)jellyfin::mediaDetails(session,item,&cancel);
        if(test==1)jellyfin::mediaSegments(session,item,&cancel);
        if(test==2)jellyfin::chapterImage(session,item,details.chapters[0],&cancel);
        if(test==3)jellyfin::trickplayImage(session,item,profile,1,&cancel);
        if(test==4)jellyfin::itemById(session,item.id,&cancel);
    }catch(const jellyfin::Error&){failed=true;}assert(failed);}
    jellyfin::MediaVersion version;version.id="source-id";version.container="mp4";version.videoCodec="hevc";
    version.width=1920;version.height=1080;version.audio.push_back({1,"","eng","aac",2,48000});
    jellyfin::VideoOptions options;options.videoBitrate=jellyfin::VideoBitrateOriginal;
    assert(jellyfin::negotiateVideoSource(session,item,&version,"eng","off",options).directPlay);
    version.videoCodec="vp9";
    assert(!jellyfin::negotiateVideoSource(session,item,&version,"eng","off",options).directPlay);
    jellyfin::syncOfflineProgress(session,item,12.5,false);
    assert(!jellyfin::mediaDetails(session,item).played);
    jellyfin::syncOfflineProgress(session,item,12.5,true);
    assert(jellyfin::mediaDetails(session,item).played);
    // Existing mark-played endpoint must only be used for completed playback.
    jellyfin::signOut(session);
}
"""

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
                            "tests/jellyfin_test.cpp", "source/jellyfin.cpp", "source/download.cpp", "source/diagnostics.cpp",
                            "-o", str(binary), *flags],
                           check=True, cwd=ROOT)

        if ui is None:
            metadata_source = work / "metadata_test.cpp"
            metadata_source.write_text(METADATA_TEST)
            metadata_binary = work / "metadata_test"
            subprocess.run([os.environ.get("CXX", "c++"), "-std=c++23", "-Wall", "-Wextra", "-Werror",
                            "-D__SWITCH__", "-Isource", "-Ivendor/aurore/library/include/aurore/extern",
                            str(metadata_source), "source/jellyfin.cpp", "source/diagnostics.cpp",
                            "-o", str(metadata_binary), *flags], check=True, cwd=ROOT)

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
                    logs = work / "logs"
                    logs.mkdir()
                    with (logs / "jellyfin-nx.log").open("wb") as log:
                        log.truncate(256 * 1024)
                    subprocess.run([str(binary), https, f"http://127.0.0.1:{plain.server_port}/jellyfin",
                                    https.replace("localhost", "127.0.0.1")], check=True, cwd=work, timeout=20)
                    assert not secure.signed_in
                    subprocess.run([str(metadata_binary), https], check=True, cwd=work, timeout=20)
                    assert secure.offline_stops == 2 and secure.hevc_requests == 1
                    assert secure.user_flags[("PlayedItems", "metadata-item")]
                    assert not secure.signed_in
                    assert (logs / "jellyfin-nx.previous.log").stat().st_size == 256 * 1024
                    log_text = (logs / "jellyfin-nx.log").read_text()
                    assert "http_failed code=401" in log_text and "download completed" in log_text
                    assert all(value not in log_text for value in (https, "viewer", "wrong", "mock-cover", "Authorization"))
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
