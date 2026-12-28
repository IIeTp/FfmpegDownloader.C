"""Prove stream overlap on one TLS socket and compare the resulting MKV packets."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import tempfile

from manifest_bench import generate, loopback_tls
from smoke import compare_remux


def exercise(args, folder, ports):
    env = dict(os.environ, FMD_TEST_HTTPS_CA_FILE=str(folder / "loopback.pem"))

    def fetch(group, version=None, *, port=0, parallel=20, dash=False, failure=None):
        output = folder / f"{group}.mkv"
        source = "stream.mpd" if dash else "playlist.m3u8"
        scheme = "http" if port == 2 else "https"
        command = [args.cli, output, "--dash" if dash else "--hls",
                   f"{scheme}://127.0.0.1:{ports[port]}/{group}/{source}",
                   "--parallel", str(parallel), "--container", "matroska", "--progress-summary"]
        if version:
            command.extend(["--http-version", version])
        result = subprocess.run(command, env=env, capture_output=True, text=True, timeout=12)
        if "libcurl was built without HTTP/2" in result.stderr:
            raise SystemExit(77)
        if failure is not None:
            if result.returncode != 1 or not any(f"({code})" in result.stderr for code in failure):
                raise AssertionError(f"{group} expected {failure}: {result.stderr}")
            if output.exists() or list(folder.glob(output.name + ".part.*")):
                raise AssertionError("A failed transfer left a partial output")
        elif result.returncode or "segments=" not in result.stdout:
            raise AssertionError(f"{group}: {result.stdout} {result.stderr}")
        return output

    strict = fetch("strict-20", "2")
    auto = fetch("auto-20")
    legacy = fetch("legacy-4", "1.1", parallel=4)
    fallback = fetch("fallback-4", "auto", port=1, parallel=4)
    limited = fetch("h2c-3", "2", port=2)
    for output in (strict, auto, fallback, limited):
        compare_remux(args.ffprobe, output, legacy)
    if args.dash:
        compare_remux(args.ffprobe, fetch("dash-0", "2", dash=True),
                      fetch("reference-0", "1.1", dash=True))
    fetch("cancel-4", "2", parallel=4, failure=(3,))
    # libcurl 8.10+ offers only h2 via ALPN, so TLS can fail before HTTP.
    # Older builds can negotiate HTTP/1.1 and must reject the response.
    fetch("refuse-0", "2", port=1, failure=(8, 10))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("node", "cli", "ffmpeg", "ffprobe"):
        parser.add_argument("--" + name, required=True)
    parser.add_argument("--dash", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as directory:
        folder = Path(directory)
        loopback_tls(folder)
        generate(args.ffmpeg, folder, 12, "160x90", False, segment_ms=500)
        fixture = Path(__file__).resolve().with_name("http2_origin.cjs")
        with subprocess.Popen([args.node, fixture], cwd=folder, stdout=subprocess.PIPE, text=True) as server:
            try:
                exercise(args, folder, json.loads(server.stdout.readline()))
            finally:
                server.terminate()
        events = [json.loads(line) for line in (folder / "requests.jsonl").read_text().splitlines()]
        for group in ("strict-20", "auto-20", "legacy-4", "fallback-4", "cancel-4", "h2c-3", "dash-0"):
            if group == "dash-0" and not args.dash:
                continue
            rows = [e for e in events if e["group"] == group]
            sockets = {e["socket"] for e in rows}
            versions = {e["version"] for e in rows}
            target = int(group.split("-")[1])
            if not rows or (target and max(e["waiting"] for e in rows) < target - 1):
                raise AssertionError(f"Missing concurrent requests in {group}")
            if group in ("legacy-4", "fallback-4"):
                if versions != {"1.1"} or len(sockets) < 4:
                    raise AssertionError(f"Expected parallel HTTP/1.1 in {group}: {versions}, {sockets}")
            elif versions != {"2.0"} or len(sockets) != 1:
                raise AssertionError(f"Expected multiplexed HTTP/2 in {group}: {versions}, {sockets}")
            if target and not any(e.get("range") == "bytes=0-" for e in rows):
                raise AssertionError(f"Missing range probe in {group}")
            print(group, versions, "connections", len(sockets), "requests", len(rows))


if __name__ == "__main__":
    main()
