"""Verify native HLS planning with generated, unencrypted media over localhost."""

import argparse
from collections import Counter
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import re
import struct
import tempfile
from threading import Thread

from smoke import compare_remux, make_fixtures, probe, run, split_fragmented_mp4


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
            requests[(self.path, requested_range)] += 1
            data = routes.get(self.path)
            if data is None:
                self.send_error(404)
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
    master = b"""#EXTM3U
#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="other",NAME="Other",URI="unused.m3u8"
#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="sound",NAME="In-band"
#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="sound",NAME="Alternate",URI="../media/audio.m3u8"
#EXT-X-STREAM-INF:BANDWIDTH=40000
unused-variant.m3u8
#EXT-X-STREAM-INF:BANDWIDTH=128000,CODECS="mp4v.20.9,mp4a.40.2",AUDIO="sound"
../media/video.m3u8
"""
    routes = {
        "/catalog/master.m3u8": master,
        "/media/video.m3u8": variant,
        "/media/audio.m3u8": media_playlist("audio.bin", audio_init, [len(audio_data) - audio_init]),
        "/media/combined.bin": shared_data,
        "/media/audio.bin": audio_data,
        "/transport/playlist.m3u8": b"#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXTINF:0.24,\n0.bin\n"
                                     b"#EXTINF:0.24,\n1.bin\n#EXT-X-ENDLIST\n",
        "/transport/0.bin": transport_data[:transport_split],
        "/transport/1.bin": transport_data[transport_split:],
        "/media/live.m3u8": variant.removesuffix(b"#EXT-X-ENDLIST"),
        "/media/encrypted.m3u8": variant.replace(b"#EXT-X-VERSION:7", b"#EXT-X-KEY:METHOD=AES-128,URI=\"key\""),
        "/media/invalid-range.m3u8": variant.replace(b"@" + str(len(init)).encode(), b""),
        "/media/discontinuous.m3u8": variant.replace(b"#EXT-X-VERSION:7", b"#EXT-X-DISCONTINUITY"),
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
            run(options.cli, split, "--hls", base + "/catalog/master.m3u8", "--variant", "1", "--audio-rendition", "1")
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

            for name in ("live", "encrypted", "invalid-range", "discontinuous"):
                output = folder / f"{name}.mkv"
                playlist = f"/media/{name}.m3u8"
                before = set(folder.iterdir())
                run(options.cli, output, "--hls", base + playlist, expect_success=False)
                expected[(playlist, None)] += 1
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
