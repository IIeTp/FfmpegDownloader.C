"""Verify raw manifest parsing and transport scoping with no curl dependency."""

import argparse
import json
from pathlib import Path
import subprocess
import tempfile


def packets(ffprobe, path):
    result = subprocess.run(
        [ffprobe, "-v", "error", "-select_streams", "v:0", "-show_packets",
         "-show_entries", "packet=pts,dts,duration,data_hash", "-show_data_hash", "sha256", "-of", "json", path],
        check=True, capture_output=True, text=True, timeout=20,
    )
    return json.loads(result.stdout)["packets"]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", required=True)
    parser.add_argument("--ffmpeg", required=True)
    parser.add_argument("--ffprobe", required=True)
    args = parser.parse_args()
    artifacts = Path(__file__).resolve().parents[1] / "_artifacts"
    artifacts.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="manifest-contract-", dir=artifacts) as tmp:
        folder = Path(tmp)
        media = folder / "source.ts"
        subprocess.run(
            [args.ffmpeg, "-hide_banner", "-loglevel", "error", "-f", "lavfi", "-i", "testsrc2=size=64x48:rate=25",
             "-t", "1", "-c:v", "mpeg2video", "-bf", "0", "-f", "mpegts", media],
            check=True, timeout=20,
        )
        same = folder / "same.mkv"
        cross = folder / "cross.mkv"
        replacement = folder / "replacement.mkv"
        invalid = folder / "invalid.mkv"
        subprocess.run([args.cli, media, same, cross, replacement, invalid], check=True, timeout=10)
        same_packets = packets(args.ffprobe, same)
        if len(same_packets) != 25 or not all("data_hash" in packet for packet in same_packets):
            raise AssertionError("Unexpected packet sequence in same-origin manifest output")
        for output in (cross, replacement):
            if packets(args.ffprobe, output) != same_packets:
                raise AssertionError(f"{output.name} changed the selected packets or timing")
        if invalid.exists() or any(folder.glob("*.part.*")):
            raise AssertionError("Manifest test left a partial output")


if __name__ == "__main__":
    main()
