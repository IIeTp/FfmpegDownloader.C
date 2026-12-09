"""Verify early muxing and cancellation with a caller-provided file transport."""

import argparse
from pathlib import Path
import subprocess
import tempfile
import time


def wait_for_packets(process, output):
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        if process.poll() is not None:
            raise RuntimeError(f"Mux exited before the final segment: {process.returncode}")
        for stage in output.parent.glob(output.name + ".part.*"):
            try:
                # Larger than the seekable Matroska header and the AVIO buffer.
                if stage.stat().st_size >= 65536:
                    return
            except FileNotFoundError:
                pass
        time.sleep(0.01)
    raise TimeoutError("MKV received no packets while the last segment was blocked")


def run_case(cli, folder, files, mode, expected_status):
    output = folder / f"{mode}.mkv"
    gate = folder / f"{mode}.gate"
    args = [cli, output, mode, gate, *files]
    with subprocess.Popen(args, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as process:
        try:
            if mode != "fail":
                wait_for_packets(process, output)
                assert not output.exists()
                gate.touch()
            _, stderr = process.communicate(timeout=10)
        finally:
            if process.poll() is None:
                process.kill()
                process.communicate()
        assert process.returncode == expected_status, stderr.decode(errors="replace")
    assert output.exists() == (expected_status == 0)
    assert not list(folder.glob(output.name + ".part.*"))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", required=True)
    parser.add_argument("--ffmpeg", required=True)
    args = parser.parse_args()
    artifacts = Path(__file__).resolve().parents[1] / "_artifacts"
    artifacts.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=artifacts) as tmp:
        folder = Path(tmp)
        pattern = str(folder / "part%02d.ts")
        subprocess.run(
            [args.ffmpeg, "-hide_banner", "-loglevel", "error", "-f", "lavfi", "-i",
             "testsrc2=size=480x270:rate=25", "-t", "12", "-c:v", "mpeg2video", "-g", "25",
             "-q:v", "2", "-f", "segment", "-segment_time", "1", pattern],
            check=True, timeout=30,
        )
        files = sorted(folder.glob("part*.ts"))
        assert len(files) == 12, len(files)
        for mode, status in (("gate", 0), ("cancel", 4), ("fail", 3)):
            run_case(args.cli, folder, files, mode, status)
        subprocess.run(
            [args.ffmpeg, "-hide_banner", "-loglevel", "error", "-xerror", "-i", str(folder / "gate.mkv"),
             "-map", "0:v:0", "-f", "null", "-"],
            check=True, timeout=20,
        )


if __name__ == "__main__":
    main()
