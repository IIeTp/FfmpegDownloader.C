"""Verify late annotations across page boundaries and exhaustion of the trace budget."""

from contextlib import redirect_stdout
import csv
from io import StringIO
import json
import os
from pathlib import Path
from types import SimpleNamespace
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).parents[1] / "tools"))
from profile_report import (BodyGaps, ByteTiming, delivery_midpoint, events, manifest_activity, mean_capacity, packet_delay,
                            PacketTail, pipeline_activity, QueueStats, read_ahead, ReaderBatches, ReceiveGap,
                            receive_rates, split_waits, StagingWrites,
                            startup_delivery, tail_activity, unread_payloads, wait_delivery, write_delays)
from manifest_bench import (check_source_activity, http_progress, http_usage, memory_sample, paired_timing, run_order,
                            sample_labels, SourceActivity, SOURCE_EDGES, SOURCE_METRICS, startup_times, video_connections)


def check_pairs():
    # A missing connection count must not look like a reused connection.
    # One request may open more than one connection.
    groups = StringIO()
    with redirect_stdout(groups):
        video_connections(("manifest to packet ms", "first video connections", "first video TTFB ms"),
                          [[(80, 0, 20), (100, 0, -1), (200, 1, 50), (9, -1, 0)],
                           [(100, 1, -1), (120, 2, -1)]])
    if groups.getvalue().splitlines() != [
            "  First video reference reused 2/4, median TTFB 20.000 ms, manifest to packet 90.000 ms",
            "  First video reference new 1/4, median TTFB 50.000 ms, manifest to packet 200.000 ms",
            "  First video candidate new 2/2, median TTFB unavailable, manifest to packet 110.000 ms"]:
        raise AssertionError(groups.getvalue())

    if [run_order(i) for i in range(3)] != [(0, 1), (1, 0), (0, 1)]:
        raise AssertionError("incorrect warm-up or pair order")
    # Independent medians rise from 100 to 101, even though two of the
    # three runs get faster. The median paired change is -1.
    before = [(10, 100), (20, 200), (30, 50)]
    after = [(10, 99), (20, 150), (30, 101)]
    if paired_timing([before, after], 1) != (-1, 49, 2):
        raise AssertionError("incorrect paired timing or median absolute deviation")
    if paired_timing([before, after], 0) != (0, 0, 0):
        raise AssertionError("ties counted as wins")


def check_usage():
    before = SimpleNamespace(ru_utime=1, ru_stime=0.25, ru_minflt=20, ru_nvcsw=7, ru_nivcsw=14)
    after = SimpleNamespace(ru_utime=1.5, ru_stime=0.375, ru_minflt=29, ru_nvcsw=15, ru_nivcsw=17)
    args = SimpleNamespace(http=True, startup=False)
    row = dict(zip(sample_labels(args), (700, *http_usage(before, after)), strict=True))
    if row != {"wall ms": 700, "cpu ms": 625, "system ms": 125, "minor faults": 9,
               "voluntary switches": 8, "involuntary switches": 3}:
        raise AssertionError(f"incorrect HTTP process counters: {row}")
    args.progress = True
    summary = "events=7 segments=2/2 bytes=42000000\n"
    values = (700, *http_usage(before, after), *http_progress(summary, 0.7))
    measured = dict(zip(sample_labels(args), values, strict=True))
    if measured != {**row, "segment bytes": 42000000, "end-to-end MB/s": 60}:
        raise AssertionError(f"incorrect HTTP progress metrics: {measured}")
    for invalid in ("", summary.replace("2/2", "1/2"), summary.replace("events=7", "events=6")):
        try:
            http_progress(invalid, 0.7)
        except AssertionError:
            continue
        raise AssertionError("accepted incomplete progress summary")
    args.http = False
    if sample_labels(args) != ("wall ms", "cpu ms"):
        raise AssertionError("memory transport does not collect child usage")


def check_reservations():
    activity = SourceActivity()
    # Two consecutive reservations, a gap of 2 ms and a final partial chunk.
    activity.record(1000, 1001000, 10000)
    activity.record(1001000, 2001000, 10000)
    activity.record(4001000, 4401000, 4000)
    row = dict(zip(SOURCE_METRICS, activity.take(), strict=True))
    if row != {"source bytes": 24000, "source chunks": 3, "source busy ms": 2.4, "source gap ms": 2.0}:
        raise AssertionError(row)
    # The server clock is the same monotonic clock that bounds the client run.
    activity.record(6000000, 6200000, 2000)
    activity.record(6300000, 6800000, 5000)
    activity.process_ns = (5000000, 7100000)
    sample = activity.take()
    if sample != (7000, 2, 0.7, 0.1, 1, 0.3) or abs(sum(sample[2:]) - 2.1) > 1e-9:
        raise AssertionError("incorrect time around the source reservations")
    # Exclude the pause between processes from the next measurement.
    activity.record(10000000, 11000000, 10000)
    if activity.take() != (10000, 1, 1.0, 0.0):
        raise AssertionError("source reservations leaked into the next run")
    for outside in ((2, 4), (0, 2)):
        activity = SourceActivity()
        activity.record(1, 3, 1)
        activity.process_ns = outside
        try:
            activity.take()
        except AssertionError:
            continue
        raise AssertionError("accepted a reservation outside the client lifetime")
    rows = [dict(operation="manifest.fetch", bytes="10"), dict(operation="download.segment", bytes="1025")]
    # Round up each reservation separately at 3 MB/s, including the final one-byte chunk.
    check_source_activity(rows, (1035, 3, (3334 + 341334 + 334) / 1e6, 0), 1, 3)
    if memory_sample("1.234 2.345", False, False) != ((1.234, 2.345), ()):
        raise AssertionError("unpaced memory runner changed its output")
    counters = "6.000 3.000 10000 4 1000000 2000000 0 3000000"
    for raw, paced in [(counters, False), ("1 2", True), (counters.replace("6.000", "6.001"), True),
                       (counters.replace("0 3000000", "-1 3000001"), True)]:
        try:
            memory_sample(raw, paced, False)
        except AssertionError:
            continue
        raise AssertionError("accepted invalid memory source counters")
    for startup in (False, True):
        sample = memory_sample(counters, True, startup)
        source = (10000, 4, 1, 2) if startup else (10000, 4, 1, 2, 0, 3)
        if sample != ((6, 3), source):
            raise AssertionError("memory source timings or units differ")
        args = SimpleNamespace(http=True, startup=startup, source_mbps=0)
        original = sample_labels(args)
        args.source_mbps = 10
        if sample_labels(args) != original + SOURCE_METRICS + (() if startup else SOURCE_EDGES):
            raise AssertionError("missing source statistics")


def check_startup(path):
    # A legacy header with reordered columns, without HTTP or queue fields.
    sample = """thread,operation,segment,input,wall_ns,start_ns,status,bytes
1,manifest.hls,0,0,1000000,0,0,0
2,download.segment,1,1,2000000,1000000,0,3000
2,transport.fetch,1,1,2000000,1000000,0,3000
2,buffer.alloc,1,1,0,1100000,0,4096
1,wait.window,0,0,500000,1200000,0,0
1,io.copy,1,1,1000,2000000,0,1000
1,ffmpeg.write,1,1,1000,2100000,0,1000
1,io.write,0,0,2000000,2500000,0,1000
1,buffer.free,1,1,0,4600000,0,4096
1,output.publish,0,0,10000,5000000,0,0
"""
    footer = "# complete\n"
    path.write_text(sample + footer)
    labels = sample_labels(SimpleNamespace(http=True, startup=True))
    result = dict(zip(labels, startup_times(path, "hls", True), strict=True))
    expected = {"planning ms": 1, "first video read ms": 1, "download MB/s": 1.5, "tail output I/O ms": 1.5,
                "window wait ms": 0.5, "mean free slots": -1, "peak pending media": -1, "new connections": -1,
                "before own fetch %": 100, "after last fetch %": 0, "max write gap ms": -1,
                "pre-packet bytes": -1, "unread at packet %": -1,
                "tail packet wait ms": 0, "tail trailer ms": 0, "tail shutdown ms": 0,
                "written at half %": -1, "midpoint lag ms": -1, "segment waits": 0, "repeat waits": -1,
                "segment timeouts": -1, "repeats after timeout": -1,
                "video tail read bytes": 0, "video tail read %": 0, "video tail segments": 0,
                "staging write calls": 1, "mean write KiB": 1000 / 1024, "staging write ms": 2,
                "video matched bytes": 0, "video receive to publish ms": -1, "video publish to AVIO ms": -1,
                "median write ms": 2, "p95 write ms": 2, "max write ms": 2, "slow write share %": 100,
                "max receive gap ms": -1, "gap mean fetches": -1, "gap without fetch ms": -1,
                "gap reader wait ms": -1, "gap window wait ms": -1,
                "to first write packets": 1, "to first write bytes": 1000, "to first write wait ms": 0}
    for key, value in expected.items():
        if result[key] != value:
            raise AssertionError(f"wrong legacy startup metric {key} {result[key]}")
    # Older reader-result waits do not identify use or expiry of a timer.
    timer_labels = ("mux waits", "mux timeouts")
    for statuses, expected_counts in (([], (0, 0)), ([0, 2], (2, -1)),
                                      ([1, 2, 1], (3, 1)), ([1, 1], (2, 0))):
        extra = "".join(f"1,{op},0,0,10,1100000,{status},0\n" for op, status in
                        zip(("wait.reader_open", "wait.packet", "wait.packet"), statuses))
        path.write_text(sample + extra + footer)
        timed = dict(zip(labels, startup_times(path, "hls", True), strict=True))
        if tuple(timed[key] for key in timer_labels) != expected_counts:
            raise AssertionError("incorrect cancellation polling during reader-result waits")
    # The first third reaches the receiver at 1.1 ms, the rest at 1.4.
    # All bytes are published at 1.7 ms and copied at 2 or 2.6 ms.
    blocks = """2,download.receive,1,1,1,1100000,0,1000
2,download.receive,1,1,1,1400000,0,2000
2,buffer.publish,1,1,100000,1600000,0,3000
1,io.copy,1,1,1000,2600000,0,2000
2,download.receive,1,2,1,1500000,0,100
"""
    path.write_text(sample + blocks + footer)
    delays = dict(zip(labels, startup_times(path, "hls", True), strict=True))
    if (delays["video matched bytes"] != 3000 or delays["video receive to publish ms"] != 0.4 or
            delays["video publish to AVIO ms"] != 0.7):
        raise AssertionError("incorrect byte-weighted delays")
    if (delays["max receive gap ms"] != 0.299999 or delays["gap mean fetches"] != 1 or
            delays["gap window wait ms"] != 0.2 or delays["gap without fetch ms"] or delays["gap reader wait ms"]):
        raise AssertionError("incorrect activity in receive gap")
    path.write_text(sample + blocks + "2,download.receive,1,1,1,1100000,0,100\n" + footer)
    if dict(zip(labels, startup_times(path, "hls", True), strict=True))["video matched bytes"]:
        raise AssertionError("included a discarded prefix in mean byte delay")
    # Keep only time between the last segment completion at 3 ms and publication at 5 ms.
    # A trailer can contain writes. Their time is included in both metrics.
    tail = """1,wait.packet,0,0,100000,2200000,0,0
1,wait.packet,0,0,1000000,2500000,0,0
1,wait.packet,0,0,100000,3500000,0,0
1,ffmpeg.trailer,0,0,900000,3600000,0,0
1,io.write,0,0,400000,4000000,0,1000
1,download.finish,0,0,700000,4500000,0,0"""
    path.write_text(sample.replace("1,io.write,0,0,2000000,2500000,0,1000", tail) + footer)
    clipped = dict(zip(labels, startup_times(path, "hls", True), strict=True))
    if [clipped[key] for key in ("tail packet wait ms", "tail trailer ms", "tail output I/O ms",
                                 "tail shutdown ms")] != [0.6, 0.9, 0.4, 0.5]:
        raise AssertionError(clipped)
    if clipped["to first write wait ms"] != 1.2:
        raise AssertionError("incorrect packet wait before the first write")
    # Count the copy at the boundary, exclude one already underway and
    # ignore another input. Multiple copies can come from the same segment.
    buffered = """3,io.copy,1,1,100000,2950000,0,500
1,io.copy,2,1,50000,3000000,0,250
1,io.copy,2,1,50000,3050000,0,150
1,io.copy,3,1,50000,3100000,0,100
2,io.copy,1,2,50000,3150000,0,900
"""
    path.write_text(sample + buffered + footer)
    copied = dict(zip(labels, startup_times(path, "hls", True), strict=True))
    if [copied[key] for key in ("video tail read bytes", "video tail read %", "video tail segments")] != [500, 25, 2]:
        raise AssertionError("incorrect segment reads after all downloads")
    # Ignore the background reader's wait. Include both submissions, even
    # when the write starts inside the second call and inputs differ.
    initial = """2,wait.segment,1,1,380000,2110000,0,0
1,wait.segment,1,1,150000,2150000,0,0
1,ffmpeg.write,1,2,2200000,2400000,0,750
1,io.write,0,0,2000000,2500000,0,1000"""
    path.write_text(sample.replace("1,io.write,0,0,2000000,2500000,0,1000", initial) + footer)
    first = dict(zip(labels, startup_times(path, "hls", True), strict=True))
    if [first[key] for key in ("to first write packets", "to first write bytes", "to first write wait ms")] != [
        2, 1750, 0.15
    ]:
        raise AssertionError(first)
    if first["segment waits"] != 2 or first["repeat waits"] != -1:
        raise AssertionError("incorrect wait counts without event IDs")
    # Interleaved threads have separate ID sequences. A different parent,
    # input, segment or an intervening operation interrupts a series.
    indexed = "".join(line + (",id,parent" if i == 0 else ",,") + "\n"
                      for i, line in enumerate(sample.splitlines()))
    indexed += """3,wait.segment,1,1,10,100,0,0,2,1
4,wait.segment,1,1,10,100,0,0,2,1
3,wait.segment,1,1,10,110,0,0,3,1
4,wait.segment,1,1,10,110,0,0,3,1
3,wait.segment,1,1,10,120,0,0,4,1
3,wait.segment,2,1,10,130,0,0,5,1
3,wait.segment,2,2,10,140,0,0,6,1
3,wait.segment,2,2,10,150,0,0,7,0
3,io.copy,2,2,10,160,0,1,8,0
3,wait.segment,2,2,10,170,0,0,9,0
"""
    path.write_text(indexed + footer)
    repeated = dict(zip(labels, startup_times(path, "hls", True), strict=True))
    if repeated["segment waits"] != 9 or repeated["repeat waits"] != 3:
        raise AssertionError("incorrect consecutive segment waits")
    if repeated["segment timeouts"] != -1 or repeated["repeats after timeout"] != -1:
        raise AssertionError("timeout counts unavailable for older traces")
    # The first wait on each thread times out. Both immediately repeat.
    # The third timeout precedes a different segment and must not count as a repeat.
    lines = []
    for line in indexed.splitlines():
        fields = line.split(",")
        if fields[1] == "wait.segment":
            fields[6] = "2" if fields[5] in ("100", "120") else "1"
        lines.append(",".join(fields))
    path.write_text("\n".join(lines) + "\n" + footer)
    polls = dict(zip(labels, startup_times(path, "hls", True), strict=True))
    if polls != {**repeated, "segment timeouts": 3, "repeats after timeout": 2}:
        raise AssertionError("incorrect classification of repeated waits after cancellation polls")
    # A cancellation poll takes the mutex again inside the first wait.
    # Optional lock instrumentation must not interrupt consecutive waits.
    nest = []
    for line in lines:
        fields = line.split(",")
        if fields[0] == "3" and int(fields[8]) > 2:
            fields[8] = str(int(fields[8]) + 1)
        nest.append(",".join(fields))
        if fields[0] == "3" and fields[8] == "2":
            nest.append("3,mutex.acquire,1,1,2,107,1,0,3,2")
    path.write_text("\n".join(nest) + "\n" + footer)
    if polls != dict(zip(labels, startup_times(path, "hls", True), strict=True)):
        raise AssertionError("optional mutex diagnostics changed wait counts")
    more = """1,io.write,0,0,200000,2500000,0,100
1,io.write,0,0,100000,3000000,1,0
1,io.write,0,0,600000,3500000,0,500
1,io.write,0,0,100000,4250000,0,400"""
    with_header = sample.replace("1,ffmpeg.write", "1,io.write,0,0,500000,1500000,0,4096\n1,ffmpeg.write")
    unrelated = "3,io.write,0,0,500000,3200000,0,4096\n"
    path.write_text(with_header.replace("1,io.write,0,0,2000000,2500000,0,1000", more) + unrelated + footer)
    several = dict(zip(labels, startup_times(path, "hls", True), strict=True))
    if several["max write gap ms"] != 0.8:
        raise AssertionError("incorrect gap between nonempty writes")
    if [several[key] for key in ("staging write calls", "mean write KiB", "staging write ms")] != [
            3, 1000 / (3 * 1024), 0.9]:
        raise AssertionError("expected only nonempty mux thread writes after the first packet submission")
    # The second input stays active after the first fetch. Only count
    # packets from the first input and use the final attempt on a retry.
    attempts = """2,transport.fetch,1,1,100000,1000000,1,0
2,transport.fetch,1,1,1900000,1100000,0,3000
3,download.segment,1,2,2000000,2000000,0,5000
3,transport.fetch,1,2,2000000,2000000,0,5000"""
    packets = """1,ffmpeg.write,1,1,1,3000000,0,1000
1,ffmpeg.write,1,2,1,3500000,0,5000
1,ffmpeg.write,1,1,1,4000000,0,2000
1,ffmpeg.write,0,1,1,4100000,0,8000
1,io.write,0,0,100000,4200000,0,17000"""
    resumed = sample.replace("2,transport.fetch,1,1,2000000,1000000,0,3000", attempts)
    path.write_text(resumed.replace("1,io.write,0,0,2000000,2500000,0,1000", packets) + footer)
    mixed = dict(zip(labels, startup_times(path, "hls", True), strict=True))
    if mixed["before own fetch %"] != 25 or mixed["after last fetch %"] != 50:
        raise AssertionError("incorrect packet share for a resumed segment")
    path.write_text(sample.replace("ffmpeg.write,1,1", "ffmpeg.write,0,1") + footer)
    missing = dict(zip(labels, startup_times(path, "hls", True), strict=True))
    if missing["before own fetch %"] != -1 or missing["after last fetch %"] != -1:
        raise AssertionError("missing packet locations must not be reported as zero overlap")
    # Rows are grouped by thread. A copy simultaneous with the first
    # submission cannot have supplied that packet. Ignore other inputs.
    early = """2,download.receive,2,1,1,1600000,0,500
2,download.receive,1,1,1,1100000,0,750
2,download.receive,3,1,1,2100000,0,2000
2,download.receive,2,2,1,1200000,0,1000
3,io.copy,2,1,1,2100000,0,200
3,io.copy,1,1,1,2200000,0,500
4,download.receive,2,1,1,2050000,0,250
"""
    path.write_text(sample + early + footer)
    received = dict(zip(labels, startup_times(path, "hls", True), strict=True))
    if received["pre-packet bytes"] != 1500 or received["unread at packet %"] != 50:
        raise AssertionError("incorrect delivery before first packet")
    # Half of 4500 bytes arrives at 1.6 ms, including input 2. The only
    # staging write starts at 2.5 ms and completes at 4.5 ms.
    if received["written at half %"] != 0 or received["midpoint lag ms"] != 2.9:
        raise AssertionError("incorrect staging activity at half of the incoming bytes")
    path.write_text(sample.replace("2,buffer.alloc", early + "2,buffer.alloc") + footer)
    if dict(zip(labels, startup_times(path, "hls", True), strict=True)) != received:
        raise AssertionError("startup delivery depends on thread order")
    # Curl reports cumulative times. The connection that was reused
    # must not add another zero to the handshake distribution.
    timed = "".join(line + (",tls_us,connect_us,new_connections,first_byte_us" if i == 0 else ",,,,") + "\n"
                    for i, line in enumerate(sample.splitlines()))
    timed += """2,http.perform,1,1,200000,1100000,0,0,100,20,1,150
2,http.perform,2,1,200000,1500000,0,0,0,0,0,185
3,http.perform,1,2,200000,1600000,0,0,75,15,1,110
"""
    path.write_text(timed + footer)
    secure_labels = sample_labels(SimpleNamespace(http=True, https=True, startup=True))
    secure = dict(zip(secure_labels, startup_times(path, "hls", True, https=True), strict=True))
    if [secure[key] for key in ("median TLS ms", "max TLS ms", "first video TTFB ms", "new connections")] != [
            0.07, 0.08, 0.15, 2]:
        raise AssertionError("incorrect TLS setup times")
    for invalid in (sample, sample + footer * 2, sample + "2,wait.segment\n" + footer):
        path.write_text(invalid)
        try:
            startup_times(path, "hls")
        except AssertionError:
            continue
        raise AssertionError("invalid startup trace accepted")


def check_tail():
    # Output writes may straddle the last download or happen inside
    # the trailer. The trailer is a subset of the mux operation.
    ms = 1000000
    spans = {"mux": [(1, 18)], "io.write": [(1, 3), (9, 12), (16, 17)], "wait.packet": [(12, 14)],
             "ffmpeg.trailer": [(15, 18)], "download.finish": [(18, 19)], "io.close": [(19, 21)]}
    intervals = {key: [(a * ms, b * ms) for a, b in values] for key, values in spans.items()}
    out = StringIO()
    with redirect_stdout(out):
        tail_activity(10 * ms, 21 * ms, intervals)
    for metric in ("mux 8.000 ms", "output I/O 3.000 ms", "packet wait 2.000 ms", "trailer 3.000 ms",
                   "download shutdown 1.000 ms", "close 2.000 ms"):
        if metric not in out.getvalue():
            raise AssertionError(out.getvalue())


def check_packet_tail():
    stats = PacketTail()
    ms = 1000000
    # Mux and reader threads export independently. A read and a write
    # straddle the last download. Probing and the trailer have their own I/O.
    for operation, parent, index, start, end in (
            ("ffmpeg.write", "ffmpeg.write", 1, 8, 15),
            ("io.write", "ffmpeg.write", -1, 9, 12),
            ("io.write", "ffmpeg.trailer", -1, 16, 18),
            ("ffmpeg.read", "ffmpeg.read", 1, 7, 14),
            ("wait.segment", "ffmpeg.read", 1, 8, 11),
            ("io.copy", "ffmpeg.read", 1, 11, 12),
            ("io.copy", "ffmpeg.probe", 0, 10, 12),
            ("ffmpeg.read", "ffmpeg.read", 0, 13, 30),
            ("io.copy", "ffmpeg.read", 0, 15, 17)):
        stats.observe(operation, parent, index, start * ms, end * ms)
    output = StringIO()
    with redirect_stdout(output):
        stats.describe(10 * ms, 16 * ms)
    for line in ("Packet submissions: 5.000 ms, including 2.000 ms in output callbacks",
                 "Input 0 packet reads: 3.000 ms, including 1.000 ms copying and 0.000 ms waiting",
                 "Input 1 packet reads: 4.000 ms, including 1.000 ms copying and 1.000 ms waiting"):
        if line not in output.getvalue():
            raise AssertionError(output.getvalue())


def check_packet_delay():
    # A submission starting at the cutoff still counts as pending, while a
    # preparation ending there is counted with later packets.
    prepared = [(1000, 10, 1), (2000, 20, 1), (3000, 30, 2), (4000, 40, 0)]
    submitted = [(2000, 10, 1), (3000, 20, 1), (6000, 30, 2), (8000, 40, 0)]
    output = StringIO()
    with redirect_stdout(output):
        packet_delay(prepared, submitted, 3000)
    text = output.getvalue()
    for metric in ("p50 0.002 ms, p95 0.004 ms, max 0.004 ms",
                   "prepared 1 (20 bytes), still to prepare 2 (70 bytes)"):
        if metric not in text:
            raise AssertionError(text)
    # Ignore incomplete sequences, inconsistent source information and reversed times.
    for invalid in (prepared[:-1], [(1000, 10, 2)], [(1000, 11, 1)], [(3000, 10, 1)]):
        output = StringIO()
        with redirect_stdout(output):
            packet_delay(invalid, submitted if len(invalid) > 1 else submitted[:1], None)
        if output.getvalue():
            raise AssertionError(output.getvalue())


def check_queue():
    stats = QueueStats()
    stats.observe({"operation": "wait.window"})  # legacy trace
    stats.observe(dict(operation="scheduler.dispatch", wall_ns=10, worker_limit=20, occupied_slots=20,
                       pending_media=31, buffered_audio=9))
    for duration, limit, occupied, pending, audio in ((3, 20, 12, 30, 14), (1, 8, 6, 12, 2)):
        stats.observe(dict(operation="wait.window", wall_ns=duration, worker_limit=limit, occupied_slots=occupied,
                           pending_media=pending, buffered_audio=audio))
    output = StringIO()
    with redirect_stdout(output):
        stats.describe()
    for metric in ("peak pending media: 31", "peak buffered small audio: 14",
                   "10.50 of 17.00 slots occupied", "25.50 pending media", "11.00 buffered small audio"):
        if metric not in output.getvalue():
            raise AssertionError(output.getvalue())


def check_waits():
    # A wait can straddle multiple milestones. A shared initialization
    # segment may have no worker of its own.
    segments = {(0, 0): {"start": 10, "received": 20, "published": 40},
                (0, 1): {"start": 12, "received": 14, "published": 15},
                (0, 2): {}, (1, 0): {"start": 0, "received": 0, "published": 1}}
    waits = [(30, 43, 0), (3, 23, 0), (44, 49, 1), (50, 60, 2), (60, 60, 2)]
    if split_waits(0, waits, segments) != (7, 10, 13, 8, 10):
        raise AssertionError("incorrect split of reader stalls across milestones")
    if split_waits(1, [(0, 2, 0)], segments) != (0, 0, 1, 1, 0):
        raise AssertionError("reader stall attributed to the wrong input")


def check_staging_writes():
    ms = 1000000
    if write_delays([]) != (-1, -1, -1, -1) or write_delays([0]) != (0, 0, 0, -1):
        raise AssertionError("missing write durations or zero total time")
    times = [21 * ms, *([ms] * 19)]
    if write_delays(times) != (1, 1, 21, 52.5):
        raise AssertionError("expected only the longest of 20 writes")
    if write_delays(times + [10 * ms]) != (1, 10, 21, 62):
        raise AssertionError("expected the two longest of 21 writes")
    writes = StagingWrites()

    def event(op, start, end, size=0, thread=1):
        return writes.observe(op, thread, start, end, size)

    if event("io.write", 0, 1, 1000):
        raise AssertionError("counted the header as media")
    event("wait.segment", 1, 6)
    event("ffmpeg.write", 6, 8, 5000)
    event("wait.packet", 8, 17)
    event("wait.segment", 9, 16, thread=2)
    event("io.write", 17, 18)
    event("wait.segment", 18, 22)
    event("ffmpeg.write", 22, 42, 8000)
    if not event("io.write", 25, 40, 4096) or writes.longest is not None:
        raise AssertionError("expected only the first media write")
    event("ffmpeg.write", 42, 43, 1500)
    event("wait.packet", 43, 55)
    event("wait.segment", 43, 54, thread=2)
    event("io.write", 56, 57)
    event("ffmpeg.write", 59, 85, 1800)
    event("io.write", 70, 80, 2048)
    event("io.write", 81, 84, 2048)
    first, gap = writes.first, writes.longest
    if (first.packets, first.size, first.wait) != (2, 13000, 13):
        raise AssertionError(f"incorrect initial submissions or wait time {first}")
    if (gap.start, gap.duration, gap.packets, gap.size, gap.wait) != (40, 30, 2, 3300, 12):
        raise AssertionError(f"incorrect staging gap {gap}")


def check_capacity():
    # One block spans the interval. The other is released, then reused.
    # Trace events from distinct workers can arrive out of order.
    payload = [(40, -300, (0, 0)), (14, 200, (0, 1)), (15, -200, (0, 1)),
               (1, 300, (0, 0)), (25, -200, (0, 2)), (18, 200, (0, 2))]
    held = [(1, 300), (14, 200), (40, -300), (25, -200)]
    if mean_capacity(payload, 10, 20) != 360 or mean_capacity(held, 10, 20) != 420:
        raise AssertionError("incorrect time-weighted block capacity during download")


def check_read_ahead():
    # Block timestamps and reader waits can arrive in different thread orders.
    # Neither a different input nor an older block should count toward the peak.
    ms = 1000000
    sizes = [(0, 11, 900, (0, 0)), (0, 11, 5000, (1, 3)),
             (2, 6, 100, (0, 2)), (4, 8, 150, (0, 3)), (9, 10, 800, (0, 4))]
    blocks = [(t * ms, delta, owner) for a, b, size, owner in sizes for t, delta in ((a, size), (b, -size))]
    waits = {0: [(9 * ms, 11 * ms, 4), (ms, 9 * ms, 1)], 1: [(0, ms, 3)]}
    out = StringIO()
    with redirect_stdout(out):
        read_ahead(blocks, waits)
    if "Input 0 waited 6.000 ms with later blocks reserved, peak 250 bytes while waiting for segment 1" not in out.getvalue():
        raise AssertionError(out.getvalue())
    if "Input 1" in out.getvalue():
        raise AssertionError("current segment counted as read-ahead")

    # Finished workers hold complete payloads until the first copy. Ignore
    # failed requests, segments without a known read, and early streaming.
    segments = {owner: dict(start=0, download=a * ms, first_copy=b * ms, success=True, bytes=size)
                for a, b, size, owner in reversed(sizes)}
    segments[0, 5] = dict(start=1, download=ms, first_copy=9 * ms, success=False, bytes=999)
    segments[0, 6] = dict(start=0, download=ms, success=True, bytes=999)
    segments[0, 7] = dict(start=ms, download=4 * ms, first_copy=3 * ms, success=True, bytes=999)
    segments[0, 8] = dict(start=ms, download=4 * ms, first_copy=5 * ms, success=True, bytes=999)
    segments[0, 3].update(start=ms, download=3 * ms)
    if sorted(unread_payloads(segments)) != sorted(blocks):
        raise AssertionError("incorrect unread payload intervals")
    out = StringIO()
    with redirect_stdout(out):
        read_ahead(unread_payloads(segments), waits, "later segments downloaded but unread")
    if out.getvalue() != ("Input 0 waited 6.000 ms with later segments downloaded but unread, "
                          "peak 250 bytes while waiting for segment 1\n"):
        raise AssertionError(out.getvalue())


def check_manifest():
    # Fetches arrive in thread order. Two cross the same boundary while
    # a third request is still in flight. A zero-duration fetch uses no slot.
    ms = 1000000
    spans = [(7, 9), (2, 4), (5, 7), (6, 8), (6, 6)]
    moments = {"download.segment": 12 * ms, "ffmpeg.write": 15 * ms, "output.publish": 30 * ms}
    output = StringIO()
    with redirect_stdout(output):
        manifest_activity(("hls", ms, 10 * ms), [(a * ms, b * ms) for a, b in spans], moments)
    for metric in ("HLS planning took 9.000 ms", "5 requests", "peak 2", "6.000 ms fetching",
                   "2.000 ms with concurrent requests", "3.000 ms outside fetches",
                   "first segment request 11.000 ms", "first packet 14.000 ms", "publication start 29.000 ms"):
        if metric not in output.getvalue():
            raise AssertionError(output.getvalue())

    output = StringIO()
    with redirect_stdout(output):
        manifest_activity(("dash", 0, ms), [], {})
    if "DASH planning took 1.000 ms" not in output.getvalue() or "first packet" in output.getvalue():
        raise AssertionError(output.getvalue())


def check_rates():
    # Equal endpoints must count the new fetch and exclude the old one.
    # The last 1 ms fetch receives no bytes, but contributes to the elapsed time.
    ms = 1000000
    spans = [(4, 6), (0, 7), (2, 4), (5, 5), (9, 10)]
    received = [(6, 2000), (0, 1000), (2, 4000), (4, 8000)]
    out = StringIO()
    with redirect_stdout(out):
        receive_rates([(a * ms, b * ms, 0) for a, b in spans], {(0, 0): [(t * ms, n) for t, n in received]})
    lines = out.getvalue().splitlines()
    if lines[1:] != ["  1 active for 4.000 ms, 3000 bytes, 0.750 MB/s",
                     "  2 active for 4.000 ms, 12000 bytes, 3.000 MB/s"]:
        raise AssertionError(lines)


def check_byte_timing():
    # Interleaved workers export in page order. The callback, published
    # block and read lengths need not agree until the segment is finished.
    ms = 1000000
    timing = ByteTiming()
    timing.copy(9 * ms, 2)
    timing.copy(11 * ms, 3)
    timing.receive(0, 1)
    timing.receive(2 * ms, 4)
    timing.publish(3 * ms, 3)
    timing.publish(7 * ms, 2)
    small = ByteTiming()
    small.receive(1 * ms, 1)
    small.publish(1 * ms, 1)
    small.copy(4 * ms, 1)
    repeated = ByteTiming()
    repeated.receive(0, 10)
    repeated.publish(ms, 5)
    repeated.copy(ms, 5)
    good = {"success": True, "bytes": 5, "timing": timing}
    bad = [dict(good, success=False), dict(good, timing=repeated), dict(good, bytes=4),
           {"success": True, "bytes": 2}]
    output = StringIO()
    with redirect_stdout(output):
        ByteTiming.describe(1, [good, dict(good, bytes=1, timing=small), *bad])
        ByteTiming.describe(2, bad)
    # First segment: 23 - 8 = 15 byte-ms, then 51 - 23 = 28.
    # Second segment adds only 3 byte-ms to the latter stage.
    expected = ("Input 1 mean byte delay (6 bytes, 2/6 downloads): receive to publish 2.500 ms, "
                "publish to AVIO 5.167 ms, total 7.667 ms")
    if output.getvalue().strip() != expected:
        raise AssertionError(output.getvalue())


def check_midpoint():
    # Half of nine bytes is reached by the fifth. The arrival order in
    # the file is arbitrary. Include completed writes exactly at that time.
    arrival = [(50, 2), (10, 4), (30, 3)]
    if delivery_midpoint(arrival, [(20, 1), (30, 2), (40, 7)]) != (30, 10):
        raise AssertionError("incorrect write share at halfway")
    if delivery_midpoint(arrival, [(20, 5), (30, 2), (40, 3)]) != (70, -10):
        raise AssertionError("an early output midpoint should give a negative lag")
    if delivery_midpoint([(10, 2), (50, 2)], [(10, 1), (20, 1)]) != (50, 0):
        raise AssertionError("exact midpoint should count immediately")
    if delivery_midpoint([], [(10, 1)]) is not None or delivery_midpoint(arrival, [(10, 0)]) is not None:
        raise AssertionError("missing input or output should have no midpoint")


def check_receive_gap():
    # A nested callback, a touching one and a second gap of equal length.
    # Both active readers and both fetches overlap for part of the gap.
    callbacks = [(22, 23), (0, 9), (3, 5), (33, 40), (9, 12)]
    fetches = [(18, 30), (0, 16), (12, 14), (22, 40)]
    waits = [(15, 20), (10, 17), (22, 23)]
    gap = ReceiveGap.measure(callbacks, fetches, waits, [(13, 16), (16, 20)])
    if gap != ReceiveGap(12, 22, 10, 2, 8, 7):
        raise AssertionError(f"incorrect receive gap across inputs: {gap}")
    if gap.metrics() != (1e-5, 1, 2e-6, 8e-6, 7e-6):
        raise AssertionError("incorrect receive gap units")
    for spans in ([], [(1, 5)], [(100, 105), (101, 105), (105, 107)]):
        if ReceiveGap.measure(spans, [], [], []) is not None:
            raise AssertionError("reported an initial, trailing or zero-length gap")
    if ReceiveGap.measure([(0, 0), (10, 10)], [], [], []) != ReceiveGap(0, 10, 0, 10, 0, 0):
        raise AssertionError("nonempty callbacks can have zero measured duration")


def check_body_gaps():
    gaps = BodyGaps()
    gaps.receive(2, 1, 0, 5, 25)
    gaps.begin(2, 1, 1000000000)
    gaps.receive(2, 1, 5, 10, 10)
    gaps.receive(2, 1, 12, 14, 8)
    gaps.begin(2, 1, 2000000000)
    gaps.receive(2, 1, 1100000000, 1100000005, 20)
    if gaps.metrics([], None) != (0.000002, 0, 10, -1):
        raise AssertionError("retry or initial wait included in body gap")
    gaps.begin(3, 0, 50000000)
    gaps.receive(3, 0, 0, 1000000, 15)
    gaps.receive(3, 0, 2000000, 3000000, 10)
    gaps.receive(3, 0, 4000000, 6000000, 0)
    gaps.receive(3, 0, 13000000, 14000000, 25)
    waits = [(0, 5000000, 0), (6000000, 10000000, 1), (10000000, 17000000, 0)]
    if gaps.metrics(waits, 12999999) != (10, 5, 25, 1) or gaps.metrics([], 13000000) != (10, 0, 25, 0):
        raise AssertionError("body gap must exclude callback time and waits for other ordinals")
    if gaps.startup_overlap([(0, 7000000)]) != 4 or gaps.startup_overlap([]) != -1:
        raise AssertionError("session wait before mux startup is separate from reader waits")
    if gaps.impact(reversed(waits)) != (2, 6000000, (5000000, 0, 10000000, 25)):
        raise AssertionError("a single gap can overlap more than one reader wait")
    adjacent = [(0, 1000000, 0), (2000000, 3000000, 0), (13000000, 15000000, 0)]
    if gaps.impact(adjacent) != (0, 0, None):
        raise AssertionError("touching boundaries are disjoint")
    # The longest gap is on segment zero, but only segment one blocks.
    if gaps.impact([(5, 15, 1)]) != (1, 2, (2, 1, 2, 10)):
        raise AssertionError("a shorter gap can cause a longer wait")
    if BodyGaps().metrics([], 0) != (-1, -1, -1, -1):
        raise AssertionError("body gap needs two callbacks")


def check_wait_delivery():
    # One reader per input. The first wait ends exactly when the next
    # starts. Ignore interleaved audio, empty waits and bytes outside waits.
    waits = {0: [(8, 10, 1), (2, 4, 1), (4, 6, 2), (3, 3, 5)], 1: [(1, 3, 0)]}
    receipts = {(0, 0): [(3, 11), (4, 20)], (0, 1): [(2, 12), (4, 21), (6, 99), (9, 13)],
                (0, 2): [(1, 99), (3, 14), (4, 22), (8, 15), (10, 99)],
                (0, 3): [(5, 23)], (1, 0): [(2, 30), (3, 99)], (2, 0): [(2, 99)]}
    result = wait_delivery(receipts, waits)
    if result != {(0, 1): [25, 29, 11], (0, 2): [22, 23, 41], (1, 0): [30, 0, 0]}:
        raise AssertionError(result)
    if wait_delivery({}, waits) or wait_delivery(receipts, {}):
        raise AssertionError("reported traffic without overlapping receipts and reader waits")


def check_startup_delivery():
    # Multiple chunks of one segment can straddle the first packet.
    # Only AVIO copies strictly before that packet mark a segment read.
    receipts = {(0, 1): [(8, 10), (10, 80), (5, 15)], (0, 2): [(6, 25)],
                (0, 0): [(7, 50)], (1, 0): [(4, 25)], (2, 0): [(11, 100)]}
    segments = {(0, 0): {"first_copy": 9}, (0, 1): {"first_copy": 10},
                (0, 2): {}, (1, 0): {"first_copy": 8}}
    output = StringIO()
    with redirect_stdout(output):
        startup_delivery(receipts, segments, None)
        startup_delivery(receipts, segments, 10)
    if output.getvalue().splitlines() != [
            "Input 0 before first packet: 100 bytes received, "
            "50 bytes (50.00%) from unread segments (2/3)",
            "Input 1 before first packet: 25 bytes received, "
            "0 bytes (0.00%) from unread segments (0/1)"]:
        raise AssertionError(output.getvalue())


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


def check_mux_stalls():
    # Two readers block concurrently. Count one interval on the mux thread.
    # The last dispatch splits a wait before the last request starts.
    ms = 1000000
    spans = {"wait.packet": [(1, 10)], "wait.segment": [(0, 5), (3, 8), (9, 12)],
             "wait.window": [(0, 2), (3, 6), (7, 7)]}
    for direct in (False, True):
        source = spans if not direct else {"wait.window": spans["wait.window"], "wait.direct": [(1, 8), (9, 10)]}
        intervals = {key: [(a * ms, b * ms) for a, b in values] for key, values in source.items()}
        out = StringIO()
        with redirect_stdout(out):
            pipeline_activity(intervals, [(0, 12 * ms, 0), (4 * ms, 6 * ms, 1),
                                          (6 * ms, 9 * ms, 1)], 5 * ms)
        result = out.getvalue()
        for expected in ("Mux and segment waits overlap: 8.000 ms",
                         "4.000 ms during window waits, mean 1.50 active fetches",
                         "4.000 ms after last dispatch"):
            if expected not in result:
                raise AssertionError(result)

    # A worker can be waiting throughout output activity with no mux stall.
    out = StringIO()
    with redirect_stdout(out):
        pipeline_activity({"wait.segment": [(0, ms)], "wait.packet": [(ms, 2 * ms)]}, [(0, ms, 0)], 0)
    if "Mux and segment waits overlap" in out.getvalue():
        raise AssertionError(out.getvalue())


def check_reader_batches():
    # A partial handoff can occur inside the read of the next packet.
    # The final fill may return EOF after handing off its partial batch.
    counts = ReaderBatches()
    partial = dict(operation="wait.reader_request", function="handoff_partial_batch")
    regular = dict(operation="wait.reader_request", function="run_reader")
    for event in (dict(operation="reader.fill", status=0), dict(operation="packet.prepare", bytes=11),
                  regular, dict(operation="reader.fill", status=0),
                  dict(operation="packet.prepare", bytes=13), dict(operation="packet.prepare", bytes=17),
                  partial, partial, dict(operation="packet.prepare", bytes=19),
                  dict(operation="reader.fill", status=-1), dict(operation="packet.prepare", bytes=23),
                  partial, dict(operation="packet.prepare", bytes=29)):
        counts.observe(event)
    out = StringIO()
    with redirect_stdout(out):
        counts.describe(3)
    if "Input 3 reader: 4 handoffs, 2 partial, 5 packets, 83 bytes, mean 1.25 packets, peak 2" not in out.getvalue():
        raise AssertionError(out.getvalue())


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
            if row["bytes"] != ((1 << 64) - 1) >> (index % 64) or row["status"] != -index:
                raise AssertionError("incorrect unsigned byte count or signed status")
            if index % 2:
                valid = row["accepted_offset"] == index and row["http_status"] == 206
            else:
                valid = row["pts"] == row["dts"] == index and row["demux_position"] == 2 * index
        elif offset == 1:
            valid = row["lookup_us"] == index and row["new_connections"] == 5
        elif offset == 2:
            valid = (row["bytes"] == 0 and row["worker_limit"] == 20 and row["occupied_slots"] == 15
                     and row["pending_media"] == index + 10 and row["buffered_audio"] == 4)
        else:
            # Plain events leave each group of optional CSV fields empty.
            valid = row["bytes"] == offset - 2 and all(row[name] == "" for name in (
                "pts", "lookup_us", "user_us", "accepted_offset", "demux_position", "worker_limit", "buffered_audio"))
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


def check_http_details(trace):
    # The longest TTFB belongs to the first of two requests for this
    # segment. The second request opens no new connection.
    sample = trace.with_name("retry.csv")
    with trace.open(newline="") as src, sample.open("w", newline="") as dest:
        rows = csv.DictReader(src)
        writer = csv.DictWriter(dest, rows.fieldnames)
        writer.writeheader()
        run, outer, request = (next(rows) for _ in range(3))
        writer.writerow(dict(run, start_ns=0, wall_ns=10000))
        writer.writerow(dict(outer, operation="download.segment", start_ns=0, wall_ns=8000, bytes=800, status=0))
        writer.writerow(dict(request, start_ns=0, wall_ns=4000, new_connections=1))
        writer.writerow(dict(request, id=4, start_ns=4000, wall_ns=3000, new_connections=0,
                             first_byte_us=2, total_us=3, tls_us=-1))
        writer.writerow(dict(outer, id=5, parent=4, operation="download.receive", start_ns=4400, wall_ns=1800, bytes=800))
        writer.writerow(dict(outer, id=6, parent=5, operation="buffer.publish", start_ns=5800, wall_ns=200, bytes=800))
        # Two probe calls wait on the same segment. Their combined time
        # belongs to probing even with an intermediate AVIO callback.
        start = 0
        for i, (name, duration) in enumerate((("ffmpeg.open", 1000), ("ffmpeg.probe", 2000),
                                              ("ffmpeg.probe", 1000), ("ffmpeg.read", 3700))):
            scope = dict(outer, thread=2, start_ns=start, wall_ns=duration, bytes=0)
            root = 3 * i + 1
            writer.writerow(dict(scope, id=root, parent=0, operation=name))
            writer.writerow(dict(scope, id=root + 1, parent=root, operation="io.read"))
            wait = dict(scope, id=root + 2, parent=root + 1, operation="wait.segment", status=1)
            if name == "ffmpeg.read":
                writer.writerow(dict(wait, wall_ns=1000, status=2))
                wait.update(id=root + 3, start_ns=start + 1000, wall_ns=duration - 1000)
            writer.writerow(wait)
            start += duration
        dest.write("# complete\n")
    report = Path(__file__).parents[1] / "tools/profile_report.py"
    text = subprocess.check_output([sys.executable, "-B", report, sample, "--segment", "0", "0"],
                                   text=True, timeout=30)
    lines = [line for line in text.splitlines() if "http.perform" in line and "status=" in line]
    if (len(lines) != 2 or "new_connections=1 lookup_us=0 connect_us=1 tls_us=2 first_byte_us=3 total_us=4" not in lines[0]
            or "new_connections=0" not in lines[1] or "tls_us" in lines[1]):
        raise AssertionError(f"wrong HTTP milestones for the selected segment: {lines}")
    for detail in ("max TTFB 0.003 ms (1 new connection)", "800 bytes in 0.008 ms (100.000 MB/s)",
                   "TLS setup: median 0.001 ms, max 0.001 ms (1 request)",
                   "Blocked before first block 0.006 ms, after first block 0.002 ms",
                   "Segment waits: 5, consecutive repeats: 1", "Consecutive repeats: 1",
                   "Cancellation poll timeouts: 1, followed by another wait: 1",
                   "Input 0 open and probe: 0 bytes in 0.004 ms, including 0.004 ms waiting for segments",
                   "Reader waits by operation: ffmpeg.open 0.001 ms, ffmpeg.probe 0.003 ms, ffmpeg.read 0.004 ms"):
        if detail not in text:
            raise AssertionError(text)


def check_first_positions(trace):
    # The mux thread is listed before the reader. A new initialization
    # resets the virtual position even though segment ordinals continue.
    sample = trace.with_name("positions.csv")
    with trace.open(newline="") as src, sample.open("w", newline="") as dest:
        rows = csv.DictReader(src)
        writer = csv.DictWriter(dest, rows.fieldnames)
        writer.writeheader()
        base = dict(next(rows), input=1, status=0, parent=0)
        for track, segment, pos in ((1, 2, 20), (2, 4, 12), (3, 0, ""), (4, 4, 32)):
            writer.writerow(dict(base, thread=1, id=track, operation="ffmpeg.write", track=track, bytes=2,
                                 segment=segment, demux_position=pos, start_ns=track * 1000000, wall_ns=10))
        writer.writerow(dict(base, thread=2, id=1, segment=1, operation="download.segment",
                             bytes=16, start_ns=0, wall_ns=100))
        for ordinal, init in ((0, 16), (1, 8)):
            start = 1000 + ordinal * 1000000
            root = 1 + 3 * ordinal
            writer.writerow(dict(base, thread=3, id=root, segment=0, operation="ffmpeg.open",
                                 start_ns=start, wall_ns=100))
            for part, size in enumerate((init, 24), 1):
                writer.writerow(dict(base, thread=3, id=root + part, parent=root, operation="io.copy",
                                     segment=2 * ordinal + part, bytes=size, start_ns=start + part * 10, wall_ns=5))
        missing = -(1 << 63)
        for i, (pts, dts, duration) in enumerate(((0, 0, 0), (missing, missing, 0), (960, missing, 480)), 1):
            writer.writerow(dict(base, thread=4, id=i, operation="ffmpeg.read", track=1, pts=pts, dts=dts,
                                 duration=duration, time_base_num=1, time_base_den=48000, start_ns=20 * i, wall_ns=5))
        # Older profiles have no packet detail on a successful read.
        writer.writerow(dict(base, thread=4, id=4, operation="ffmpeg.read", track=2, start_ns=80, wall_ns=5))
        dest.write("# complete\n")
    report = Path(__file__).parents[1] / "tools/profile_report.py"
    text = subprocess.check_output([sys.executable, "-B", report, sample], text=True, timeout=30)
    timing = [line.strip() for line in text.splitlines() if "Demux timing" in line]
    if timing != ["Demux timing for 3 packets: 1 missing PTS, 2 missing DTS, 2 without positive duration"]:
        raise AssertionError(timing)
    locations = [line.strip() for line in text.splitlines() if "first submission:" in line]
    if locations != [
        "Track 0 first submission: 1.000 ms, input 0, segment 1, offset 4 bytes",
        "Track 1 first submission: 2.000 ms, input 0, segment 3, offset 4 bytes",
        "Track 2 first submission: 3.000 ms, input 0",
        "Track 3 first submission: 4.000 ms, input 0, segment 3",
    ]:
        raise AssertionError(locations)


def check_submission_timing(trace):
    # Mux events can precede their transport events in the CSV. A resumed
    # segment finishes on the second attempt. Equal timestamps go to the
    # next interval, including a packet at the end of the last fetch.
    sample = trace.with_name("submissions.csv")
    with trace.open(newline="") as src, sample.open("w", newline="") as dest:
        rows = csv.DictReader(src)
        writer = csv.DictWriter(dest, rows.fieldnames)
        writer.writeheader()
        root = next(rows)
        for i, (start, size) in enumerate(((4, 10), (6, 20), (8, 30), (10, 40), (12, 50), (14, 60)), 1):
            writer.writerow(dict(root, id=i, operation="ffmpeg.write", start_ns=start, wall_ns=1,
                                 bytes=size, input=1, segment=0 if i == 6 else 1, track=1, status=-1 if i == 5 else 0))
        for thread, end in ((2, 8), (3, 10)):
            outer = dict(root, thread=thread, input=thread - 1, segment=1, status=0,
                         operation="download.segment", start_ns=0, wall_ns=end, bytes=100)
            writer.writerow(outer)
            attempt = dict(outer, id=2, parent=1, operation="transport.fetch")
            if thread == 2:
                writer.writerow(dict(attempt, wall_ns=3, status=-1))
                attempt.update(id=3, start_ns=5, wall_ns=end - 5)
            writer.writerow(attempt)
            if thread == 2:
                writer.writerow(dict(attempt, id=4, parent=3, operation="download.receive", wall_ns=1))
                writer.writerow(dict(attempt, id=5, parent=3, operation="buffer.publish", start_ns=6, wall_ns=1))
        for i, (stamp, size) in enumerate(((8, 25), (10, 50), (12, 25)), 1):
            writer.writerow(dict(root, thread=4, id=i, operation="io.copy", input=1, segment=1,
                                 start_ns=stamp, wall_ns=1, bytes=size))
        dest.write("# complete\n")
    report = Path(__file__).parents[1] / "tools/profile_report.py"
    text = subprocess.check_output([sys.executable, "-B", report, sample, "--by-concurrency"],
                                   text=True, timeout=30)
    if "Input 0 packet submissions: 4 packets, 100 bytes" not in text or "Input 1 packet submissions" in text:
        raise AssertionError(text)
    if "Input 0 AVIO after last download: 75 bytes (75.00%), segments 1" not in text:
        raise AssertionError(text)
    if "Input 0 mean byte delay (100 bytes, 1/1 downloads)" not in text or "Input 1 mean byte delay" in text:
        raise AssertionError(text)
    for metric in ("before own fetch ended 30 bytes (30.00%)", "after own fetch, before last 30 bytes (30.00%)",
                   "after all fetches 40 bytes (40.00%)"):
        if metric not in text:
            raise AssertionError(text)


def main():
    check_pairs()
    check_usage()
    check_reservations()
    check_tail()
    check_packet_tail()
    check_packet_delay()
    check_queue()
    check_waits()
    check_staging_writes()
    check_capacity()
    check_read_ahead()
    check_manifest()
    check_rates()
    check_byte_timing()
    check_midpoint()
    check_wait_delivery()
    check_receive_gap()
    check_body_gaps()
    check_startup_delivery()
    check_concurrency()
    check_mux_stalls()
    check_reader_batches()
    with tempfile.TemporaryDirectory() as folder:
        check_startup(Path(folder) / "startup.csv")
        full = Path(folder) / "complete.csv"
        short = Path(folder) / "truncated.csv"
        workers = Path(folder) / "workers.csv"
        env = dict(os.environ, FMD_PROFILE=str(workers), FMD_PROFILE_LIMIT_MIB="1", FMD_PROFILE_LOCKS="0")
        subprocess.run([sys.argv[1], "--workers"], env=env, check=True, timeout=30)
        responses = [row for row in events(workers) if row["operation"] == "http.perform"]
        if (len({row["thread"] for row in responses}) != 23 or
                sorted((row["input"], row["lookup_us"]) for row in responses) != [(i + 1, i) for i in range(23)]):
            raise AssertionError("incorrect per-thread trace ownership")
        check_export(workers)
        saved = workers.read_bytes()
        repeat = subprocess.run([sys.argv[1], "--workers"], env=env, check=True, timeout=30, capture_output=True)
        if b"FMD_PROFILE" not in repeat.stderr or workers.read_bytes() != saved:
            raise AssertionError("an existing profile path must be diagnosed and preserved")
        locks = Path(folder) / "locks.csv"
        subprocess.run([sys.argv[1], "--workers"], env=dict(env, FMD_PROFILE=str(locks), FMD_PROFILE_LOCKS="1"),
                       check=True, timeout=30)
        acquisitions = [row for row in events(locks) if row["operation"] == "mutex.acquire"]
        if (b"mutex.acquire" in saved or len(acquisitions) != 23 or
                {row["input"] for row in acquisitions} != set(range(1, 24)) or
                any(row["function"] != "short_trace" or row["caller"] != "worker" or row["status"] not in (0, 1)
                    for row in acquisitions)):
            raise AssertionError("incorrect mutex call site or inherited ownership")
        report = Path(__file__).parents[1] / "tools/profile_report.py"
        text = subprocess.check_output([sys.executable, "-B", report, locks], text=True)
        busy = sum(row["status"] for row in acquisitions)
        if f"worker short_trace: {busy}/23 busy" not in text:
            raise AssertionError(text)
        for trace, limit in ((full, 16), (short, 1)):
            env = dict(os.environ, FMD_PROFILE=str(trace), FMD_PROFILE_PACKETS="1", FMD_PROFILE_LIMIT_MIB=str(limit))
            subprocess.run([sys.argv[1]], env=env, check=True, timeout=30)
        check_pages(full)
        check_http_details(full)
        check_first_positions(full)
        check_submission_timing(full)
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
