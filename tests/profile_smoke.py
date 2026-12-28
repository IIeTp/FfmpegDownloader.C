"""Verify late annotations across page boundaries and exhaustion of the trace budget."""

from contextlib import redirect_stdout
from io import StringIO
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).parents[1] / "tools"))
from profile_report import events, pipeline_activity


def check_concurrency():
    # One request crosses the final dispatch. Two requests on input 1
    # share an endpoint, so they never occupy two slots simultaneously.
    transfers = [(1, 9, 0), (3, 5, 1), (5, 9, 1), (7, 7, 0)]
    output = StringIO()
    with redirect_stdout(output):
        pipeline_activity({}, [(a * 1000000, b * 1000000, i) for a, b, i in transfers], 5000000)
    for line in ("mean 1.75 active, peak 2", "Input 0 fetches: mean 1.00 active, peak 1",
                 "Input 1 fetches: mean 0.75 active, peak 1", "Before last dispatch: 4.000 ms, mean 1.50",
                 "After last dispatch: 4.000 ms, mean 2.00"):
        if line not in output.getvalue():
            raise AssertionError(output.getvalue())


def check_pages(trace):
    count = 0
    for row in events(trace):
        count += 1
        if count == 1:
            if not 0 < row["trace_bytes"] <= row["trace_limit_bytes"] <= 16 * 1048576:
                raise AssertionError("incorrect trace memory accounting")
            continue
        index, offset = divmod(count - 2, 5)
        if row["segment"] != index + 1 or row["input"] != 1:
            raise AssertionError("incorrect source across pages")
        if offset == 0:
            if index % 2:
                valid = row["accepted_offset"] == index and row["http_status"] == 206
            else:
                valid = row["pts"] == row["dts"] == index and row["demux_position"] == 2 * index
        elif offset == 1:
            valid = row["lookup_us"] == index and row["new_connections"] == 5
        else:
            valid = row["bytes"] == offset - 2
        if not valid:
            raise AssertionError(f"incorrect data at event {count}")
    if count != 50001:
        raise AssertionError(f"unexpected event count {count}")


def check_export(trace):
    dest = trace.with_suffix(".json")
    report = Path(__file__).parents[1] / "tools/profile_report.py"
    subprocess.run([sys.executable, "-B", report, trace, "--trace", dest], check=True,
                   stdout=subprocess.DEVNULL, timeout=30)
    with dest.open() as stream:
        timeline = json.load(stream)
    for row, item in zip(events(trace), timeline, strict=True):
        if (item["tid"] != row["thread"] or item["name"] != row["operation"] or
                item["ts"] != row["start_ns"] / 1000 or item["dur"] != row["wall_ns"] / 1000 or
                item["args"] != {key: value for key, value in row.items() if value != ""}):
            raise AssertionError("incorrect timeline event")


def main():
    check_concurrency()
    with tempfile.TemporaryDirectory() as folder:
        full = Path(folder) / "complete.csv"
        short = Path(folder) / "truncated.csv"
        workers = Path(folder) / "workers.csv"
        env = dict(os.environ, FMD_PROFILE=str(workers), FMD_PROFILE_LIMIT_MIB="1")
        subprocess.run([sys.argv[1], "--workers"], env=env, check=True, timeout=30)
        responses = [row for row in events(workers) if row["operation"] == "http.perform"]
        if (len({row["thread"] for row in responses}) != 23 or
                sorted((row["input"], row["lookup_us"]) for row in responses) != [(i + 1, i) for i in range(23)]):
            raise AssertionError("incorrect per-thread trace ownership")
        check_export(workers)
        for trace, limit in ((full, 16), (short, 1)):
            env = dict(os.environ, FMD_PROFILE=str(trace), FMD_PROFILE_PACKETS="1", FMD_PROFILE_LIMIT_MIB=str(limit))
            subprocess.run([sys.argv[1]], env=env, check=True, timeout=30)
        check_pages(full)
        try:
            for _ in events(short):
                pass
        except ValueError as exc:
            if "incomplete trace" not in str(exc):
                raise
        else:
            raise AssertionError("a trace over budget was accepted")


if __name__ == "__main__":
    main()
