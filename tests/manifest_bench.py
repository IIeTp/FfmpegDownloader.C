"""Benchmark manifest resolution, memory transport, demux, remux and publication."""

import argparse
import os
import sys
from pathlib import Path
from statistics import median
import tempfile

from smoke import compare_remux, run


def generate(ffmpeg, folder, seconds, size, avc):
    source = [ffmpeg, "-nostdin", "-v", "error", "-f", "lavfi", "-i", f"testsrc2=size={size}:rate=30",
              "-f", "lavfi", "-i", "sine=sample_rate=48000", "-t", str(seconds), "-map", "0:v", "-map", "1:a",
              "-threads:v", "2", "-g", "60", "-bf", "0", "-c:a", "aac"]
    video = (["-c:v", "libx264", "-preset", "ultrafast", "-sc_threshold", "0", "-crf", "24"]
             if avc else ["-c:v", "mpeg4", "-q:v", "5"])
    run(*source, *video, "-f", "dash", "-seg_duration", "2", "-use_timeline", "1", "-use_template", "1",
        "-adaptation_sets", "id=0,streams=v id=1,streams=a", "-hls_playlist", "1",
        "-hls_master_name", "master.m3u8", "stream.mpd", cwd=folder)
    run(*source, *(video if avc else ["-c:v", "mpeg2video", "-q:v", "6"]),
        "-f", "hls", "-hls_time", "2", "-hls_list_size", "0", "playlist.m3u8", cwd=folder)


def files_for(folder, kind):
    patterns = ("playlist.m3u8", "*.ts") if kind == "hls" else ("stream.mpd", "master.m3u8", "media*.m3u8", "*.m4s")
    return sorted(item for pattern in patterns for item in folder.glob(pattern))


def benchmark(args, root, source, kind):
    files = files_for(source, kind)
    extension = "mkv" if args.container == "matroska" else "mp4"
    outputs = [root / f"{kind}-{i}.{extension}" for i in range(2)]
    runners = [args.reference or args.cli, args.cli]
    samples = [[], []]
    for cycle in range(args.runs + 1):
        for i in ((0, 1) if cycle % 2 == 0 else (1, 0)):
            out = outputs[i]
            out.unlink(missing_ok=True)
            flags = [] if args.reference or i == 1 else ["--full"]
            if args.progress:
                flags.append("--progress")
            if args.delay_us:
                flags.append(f"--delay-us={args.delay_us}")
            env = os.environ.copy()
            env.pop("FMD_PROFILE", None)
            if args.profile and not cycle and i:
                env["FMD_PROFILE"] = str(root / f"{kind}.csv")
                env["FMD_PROFILE_PACKETS"] = "1"
            time = run(runners[i], out, kind, str(args.workers), args.container, *flags, *files, env=env)
            if cycle:
                samples[i].append(tuple(map(float, time.split())))
        if not cycle or cycle == args.runs:
            compare_remux(args.ffprobe, outputs[1], outputs[0])
        if not cycle and args.profile:
            path = root / f"{kind}.csv"
            text = path.read_text()
            if "fixture.invalid" in text or not text.endswith("# complete\n"):
                raise AssertionError("invalid or unredacted profile")
            summary = run(sys.executable, "-B", Path(__file__).parents[1] / "tools/profile_report.py", path)
            for key in ("download.segment", "io.copy", "ffmpeg.write", "Track 0:", "Track 1:"):
                if key not in summary:
                    raise AssertionError(f"missing profile data: {key}")
            broken = root / "truncated.csv"
            broken.write_text(text[:-12])
            run(sys.executable, "-B", Path(__file__).parents[1] / "tools/profile_report.py", broken, expect_success=False)
    if args.runs:
        wall, cpu = (
            [median(row[k] for row in sample) for sample in samples] for k in (0, 1))
        print(f"{kind:9} wall {wall[0]:.3f} -> {wall[1]:.3f} ms  {wall[0] / wall[1]:.2f}x  "
              f"CPU {cpu[0]:.3f} -> {cpu[1]:.3f} ms  n={args.runs}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", required=True, type=Path)
    parser.add_argument("--reference", type=Path, help="another manifest-memory build, default: full response mode")
    parser.add_argument("--fixtures", type=Path, help="reuse generated test files")
    parser.add_argument("--work-dir", type=Path)
    parser.add_argument("--runs", type=int, default=5, help="paired runs following one warm-up pair")
    parser.add_argument("--workers", type=int, default=4)
    parser.add_argument("--seconds", type=int, default=60)
    parser.add_argument("--size", default="640x360")
    parser.add_argument("--avc", action="store_true", help="use libx264 for both segment formats")
    parser.add_argument("--progress", action="store_true")
    parser.add_argument("--profile", action="store_true", help="check the first trace for each workload")
    parser.add_argument("--delay-us", type=int, default=0, help="delay before each 16 KiB chunk")
    parser.add_argument("--container", choices=["matroska", "mp4"], default="matroska")
    parser.add_argument("--kinds", nargs="+", choices=["hls", "hls-fmp4", "dash"], default=["hls", "hls-fmp4", "dash"])
    parser.add_argument("--ffmpeg", default="ffmpeg")
    parser.add_argument("--ffprobe", default="ffprobe")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(dir=args.work_dir) as directory:
        root = Path(directory)
        if args.fixtures is None:
            generate(args.ffmpeg, root, args.seconds, args.size, args.avc)
        for kind in args.kinds:
            benchmark(args, root, args.fixtures or root, kind)


if __name__ == "__main__":
    main()
