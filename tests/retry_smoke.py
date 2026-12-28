"""Exercise downloader retries through the injected curl transport."""

import argparse
import csv
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
import sys
import tempfile
import threading
import time

from smoke import compare_remux, make_fixtures, run, split_fragmented_mp4


def check_attempts(profile, expected, backoff):
    with profile.open(newline="") as stream:
        rows = list(csv.DictReader(stream))
    attempts = sorted((int(e["http_status"]), int(e["accepted_offset"]), int(e["bytes"]))
                      for e in rows if e["operation"] == "transport.fetch")
    waits = [int(e["wall_ns"]) for e in rows if e["operation"] == "wait.retry"]
    failures = [e for e in rows if e["operation"] == "transfer.attempt" and int(e["status"])]
    if attempts != sorted(expected) or len(waits) != 1 or waits[0] < backoff * 1e9 - 1000000 or len(failures) != 1:
        raise AssertionError(f"Unexpected attempts {attempts}, retry waits {waits}, failures {failures}")
    summary = run(sys.executable, "-B", Path(__file__).parents[1] / "tools/profile_report.py", profile)
    if "retry waits 1" not in summary or "HTTP connections:" not in summary:
        raise AssertionError("Missing retry or HTTP connection summary")


def exercise(options, folder):
    media, _ = make_fixtures(options.ffmpeg, folder)
    payload = media.read_bytes()
    reference = folder / "reference.mkv"
    run(options.ffmpeg, "-v", "error", "-nostdin", "-i", media, "-map", "0:v:0", "-map", "0:a:0", "-c", "copy", reference)
    probe_media = folder / "probe.ts"
    run(options.ffmpeg, "-v", "error", "-nostdin", "-f", "lavfi", "-i", "testsrc2=size=64x48:rate=25",
        "-f", "lavfi", "-i", "sine=frequency=600:sample_rate=48000", "-t", "0.48", "-c:v", "mpeg2video",
        "-bf", "0", "-c:a", "mp2", "-f", "mpegts", probe_media)
    probe_payload = probe_media.read_bytes()
    probe_length = len(probe_payload)
    probe_partial = probe_length // 2
    probe_reference = folder / "probe-reference.mkv"
    run(options.ffmpeg, "-v", "error", "-nostdin", "-copyts", "-i", probe_media,
        "-map", "0:v:0", "-map", "0:a:0", "-c", "copy", "-avoid_negative_ts", "make_zero",
        "-flush_packets", "1", "-max_interleave_delta", "10000000", probe_reference)
    requests = []
    range_requests = []
    probe_requests = []
    invalid_requests = []
    initialization = len(split_fragmented_mp4(payload)[0])
    media_length = len(payload) - initialization
    partial_size = media_length // 2
    playlist = (
        '#EXTM3U\n#EXT-X-VERSION:7\n#EXT-X-TARGETDURATION:1\n'
        f'#EXT-X-MAP:URI="range.mp4",BYTERANGE="{initialization}@0"\n'
        f'#EXTINF:0.48,\n#EXT-X-BYTERANGE:{media_length}@{initialization}\nrange.mp4\n#EXT-X-ENDLIST\n'
    ).encode()
    probe_playlist = b"#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXTINF:0.48,\nprobe.ts\n#EXT-X-ENDLIST\n"

    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):
            if self.path == "/range.m3u8":
                self.send_body(playlist)
                return
            if self.path == "/range.mp4":
                self.send_range()
                return
            if self.path == "/probe.m3u8":
                self.send_body(probe_playlist)
                return
            if self.path == "/ignore.m3u8":
                self.send_body(probe_playlist.replace(b"probe.ts", b"ignore.ts"))
                return
            if self.path == "/invalid-range.m3u8":
                self.send_body(probe_playlist.replace(b"probe.ts", b"invalid-range.ts"))
                return
            if self.path == "/invalid-range.ts":
                invalid_requests.append(self.headers.get("Range"))
                self.send_response(206)
                self.send_header("Content-Range", "bytes 1-3/4")
                self.send_header("Content-Length", "3")
                self.end_headers()
                self.wfile.write(b"bad")
                return
            if self.path in ("/probe.ts", "/ignore.ts"):
                self.send_probe()
                return
            requests.append(time.monotonic())
            if len(requests) == 1:
                self.send_response(503)
                self.send_header("Retry-After", "3")
                self.send_header("Content-Length", "5")
                self.end_headers()
                return
            self.send_body(payload)

        def send_body(self, body):
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def send_range(self):
            range_header = self.headers["Range"]
            start, end = map(int, range_header.removeprefix("bytes=").split("-"))
            range_requests.append((start, end, self.headers.get("If-Range")))
            self.send_response(206)
            self.send_header("ETag", '"fixture-v1"')
            self.send_header("Content-Range", f"bytes {start}-{end}/{len(payload)}")
            self.send_header("Content-Length", str(end - start + 1))
            self.end_headers()
            body_end = start + partial_size if start == initialization else end + 1
            self.wfile.write(payload[start:body_end])

        def send_probe(self):
            byte_range = self.headers.get("Range")
            validator = self.headers.get("If-Range")
            probe_requests.append((self.path, byte_range, validator))
            if self.path == "/ignore.ts":
                self.send_body(probe_payload)
                return
            if byte_range == "bytes=0-":
                start = 0
                count = probe_partial
            elif byte_range == f"bytes={probe_partial}-{probe_length - 1}" and validator == '"probe-v1"':
                start = probe_partial
                count = probe_length - start
            else:
                self.send_error(416)
                return
            self.send_response(206)
            self.send_header("ETag", '"probe-v1"')
            self.send_header("Content-Range", f"bytes {start}-{probe_length - 1}/{probe_length}")
            self.send_header("Content-Length", str(probe_length - start))
            self.end_headers()
            self.wfile.write(probe_payload[start:start + count])

        def log_message(self, *_):
            pass

    with ThreadingHTTPServer(("127.0.0.1", 0), Handler) as server:
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        try:
            base_url = f"http://127.0.0.1:{server.server_port}"
            output = folder / "recovered.mkv"
            profile = folder / "recovered.csv"
            run(options.cli, output, "--input", base_url + "/video.mp4", "--video", "0", "--audio", "0",
                env=dict(os.environ, FMD_PROFILE=str(profile)) if options.profile else None)
            if options.profile:
                check_attempts(profile, [(503, 0, 0), (200, 0, len(payload))], 3)
            if len(requests) != 2 or requests[1] - requests[0] < 2.9:
                raise AssertionError(f"Expected a single retry respecting Retry-After, saw {requests}")
            compare_remux(options.ffprobe, output, reference)

            ranged_output = folder / "resumed.mkv"
            profile = folder / "resumed.csv"
            run(options.cli, ranged_output, "--hls", base_url + "/range.m3u8",
                env=dict(os.environ, FMD_PROFILE=str(profile)) if options.profile else None)
            if options.profile:
                check_attempts(profile, [(206, 0, initialization), (206, 0, partial_size),
                                         (206, partial_size, media_length - partial_size)], 2)
            expected_ranges = [
                (0, initialization - 1, None),
                (initialization, len(payload) - 1, None),
                (initialization + partial_size, len(payload) - 1, '"fixture-v1"'),
            ]
            if sorted(range_requests) != expected_ranges:
                raise AssertionError(f"Expected one If-Range continuation, saw {range_requests}")
            compare_remux(options.ffprobe, ranged_output, reference)

            for name in ("probe", "ignore"):
                prepared_output = folder / f"{name}.mkv"
                run(options.cli, prepared_output, "--hls", base_url + f"/{name}.m3u8")
                compare_remux(options.ffprobe, prepared_output, probe_reference)
            expected_probes = [
                ("/probe.ts", "bytes=0-", None),
                ("/probe.ts", f"bytes={probe_partial}-{probe_length - 1}", '"probe-v1"'),
                ("/ignore.ts", "bytes=0-", None),
            ]
            if probe_requests != expected_probes:
                raise AssertionError(f"Expected validated and ignored open-ended probes, saw {probe_requests}")
            invalid_output = folder / "invalid-range.mkv"
            run(options.cli, invalid_output, "--hls", base_url + "/invalid-range.m3u8",
                expect_success=False, expected_status=14)
            if invalid_requests != ["bytes=0-"] or invalid_output.exists():
                raise AssertionError(f"Contradictory 206 should fail after one attempt, saw {invalid_requests}")
        finally:
            server.shutdown()
            thread.join()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--profile", action="store_true")
    parser.add_argument("--ffmpeg", default="ffmpeg")
    parser.add_argument("--ffprobe", default="ffprobe")
    arguments = parser.parse_args()
    artifacts = Path(__file__).resolve().parents[1] / "_artifacts"
    artifacts.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="retry-smoke-", dir=artifacts) as temporary:
        exercise(arguments, Path(temporary))
