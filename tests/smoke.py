"""Exercise the downloader with generated, unencrypted media over localhost."""

import argparse
import json
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


def run(*args, cwd=None, env=None, expect_success=True, expected_status=None, timeout=60, stdin=None):
    result = subprocess.run(
        args, cwd=cwd, env=env, stdin=stdin, capture_output=True, encoding="utf-8", errors="replace", timeout=timeout
    )
    if (result.returncode == 0) != expect_success:
        raise AssertionError(
            f"{args!r} exited with {result.returncode}\n{result.stdout}{result.stderr}"
        )
    if expected_status is not None:
        diagnostics = [line for line in result.stderr.splitlines() if line.startswith("ffmpeg-downloader: ")]
        if result.returncode != 1 or len(diagnostics) != 1 or not diagnostics[0].endswith(f"({expected_status})"):
            raise AssertionError(f"{args!r}: expected ({expected_status}), got {result.returncode}\n{result.stderr}")
    return result.stdout


def make_fixtures(ffmpeg, folder):
    shared = folder / "shared.mp4"
    audio = folder / "audio.m4a"
    run(
        ffmpeg, "-v", "error", "-nostdin",
        "-f", "lavfi", "-i", "testsrc2=size=64x48:rate=25",
        "-f", "lavfi", "-i", "sine=frequency=600:sample_rate=48000",
        "-t", "0.48", "-c:v", "mpeg4", "-g", "4", "-bf", "0", "-threads:v", "1",
        "-c:a", "aac", "-movflags", "+empty_moov+frag_keyframe+default_base_moof", shared,
    )
    run(
        ffmpeg, "-v", "error", "-nostdin",
        "-f", "lavfi", "-i", "sine=frequency=1200:sample_rate=48000",
        "-t", "0.48", "-c:a", "aac", "-movflags", "+empty_moov+frag_keyframe", audio,
    )
    return shared, audio


def split_fragmented_mp4(data):
    fragments = []
    offset = 0
    while offset < len(data):
        size, kind = struct.unpack_from(">I4s", data, offset)
        if size < 8 or offset + size > len(data):
            raise AssertionError("Unexpected box size in generated MP4 fixture")
        if kind == b"moof":
            fragments.append(offset)
        offset += size
    if len(fragments) < 2:
        raise AssertionError("Generated MP4 fixture needs at least two fragments")
    first, second = fragments[:2]
    return data[:first], data[first:second], data[second:]


def make_server(routes, parallel_paths):
    overlap = threading.Barrier(len(parallel_paths), timeout=10)

    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):
            body = routes.get(self.path)
            if body is None:
                self.send_error(404)
                return
            if self.path in parallel_paths:
                try:
                    overlap.wait()
                except threading.BrokenBarrierError:
                    self.send_error(503, "Parallel input requests did not overlap")
                    return
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            try:
                self.wfile.write(body)
            except ConnectionError:
                # The downloader may cancel an in-flight request after another request fails.
                pass

        def log_message(self, format, *args):
            pass

    return ThreadingHTTPServer(("127.0.0.1", 0), Handler)


def probe(ffprobe, path):
    result = json.loads(run(
        ffprobe, "-v", "error", "-show_streams", "-show_packets",
        "-show_entries",
        "stream=index,codec_type,codec_name,time_base:packet=stream_index,pts,dts,duration,data_hash",
        "-show_data_hash", "sha256", "-of", "json", path,
    ))
    streams = [
        (stream["index"], stream["codec_type"], stream["codec_name"], stream["time_base"])
        for stream in result["streams"]
    ]
    if [kind for _, kind, _, _ in streams] != ["video", "audio"]:
        raise AssertionError(f"{path.name} has unexpected streams: {streams!r}")
    packets = {index: [] for index, _, _, _ in streams}
    for packet in result["packets"]:
        packets[packet["stream_index"]].append((
            packet.get("pts"), packet.get("dts"), packet.get("duration"), packet["data_hash"],
        ))
    return streams, packets


def compare_remux(ffprobe, actual, reference):
    actual_streams, actual_packets = probe(ffprobe, actual)
    expected_streams, expected_packets = probe(ffprobe, reference)
    if actual_streams != expected_streams:
        raise AssertionError(f"{actual.name}: {actual_streams!r} != {expected_streams!r}")
    for index, expected in expected_packets.items():
        packets = actual_packets[index]
        if not expected or len(packets) != len(expected):
            raise AssertionError(
                f"{actual.name}, stream {index}: {len(packets)} packets, expected {len(expected)}"
            )
        for number, (packet, expected_packet) in enumerate(zip(packets, expected)):
            if packet != expected_packet:
                raise AssertionError(
                    f"{actual.name}, stream {index}, packet {number} (PTS, DTS, duration, SHA256):\n"
                    f"actual   {packet!r}\nexpected {expected_packet!r}"
                )


def check_downloads(options, folder):
    shared, audio = make_fixtures(options.ffmpeg, folder)
    shared_bytes = shared.read_bytes()
    init, first, rest = split_fragmented_mp4(shared_bytes)
    routes = {
        "/init.mp4": init,
        "/part1.m4s": first,
        "/part2.m4s": rest,
        "/video.mp4": shared_bytes,
        "/audio.m4a": audio.read_bytes(),
        "/invalid.mp4": b"invalid media",
    }

    reference_shared = folder / "reference-shared.mkv"
    reference_separate = folder / "reference-separate.mkv"
    run(
        options.ffmpeg, "-v", "error", "-nostdin", "-i", shared,
        "-map", "0:v:0", "-map", "0:a:0", "-c", "copy", reference_shared,
    )
    run(
        options.ffmpeg, "-v", "error", "-nostdin", "-i", shared, "-i", audio,
        "-map", "0:v:0", "-map", "1:a:0", "-c", "copy", reference_separate,
    )

    output_dir = folder / "downloads"
    output_dir.mkdir()
    env = os.environ | {
        "NO_PROXY": "127.0.0.1",
        "no_proxy": "127.0.0.1",
        "TMP": str(output_dir),
        "TEMP": str(output_dir),
        "TMPDIR": str(output_dir),
    }
    with make_server(routes, {"/video.mp4", "/audio.m4a"}) as server:
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        try:
            base_url = f"http://127.0.0.1:{server.server_port}"

            def download(name, *args, succeeds=True, expected_status=None):
                output = output_dir / name
                before = set(output_dir.iterdir())
                run(
                    options.cli, output, *args, cwd=output_dir, env=env,
                    expect_success=succeeds, expected_status=expected_status,
                )
                expected = before | {output} if succeeds else before
                after = set(output_dir.iterdir())
                if after != expected:
                    raise AssertionError(
                        f"{name}: unexpected files {after - expected!r}, missing {expected - after!r}"
                    )
                return output

            playlist = (
                "--input", base_url + "/init.mp4",
                "--segment", base_url + "/part1.m4s",
                "--segment", base_url + "/part2.m4s",
            )
            shared_output = download(
                "видео.mkv", *playlist, "--video", "0", "--audio", "0", "--parallel", "2",
            )
            compare_remux(options.ffprobe, shared_output, reference_shared)
            separate_output = download(
                "separate.mkv",
                "--input", base_url + "/video.mp4",
                "--input", base_url + "/audio.m4a",
                "--video", "0", "--audio", "1", "--parallel", "2",
            )
            compare_remux(options.ffprobe, separate_output, reference_separate)

            published = shared_output.read_bytes()
            download("видео.mkv", *playlist, "--video", "0", "--audio", "0", succeeds=False, expected_status=6)
            if shared_output.read_bytes() != published:
                raise AssertionError("An output collision modified the existing file")
            download(
                "missing.mkv", *playlist, "--segment", base_url + "/missing.m4s",
                "--video", "0", "--audio", "0", succeeds=False, expected_status=3,
            )
            download(
                "invalid.mkv", "--input", base_url + "/invalid.mp4",
                "--video", "0", "--audio", "0", succeeds=False, expected_status=5,
            )
        finally:
            server.shutdown()
            thread.join()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True, help="Path to ffmpeg-downloader")
    parser.add_argument("--ffmpeg", default="ffmpeg")
    parser.add_argument("--ffprobe", default="ffprobe")
    options = parser.parse_args()
    options.cli = options.cli.resolve()
    artifacts = Path(__file__).resolve().parents[1] / "_artifacts"
    artifacts.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="smoke-", dir=artifacts) as folder:
        check_downloads(options, Path(folder))
    print("C downloader smoke test passed")


if __name__ == "__main__":
    main()
