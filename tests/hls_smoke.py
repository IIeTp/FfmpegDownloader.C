"""Verify native HLS planning with generated, unencrypted media over localhost."""

import argparse
from collections import Counter
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import re
import struct
import subprocess
import tempfile
from threading import Barrier, BrokenBarrierError, Thread

from smoke import compare_remux, make_fixtures, probe, run, split_fragmented_mp4


def expect_status(status, *args, env=None):
    watched = subprocess.run(args, capture_output=True, encoding="utf-8", errors="replace", timeout=60, env=env)
    if watched.returncode != 1 or re.search(rf"^ffmpeg-downloader: .* \({status}\)$", watched.stderr, re.MULTILINE) is None:
        raise AssertionError(f"Expected FMD status {status}, got exit {watched.returncode}\n{watched.stderr}")


def packet_hashes(ffprobe, path, stream):
    payload = json.loads(run(ffprobe, "-v", "error", "-select_streams", stream,
                             "-show_packets", "-show_entries", "packet=data_hash",
                             "-show_data_hash", "sha256", "-of", "json", path))
    return [packet["data_hash"] for packet in payload.get("packets", [])]


def initialization_length(data):
    position = 0
    while position + 8 <= len(data):
        length, kind = struct.unpack_from(">I4s", data, position)
        if length < 8 or position + length > len(data):
            break
        if kind == b"moof":
            return position
        position += length
    raise AssertionError("Expected an initialization followed by media fragments")


def media_playlist(resource, initialization, chunks):
    lines = [
        "#EXTM3U", "#EXT-X-VERSION:7", "#EXT-X-TARGETDURATION:1",
        f'#EXT-X-MAP:URI="{resource}",BYTERANGE="{initialization}@0"',
    ]
    for index, length in enumerate(chunks):
        start = f"@{initialization}" if index == 0 else ""
        duration = "0.480000" if len(chunks) == 1 else "0.240000"
        lines += [f"#EXTINF:{duration},", f"#EXT-X-BYTERANGE:{length}{start}", resource]
    return "\r\n".join([*lines, "#EXT-X-ENDLIST"]).encode()


def make_server(routes, requests):
    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):
            requested_range = self.headers.get("Range")
            if requested_range == "bytes=0-":
                requested_range = None  # The fixture ignores optional whole-resource range probes.
            requests[(self.path, requested_range)] += 1
            barrier = getattr(self.server, "playlist_barrier", None)
            if barrier and self.path in (
                "/media/video.m3u8", "/media/audio.m3u8", "/media/captions.m3u8", "/media/other.m3u8"
            ):
                try:
                    barrier.wait(timeout=5)
                except BrokenBarrierError:
                    self.send_error(500, "Selected playlists were fetched serially")
                    return
            data = routes.get(self.path)
            if data is None:
                self.send_error(404)
                return
            if isinstance(data, str):
                self.send_response(302)
                self.send_header("Location", data)
                self.send_header("Content-Length", "0")
                self.end_headers()
                return
            if requested_range is None:
                self.send_response(200)
            else:
                match = re.fullmatch(r"bytes=(\d+)-(\d+)", requested_range)
                if match is None:
                    self.send_error(416)
                    return
                first, last = map(int, match.groups())
                if not 0 <= first <= last < len(data):
                    self.send_error(416)
                    return
                self.send_response(206)
                self.send_header("Content-Range", f"bytes {first}-{last}/{len(data)}")
                data = data[first:last + 1]
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

        def log_message(self, format, *args):
            pass

    return ThreadingHTTPServer(("127.0.0.1", 0), Handler)


def exercise(options, folder):
    shared, alternate = make_fixtures(options.ffmpeg, folder)
    transport = folder / "source.ts"
    run(options.ffmpeg, "-v", "error", "-i", shared,
        "-map", "0:v:0", "-map", "0:a:0", "-c:v", "mpeg2video", "-c:a", "mp2", transport)
    transport_data = transport.read_bytes()
    transport_split = len(transport_data) // 376 * 188
    shared_data = shared.read_bytes()
    audio_data = alternate.read_bytes()
    init, first, rest = split_fragmented_mp4(shared_data)
    audio_init = initialization_length(audio_data)
    variant = media_playlist("combined.bin", len(init), [len(first), len(rest)])
    second_range = f"#EXT-X-BYTERANGE:{len(rest)}".encode()
    epoch_boundary = b"#EXTINF:0.240000,\r\n" + second_range + b"\r\n"
    epochs = variant.replace(epoch_boundary, b"#EXT-X-DISCONTINUITY\r\n" + epoch_boundary)
    independent_map = f'#EXT-X-MAP:URI="two-maps.bin",BYTERANGE="{len(init)}@{len(shared_data)}"\r\n'.encode()
    independent_epochs = epochs.replace(b"combined.bin", b"two-maps.bin").replace(epoch_boundary, independent_map + epoch_boundary)
    master = b"""#EXTM3U
#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="other",NAME="Other",URI="unused.m3u8"
#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="sound",NAME="In-band"
#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="sound",NAME="Alternate",URI="../media/audio.m3u8"
#EXT-X-MEDIA:TYPE=SUBTITLES,GROUP-ID="text",NAME="Captions",URI="../media/captions.m3u8"
#EXT-X-STREAM-INF:BANDWIDTH=40000
unused-variant.m3u8
#EXT-X-STREAM-INF:BANDWIDTH=128000,CODECS="mp4v.20.9,mp4a.40.2",AUDIO="sound",SUBTITLES="text"
../media/video.m3u8
"""
    routes = {
        "/redirect.m3u8": "/catalog/root.m3u8?mount=%6dedia",
        "/catalog/root.m3u8?mount=%6dedia": b'#EXTM3U\n#EXT-X-DEFINE:NAME="resource",VALUE="combined.bin"\n'
                                          b'#EXT-X-DEFINE:QUERYPARAM="mount"\n#EXT-X-STREAM-INF:BANDWIDTH=128000\n'
                                          b'../{$mount}/nested.m3u8?leaf=video%2Bfinal\n',
        "/media/nested.m3u8?leaf=video%2Bfinal": b'#EXTM3U\n#EXT-X-DEFINE:IMPORT="resource"\n'
                                                b'#EXT-X-DEFINE:QUERYPARAM="leaf"\n#EXT-X-STREAM-INF:BANDWIDTH=128000\n'
                                                b'{$leaf}.m3u8\n',
        "/media/video+final.m3u8": variant.replace(b"combined.bin", b"{$resource}").replace(
            b"#EXT-X-VERSION:7", b'#EXT-X-DEFINE:IMPORT="resource"\r\n#EXT-X-VERSION:7'),
        "/media/cycle.m3u8": b"#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=128000\ncycle.m3u8\n",
        "/catalog/master.m3u8": master,
        "/media/video.m3u8": variant,
        "/media/audio.m3u8": media_playlist("audio.bin", audio_init, [len(audio_data) - audio_init]),
        "/media/captions.m3u8": b"#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXTINF:0.48,\ncaptions.vtt\n#EXT-X-ENDLIST\n",
        "/media/captions.vtt": b"WEBVTT\n\n00:00:00.050 --> 00:00:00.350\nCaption fixture\n",
        "/media/combined.bin": shared_data,
        "/media/audio.bin": audio_data,
        "/media/epochs.m3u8": epochs,
        "/media/independent-epochs.m3u8": independent_epochs,
        "/media/two-maps.bin": shared_data + init,
        "/transport/playlist.m3u8": b"#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXTINF:0.24,\n0.bin\n"
                                     b"#EXTINF:0.24,\n1.bin\n#EXT-X-ENDLIST\n",
        "/transport/0.bin": transport_data[:transport_split],
        "/transport/1.bin": transport_data[transport_split:],
        "/media/live.m3u8": variant.removesuffix(b"#EXT-X-ENDLIST"),
        "/media/encrypted.m3u8": variant.replace(b"#EXT-X-VERSION:7", b"#EXT-X-KEY:METHOD=AES-128,URI=\"key\""),
        "/media/invalid-range.m3u8": variant.replace(b"@" + str(len(init)).encode(), b""),
        "/media/gap.m3u8": variant.replace(b"#EXT-X-VERSION:7", b"#EXT-X-GAP"),
        "/media/missing-variable.m3u8": variant.replace(b"combined.bin", b"{$missing}"),
    }
    shared_reference = folder / "shared-reference.mkv"
    split_reference = folder / "split-reference.mkv"
    run(options.ffmpeg, "-v", "error", "-i", shared, "-map", "0:v:0", "-map", "0:a:0", "-c", "copy", shared_reference)
    run(options.ffmpeg, "-v", "error", "-i", shared, "-i", alternate, "-map", "0:v:0", "-map", "1:a:0", "-c", "copy", split_reference)

    requests = Counter()
    with make_server(routes, requests) as server:
        thread = Thread(target=server.serve_forever)
        thread.start()
        try:
            base = f"http://127.0.0.1:{server.server_port}"
            direct = folder / "direct.mkv"
            run(options.cli, direct, "--hls", base + "/media/video.m3u8")
            compare_remux(options.ffprobe, direct, shared_reference)

            split = folder / "split.mkv"
            server.playlist_barrier = Barrier(2)
            run(options.cli, split, "--hls", base + "/catalog/master.m3u8", "--variant", "1", "--audio-rendition", "1")
            server.playlist_barrier = None
            compare_remux(options.ffprobe, split, split_reference)

            ts_output = folder / "transport.mkv"
            run(options.cli, ts_output, "--hls", base + "/transport/playlist.m3u8")
            _, transport_packets = probe(options.ffprobe, transport)
            _, ts_output_packets = probe(options.ffprobe, ts_output)
            for index, packets in transport_packets.items():
                if not packets or [packet[-1] for packet in packets] != [packet[-1] for packet in ts_output_packets[index]]:
                    raise AssertionError(f"Transport stream {index} packet payload or order changed")

            expected = Counter({
                ("/catalog/master.m3u8", None): 1,
                ("/media/video.m3u8", None): 2,
                ("/media/audio.m3u8", None): 1,
                ("/media/combined.bin", f"bytes=0-{len(init) - 1}"): 2,
                ("/media/combined.bin", f"bytes={len(init)}-{len(init) + len(first) - 1}"): 2,
                ("/media/combined.bin", f"bytes={len(init) + len(first)}-{len(shared_data) - 1}"): 2,
                ("/media/audio.bin", f"bytes=0-{audio_init - 1}"): 1,
                ("/media/audio.bin", f"bytes={audio_init}-{len(audio_data) - 1}"): 1,
                ("/transport/playlist.m3u8", None): 1,
                ("/transport/0.bin", None): 1,
                ("/transport/1.bin", None): 1,
            })
            if requests != expected:
                raise AssertionError(f"HLS request mismatch. Actual={requests!r}, expected={expected!r}")

            # A single slot must reject the primary before requesting a sibling.
            routes["/catalog/bad-master.m3u8"] = master.replace(b"video.m3u8", b"gap.m3u8")
            invalid = folder / "bad-master.mkv"
            count = requests["/media/audio.m3u8", None]
            captions = requests["/media/captions.m3u8", None]
            expect_status(8, options.cli, invalid, "--hls", base + "/catalog/bad-master.m3u8",
                          "--variant", "1", "--audio-rendition", "1", "--subtitle-rendition", "0", "--parallel", "1")
            if (requests["/media/audio.m3u8", None] != count or requests["/media/captions.m3u8", None] != captions
                    or invalid.exists()):
                raise AssertionError("A failed single-slot variant should not request any external renditions")
            routes["/catalog/bad-audio.m3u8"] = master.replace(b"audio.m3u8", b"bad.m3u8")
            routes["/media/bad.m3u8"] = b"invalid"
            expect_status(7, options.cli, invalid, "--hls", base + "/catalog/bad-audio.m3u8",
                          "--variant", "1", "--audio-rendition", "1", "--subtitle-rendition", "0")
            if invalid.exists():
                raise AssertionError("Invalid prefetched audio yielded an output")

            multitrack = folder / "multitrack.mkv"
            server.playlist_barrier = Barrier(3)
            run(options.cli, multitrack, "--hls", base + "/catalog/master.m3u8", "--variant", "1",
                "--audio-rendition", "0", "--audio-rendition", "1", "--subtitle-rendition", "0", "--parallel", "20")
            server.playlist_barrier = None
            for index, reference in enumerate((shared_reference, split_reference)):
                if packet_hashes(options.ffprobe, multitrack, f"a:{index}") != packet_hashes(options.ffprobe, reference, "a:0"):
                    raise AssertionError(f"HLS rendition {index} did not preserve the selected audio track")
            if len(packet_hashes(options.ffprobe, multitrack, "s:0")) != 1:
                raise AssertionError("HLS WebVTT rendition did not produce the expected subtitle packet")

            # No primary request. Both external audio playlists should overlap
            # while the selected track order stays independent of response order.
            routes["/catalog/audio.m3u8"] = master.replace(b'NAME="In-band"', b'NAME="Second",URI="../media/other.m3u8"')
            routes["/media/other.m3u8"] = variant
            audio_only = folder / "audio-only.mkv"
            video_requests = requests["/media/video.m3u8", None]
            server.playlist_barrier = Barrier(2)
            run(options.cli, audio_only, "--hls", base + "/catalog/audio.m3u8", "--variant", "1", "--audio-only",
                "--audio-rendition", "1", "--audio-rendition", "0", "--parallel", "2")
            server.playlist_barrier = None
            if requests["/media/video.m3u8", None] != video_requests:
                raise AssertionError("An unselected HLS variant was requested")
            for index, reference in enumerate((split_reference, shared_reference)):
                if packet_hashes(options.ffprobe, audio_only, f"a:{index}") != packet_hashes(options.ffprobe, reference, "a:0"):
                    raise AssertionError("Audio-only HLS changed the selected rendition order")

            redirected = folder / "redirected.mkv"
            run(options.cli, redirected, "--hls", base + "/redirect.m3u8")
            compare_remux(options.ffprobe, redirected, shared_reference)
            for name in ("/catalog/root.m3u8?mount=%6dedia", "/media/nested.m3u8?leaf=video%2Bfinal", "/media/video+final.m3u8"):
                if requests[(name, None)] != 1:
                    raise AssertionError(f"HLS nested variable or effective URL resolution skipped {name!r}")

            discontinuous = folder / "epochs.mkv"
            init_request = ("/media/combined.bin", f"bytes=0-{len(init) - 1}")
            previous_init_requests = requests[init_request]
            run(options.cli, discontinuous, "--hls", base + "/media/epochs.m3u8")
            if requests[init_request] != previous_init_requests + 1:
                raise AssertionError("HLS epochs fetched their shared initialization more than once")
            independent = folder / "independent-epochs.mkv"
            run(options.cli, independent, "--hls", base + "/media/independent-epochs.m3u8")
            second_map_range = f"bytes={len(shared_data)}-{len(shared_data) + len(init) - 1}"
            if requests[("/media/two-maps.bin", second_map_range)] != 1:
                raise AssertionError("HLS epochs skipped a distinct initialization request")
            compare_remux(options.ffprobe, discontinuous, independent)
            _, reference_packets = probe(options.ffprobe, shared_reference)
            _, epoch_packets = probe(options.ffprobe, discontinuous)
            for index, packets in reference_packets.items():
                if [packet[-1] for packet in packets] != [packet[-1] for packet in epoch_packets[index]]:
                    raise AssertionError(f"HLS epoch handling changed stream {index} packet payload or order")

            for name, status in (("live", 8), ("encrypted", 8), ("invalid-range", 7),
                                 ("gap", 8), ("missing-variable", 7), ("cycle", 7)):
                output = folder / f"{name}.mkv"
                playlist = f"/media/{name}.m3u8"
                before = set(folder.iterdir())
                expected = requests.copy()
                expected[(playlist, None)] += 1
                expect_status(status, options.cli, output, "--hls", base + playlist)
                if requests != expected or set(folder.iterdir()) != before:
                    raise AssertionError(f"Rejected HLS playlist fetched media or created output {name!r}")
        finally:
            server.shutdown()
            thread.join()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--ffmpeg", default="ffmpeg")
    parser.add_argument("--ffprobe", default="ffprobe")
    arguments = parser.parse_args()
    arguments.cli = arguments.cli.resolve()
    artifacts = Path(__file__).resolve().parents[1] / "_artifacts"
    artifacts.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="hls-smoke-", dir=artifacts) as temporary:
        exercise(arguments, Path(temporary))
    print("C downloader HLS smoke test passed")
