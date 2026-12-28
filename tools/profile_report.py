"""Summarize one FMD_PROFILE run. All displayed plan indices start at zero."""

from __future__ import annotations

import argparse
from array import array
from bisect import bisect_right
from collections import Counter, defaultdict
from dataclasses import dataclass
import csv
from itertools import chain
import json
from pathlib import Path
from statistics import median


HTTP_TIMES = ("lookup_us", "connect_us", "tls_us", "first_byte_us", "total_us")
QUEUE_FIELDS = ("worker_limit", "occupied_slots", "pending_media", "buffered_audio")
RUNTIME_LIBRARIES = {f"runtime.{lib}_version": f"lib{lib}" for lib in ("avformat", "avcodec", "avutil")}


def http_metrics(event):
    """Keep measured zeros, including transfers on an existing connection."""
    return {key: event[key] for key in ("new_connections", *HTTP_TIMES)
            if event.get(key, "") != "" and event[key] >= 0}


def tls_handshake_us(connections, connected, secured):
    """Curl milestones include earlier phases. Only a fresh connection pays for TLS."""
    if connections > 0 and secured >= connected >= 0 and secured > 0:
        return secured - connected
    return None


def events(path):
    """Validate per-thread preorder and intervals while streaming the trace."""
    stacks = defaultdict(list)
    last = defaultdict(int)
    finish = defaultdict(int)
    with path.open(newline="") as stream:
        reader = csv.reader(stream)
        fields = next(reader, [])
        if "thread" not in fields or len(set(fields)) != len(fields):
            raise ValueError("invalid trace header")
        for row in reader:
            if row == ["# complete"]:
                if next(reader, None) is not None or not last:
                    raise ValueError("unexpected footer")
                return
            if len(row) == 1 and row[0].startswith("#"):
                break
            if len(row) != len(fields):
                raise ValueError(f"invalid row {reader.line_num}")
            e = {k: v if not v or k in ("operation", "function") else int(v) for k, v in zip(fields, row)}
            tid = e["thread"]
            stack = stacks[tid]
            start = e["start_ns"]
            end = start + e["wall_ns"]
            if e["id"] != last[tid] + 1 or e["wall_ns"] < 0:
                raise ValueError(f"invalid event {reader.line_num}")
            last[tid] += 1
            while stack and stack[-1]["id"] != e["parent"]:
                finish[tid] = stack.pop()["end"]
            if (not stack and e["parent"]) or start < finish[tid]:
                raise ValueError(f"missing parent or overlapping siblings at {reader.line_num}")
            if stack and (start < stack[-1]["start_ns"] or end > stack[-1]["end"]):
                raise ValueError(f"event outside parent at {reader.line_num}")
            e["end"] = end
            e["role"] = stack[0]["operation"] if stack else e["operation"]
            e["caller"] = stack[-1]["operation"] if stack else ""
            if e["operation"].startswith("ffmpeg."):
                e["ffmpeg"] = e["operation"]
            else:
                e["ffmpeg"] = stack[-1]["ffmpeg"] if stack else ""
            stack.append(e)
            yield e
    raise ValueError("incomplete trace, check FMD_PROFILE_LIMIT_MIB and disk space")


def manifest_activity(plan, fetches, moments):
    """Count wall time only once across concurrent playlist or index requests."""
    kind, start, end = plan
    active = peak = busy = overlap = 0
    previous = start
    edges = [(stamp, change) for a, b in fetches if a < b for stamp, change in ((a, 1), (b, -1))]
    for stamp, change in sorted(edges):
        if not start <= stamp <= end:
            raise ValueError("manifest request outside planning interval")
        if active:
            busy += stamp - previous
        if active > 1:
            overlap += stamp - previous
        active += change
        peak = max(active, peak)
        previous = stamp
    unit = "request" if len(fetches) == 1 else "requests"
    print(f"{kind.upper()} planning took {(end - start) / 1e6:.3f} ms across {len(fetches)} {unit}, peak {peak}")
    print(f"  {busy / 1e6:.3f} ms fetching, {overlap / 1e6:.3f} ms with concurrent requests, "
          f"{(end - start - busy) / 1e6:.3f} ms outside fetches")
    labels = (("download.segment", "first segment request"), ("ffmpeg.write", "first packet"),
              ("first media write", "first media write"), ("output.publish", "publication start"))
    times = [f"{label} {(moments[key] - start) / 1e6:.3f} ms" for key, label in labels if key in moments]
    if times:
        print("  From manifest start to " + ", ".join(times))


def pipeline_activity(intervals, transfers, last_dispatch):
    """Measure simultaneous work by sweeping a common monotonic clock across threads."""
    if not transfers:
        return
    edges = [(time, change, key, -1) for key, spans in intervals.items()
             for start, end in spans if start < end for time, change in ((start, 1), (end, -1))]
    input_busy, input_active, input_peak = Counter(), Counter(), Counter()
    before = 0
    for start, end, index in transfers:
        if start < end:
            edges.extend(((start, 1, "transport.fetch", index), (end, -1, "transport.fetch", index)))
        input_busy[index] += end - start
        before += max(0, min(end, last_dispatch) - start)
    if not edges:
        return
    edges.sort()
    previous = edges[0][0]
    active = Counter()
    peak = busy = total = 0
    window = window_busy = packet = writing = overlap = 0
    stalled = limited = limited_busy = finishing = 0
    for stamp, change, key, index in edges:
        dt = stamp - previous
        count = active["transport.fetch"]
        if count:
            busy += dt
            total += count * dt
        if active["wait.window"]:
            window += dt
            window_busy += count * dt
        if active["wait.packet"]:
            packet += dt
        # A single-input mux waits for bytes in av_read_frame itself.
        # With reader threads, overlapping waits count once per wall interval.
        if active["wait.direct"] or (active["wait.packet"] and active["wait.segment"]):
            stalled += dt
            if active["wait.window"]:
                limited += dt
                limited_busy += count * dt
            if last_dispatch:
                finishing += max(0, stamp - max(previous, last_dispatch))
        if active["io.write"]:
            writing += dt
            if count:
                overlap += dt
        active[key] += change
        if key == "transport.fetch":
            input_active[index] += change
            input_peak[index] = max(input_peak[index], input_active[index])
        peak = max(peak, active["transport.fetch"])
        previous = stamp
    first = min(start for start, _, _ in transfers)
    last = max(end for _, end, _ in transfers)
    duration = last - first
    print(f"Segment fetches: {len(transfers)} attempts, mean {total / max(1, duration):.2f} active, "
          f"peak {peak}, {(duration - busy) / 1e6:.3f} ms idle within {duration / 1e6:.3f} ms")
    for index, elapsed in sorted(input_busy.items()):
        print(f"  Input {index} fetches: mean {elapsed / max(1, duration):.2f} active, peak {input_peak[index]}")
    if last_dispatch and last > first:
        split = min(last, max(first, last_dispatch))
        if split > first:
            print(f"  Before last dispatch: {(split - first) / 1e6:.3f} ms, mean {before / (split - first):.2f} active")
        if split < last:
            print(f"  After last dispatch: {(last - split) / 1e6:.3f} ms, mean {(total - before) / (last - split):.2f} active")
    if window:
        print(f"Full download window: {window / 1e6:.3f} ms, mean {window_busy / window:.2f} fetches active")
    if packet:
        print(f"Mux packet wait: {packet / 1e6:.3f} ms")
    if stalled:
        print(f"Mux and segment waits overlap: {stalled / 1e6:.3f} ms")
        if limited:
            print(f"  {limited / 1e6:.3f} ms during window waits, mean {limited_busy / limited:.2f} active fetches")
        if last_dispatch:
            print(f"  {finishing / 1e6:.3f} ms after last dispatch")
    if writing:
        print(f"Output I/O: {writing / 1e6:.3f} ms, {overlap / 1e6:.3f} ms concurrent with segment fetches")


def receive_rates(transfers, receipts):
    """Bucket body callbacks by the number of segment requests in flight."""
    if not receipts:
        return
    changes = Counter()
    for start, end, _ in transfers:
        if start < end:
            changes[start] += 1
            changes[end] -= 1
    times = sorted(changes)
    elapsed = Counter()
    levels = []
    active = previous = 0
    for stamp in times:
        if active:
            elapsed[active] += stamp - previous
        active += changes[stamp]
        levels.append(active)
        previous = stamp
    amounts = Counter()
    for stamp, size in chain.from_iterable(receipts.values()):
        # Half-open fetches. At a shared boundary use the new level.
        index = bisect_right(times, stamp) - 1
        amounts[levels[index] if index >= 0 else 0] += size
    print("Segment body delivery by concurrent fetches:")
    for count, duration in sorted(elapsed.items()):
        size = amounts[count]
        print(f"  {count} active for {duration / 1e6:.3f} ms, {size} bytes, {size * 1000 / duration:.3f} MB/s")
    if amounts[0]:
        print(f"  {amounts[0]} bytes outside timed fetch intervals")


@dataclass
class ByteTiming:
    """Accumulate byte-nanoseconds without matching individual chunk boundaries."""

    received: int = 0
    published: int = 0
    copied: int = 0
    to_publish: int = 0
    to_copy: int = 0

    def receive(self, start, size):
        self.received += size
        self.to_publish -= start * size

    def publish(self, end, size):
        self.published += size
        self.to_publish += end * size
        self.to_copy -= end * size

    def copy(self, start, size):
        self.copied += size
        self.to_copy += start * size

    @staticmethod
    def totals(samples):
        count = size = first = second = 0
        for timing, expected in samples:
            # A discarded retry prefix or a partial read breaks the byte match.
            if (timing is None or
                    not (timing.received == timing.published == timing.copied == expected > 0) or
                    timing.to_publish < 0 or timing.to_copy < 0):
                continue
            count += 1
            size += timing.copied
            first += timing.to_publish
            second += timing.to_copy
        if not size:
            return 0, 0, -1, -1, -1
        scale = size * 1000000
        return count, size, first / scale, second / scale, (first + second) / scale

    @staticmethod
    def describe(index, rows):
        samples = ((r.get("timing"), r["bytes"]) for r in rows if r["success"])
        count, size, first, second, total = ByteTiming.totals(samples)
        if size:
            print(f"  Input {index} mean byte delay ({size} bytes, {count}/{len(rows)} downloads): "
                  f"receive to publish {first:.3f} ms, publish to AVIO {second:.3f} ms, total {total:.3f} ms")


def delivery_midpoint(receipts, writes):
    """Return write share (%) at half the incoming bytes and signed midpoint lag (ns)."""
    def halfway(events, size):
        remaining = (size + 1) // 2
        for stamp, count in events:
            remaining -= count
            if remaining <= 0:
                return stamp

    incoming = sorted(receipts)
    received = sum(size for _, size in incoming)
    written = sum(size for _, size in writes)
    if not received or not written:
        return None
    # Workers export in thread order. Writes all come from the mux thread.
    cutoff = halfway(incoming, received)
    early = sum(size for end, size in writes if end <= cutoff)
    return 100 * early / written, halfway(writes, written) - cutoff


@dataclass
class ReceiveGap:
    """Longest break in segment delivery across all inputs and workers."""
    start: int
    end: int
    active_ns: int
    idle_ns: int
    reader_ns: int
    window_ns: int

    @classmethod
    def measure(cls, callbacks, fetches, waits, windows):
        # Traces are grouped by thread. A short nested callback must not
        # move the end of the current busy interval backwards.
        start = end = 0
        latest = None
        for a, b in sorted(callbacks):
            if latest is not None and a - latest > end - start:
                start, end = latest, a
            if latest is None or b > latest:
                latest = b
        if end == start:
            return None

        def overlap(spans):
            # Sum worker time and wall time separately. Limit sorting to
            # intervals that intersect this gap.
            covered = total = 0
            cursor = start
            for a, b in sorted((max(a, start), min(b, end)) for a, b in spans if a < end and b > start):
                total += b - a
                covered += max(0, b - max(a, cursor))
                cursor = max(cursor, b)
            return total, covered

        active, busy = overlap(fetches)
        return cls(start, end, active, end - start - busy, overlap(waits)[1], overlap(windows)[1])

    def metrics(self):
        duration = self.end - self.start
        return (duration / 1e6, self.active_ns / duration, self.idle_ns / 1e6,
                self.reader_ns / 1e6, self.window_ns / 1e6)

    def describe(self):
        duration, active, idle, waiting, window = self.metrics()
        print(f"Longest receive gap across inputs: {duration:.3f} ms at {self.start / 1e6:.3f} ms")
        print(f"  During receive gap: mean {active:.2f} active fetches, {idle:.3f} ms without a fetch, "
              f"{waiting:.3f} ms with a reader waiting, {window:.3f} ms with a full window")


class BodyGaps:
    """Longest gap between nonempty receive callbacks within one fetch, per input."""

    def __init__(self):
        self.fetches = {}
        self.peak = None
        self.spans = defaultdict(lambda: array("Q"))

    def begin(self, thread, ordinal, end):
        # A retry starts a new response, even on the same thread and segment.
        self.fetches[thread] = ordinal, end, None, 0

    def receive(self, thread, ordinal, start, end, size):
        if not size or thread not in self.fetches:
            return
        owner, limit, previous, received = self.fetches[thread]
        if owner != ordinal or end > limit:
            return
        if previous is not None:
            duration = start - previous
            if duration > 0:
                self.spans[ordinal].extend((previous, start, received))
            if self.peak is None or duration > self.peak[0]:
                self.peak = duration, ordinal, previous, start, received
        self.fetches[thread] = ordinal, limit, end, received + size

    def startup_overlap(self, startup):
        """Overlap of the longest gap with the session waiting to start the mux."""
        if self.peak is None or not startup:
            return -1
        _, _, start, end, _ = self.peak
        return sum(max(0, min(b, end) - max(a, start)) for a, b in startup) / 1e6

    def impact(self, waits):
        """Count only gaps overlapping waits for the segment being received."""
        by_segment = defaultdict(list)
        for start, end, ordinal in waits:
            if end > start and ordinal in self.spans:
                by_segment[ordinal].append((start, end))
        total = count = 0
        worst = None
        for ordinal, intervals in by_segment.items():
            # One reader per input. The first wait that can overlap a gap
            # is the first with an end time strictly past the gap start.
            intervals.sort()
            ends = [end for _, end in intervals]
            gaps = iter(self.spans[ordinal])
            for start, end, prefix in zip(gaps, gaps, gaps, strict=True):
                pos = bisect_right(ends, start)
                overlap = 0
                while pos < len(intervals) and intervals[pos][0] < end:
                    a, b = intervals[pos]
                    overlap += min(b, end) - max(a, start)
                    pos += 1
                if overlap > 0:
                    count += 1
                    total += overlap
                    if worst is None or overlap > worst[0]:
                        worst = overlap, ordinal, end - start, prefix
        return count, total, worst

    def metrics(self, waits, first_write):
        if self.peak is None:
            return -1, -1, -1, -1
        duration, ordinal, start, end, size = self.peak
        # The sole reader of this input can be waiting on a different segment.
        blocked = sum(max(0, min(b, end) - max(a, start)) for a, b, n in waits if n == ordinal)
        early = -1 if first_write is None else int(first_write < end)
        return duration / 1e6, blocked / 1e6, size, early


def wait_delivery(receipts, waits):
    """Split bytes received on a blocked input by the ordinal its reader needs."""
    timelines = {}
    for index, spans in waits.items():
        # A physical input has one reader, so its waits are disjoint.
        ordered = sorted((a, b, n) for a, b, n in spans if a < b)
        timelines[index] = [a for a, _, _ in ordered], ordered
    amounts = defaultdict(lambda: [0, 0, 0])
    for (index, ordinal), chunks in receipts.items():
        if index not in timelines:
            continue
        starts, spans = timelines[index]
        for stamp, size in chunks:
            pos = bisect_right(starts, stamp) - 1
            if pos >= 0 and stamp < spans[pos][1]:
                needed = spans[pos][2]
                group = 0 if ordinal == needed else 1 if ordinal > needed else 2
                amounts[index, needed][group] += size
    return amounts


def startup_delivery(receipts, segments, first_packet):
    """Split early receive callbacks by whether AVIO has started reading that segment."""
    if first_packet is None:
        return
    amounts = defaultdict(dict)
    for owner, chunks in receipts.items():
        received = sum(size for stamp, size in chunks if stamp < first_packet)
        if received:
            amounts[owner[0]][owner] = received
    for index, sizes in sorted(amounts.items()):
        unread = [size for owner, size in sizes.items()
                  if segments[owner].get("first_copy", first_packet) >= first_packet]
        total = sum(sizes.values())
        ahead = sum(unread)
        print(f"Input {index} before first packet: {total} bytes received, "
              f"{ahead} bytes ({100 * ahead / total:.2f}%) from unread segments ({len(unread)}/{len(sizes)})")


def submission_timing(index, rows, last_fetch):
    """Partition successful packet bytes by the end of the final attempt."""
    own = other = tail = packets = 0
    for row in rows:
        if not row["success"] or "fetch_end" not in row:
            continue
        for start, size in row.get("submissions", ()):
            packets += 1
            if start < row["fetch_end"]:
                own += size
            elif start < last_fetch:
                other += size
            else:
                tail += size
    total = own + other + tail
    if total:
        print(f"Input {index} packet submissions: {packets} packets, {total} bytes")
        print(f"  before own fetch ended {own} bytes ({100 * own / total:.2f}%), "
              f"after own fetch, before last {other} bytes ({100 * other / total:.2f}%), "
              f"after all fetches {tail} bytes ({100 * tail / total:.2f}%)")


def packet_delay(prepared, submitted, cutoff):
    """Match the two ordered streams of one track, independent of CSV thread order."""
    if not prepared or len(prepared) != len(submitted):
        return
    ready = later = ready_bytes = later_bytes = 0
    delays = []
    for (end, size, segment), (start, written, source) in zip(prepared, submitted):
        if end > start or size != written or segment != source:
            return
        delays.append(start - end)
        if cutoff is not None and start >= cutoff:
            if end < cutoff:
                ready += 1
                ready_bytes += size
            else:
                later += 1
                later_bytes += size
    longest = max(delays)
    segment = submitted[delays.index(longest)][2]
    location = f" at segment {segment - 1}" if segment else ""
    delays.sort()
    p95 = delays[(len(delays) * 95 - 1) // 100]
    print(f"  Preparation end to submission: p50 {median(delays) / 1e6:.3f} ms, "
          f"p95 {p95 / 1e6:.3f} ms, max {longest / 1e6:.3f} ms{location}")
    if cutoff is not None:
        print(f"  Pending packets at last download: prepared {ready} ({ready_bytes} bytes), "
              f"still to prepare {later} ({later_bytes} bytes)")


def tail_reads(copies, last_download):
    """Count AVIO copies beginning at or after the last worker completed a segment."""
    total = pending = 0
    segments = set()
    for start, segment, size in copies:
        total += size
        if start >= last_download and size:
            pending += size
            segments.add(segment)
    if not total:
        return -1, -1, -1
    return pending, 100 * pending / total, len(segments)


class PacketTail:
    """Keep compact intervals until all download threads have reported their end times."""
    def __init__(self):
        self.reads = defaultdict(lambda: defaultdict(lambda: array("Q")))
        self.writes = defaultdict(lambda: array("Q"))

    def observe(self, name, operation, index, start, end):
        if operation == "ffmpeg.read" and index >= 0 and name in ("ffmpeg.read", "io.copy", "wait.segment"):
            spans = self.reads[index][name]
        elif operation == "ffmpeg.write" and name in ("ffmpeg.write", "io.write"):
            # Interleaving can flush packets from a different input.
            spans = self.writes[name]
        else:
            return
        spans.append(start)
        spans.append(end)

    def describe(self, start, end):
        def elapsed(group, key):
            stamps = iter(group.get(key, ()))
            return sum(max(0, min(b, end) - max(a, start)) for a, b in zip(stamps, stamps)) / 1e6

        if self.writes:
            print(f"  Packet submissions: {elapsed(self.writes, 'ffmpeg.write'):.3f} ms, "
                  f"including {elapsed(self.writes, 'io.write'):.3f} ms in output callbacks")
        for index, spans in sorted(self.reads.items()):
            print(f"  Input {index} packet reads: {elapsed(spans, 'ffmpeg.read'):.3f} ms, "
                  f"including {elapsed(spans, 'io.copy'):.3f} ms copying and "
                  f"{elapsed(spans, 'wait.segment'):.3f} ms waiting for segments")


def tail_activity(start, end, intervals):
    """Clip caller operations to the time from the final download to publication."""
    if "mux" not in intervals:
        return

    def elapsed(key):
        return sum(max(0, min(b, end) - max(a, start)) for a, b in intervals.get(key, ())) / 1e6

    print(f"  Tail: mux {elapsed('mux'):.3f} ms, download shutdown {elapsed('download.finish'):.3f} ms, "
          f"close {elapsed('io.close'):.3f} ms")
    print(f"  Within mux: output I/O {elapsed('io.write'):.3f} ms, packet wait {elapsed('wait.packet'):.3f} ms, "
          f"trailer {elapsed('ffmpeg.trailer'):.3f} ms including its I/O")


def mean_capacity(events, start, end):
    """Each signed change contributes until the end of the download interval."""
    area = sum(row[1] * (end - max(start, row[0])) for row in events if row[0] < end)
    return area / (end - start)


def payload_usage(allocations, storage, start, end):
    """Measure simultaneous retention, including the owner of the last shared reference."""
    allocations.sort()
    live = peak = 0
    at_peak = None
    by_input = Counter()
    highs = Counter()
    for pos, (_, change, (index, _)) in enumerate(allocations):
        live += change
        by_input[index] += change
        highs[index] = max(highs[index], by_input[index])
        if live > peak:
            peak = live
            at_peak = pos
    print(f"Payload block allocations: {peak} bytes peak, {live} bytes outstanding")
    if storage:
        held = high = 0
        reused = sum(change > 0 for _, change, _ in allocations)
        for _, change in sorted(storage):
            held += change
            high = max(high, held)
            reused -= change > 0
        print(f"Storage including spares: {high} bytes peak, {held} bytes outstanding, "
              f"{reused} block reuses")
    if start < end:
        payload = mean_capacity(allocations, start, end)
        line = f"Mean block capacity during download: {payload / 1048576:.2f} MiB in use"
        if storage:
            retained = mean_capacity(storage, start, end)
            line += f", {retained / 1048576:.2f} MiB including spares"
        print(line)
    if at_peak is None or any(index < 0 or segment < 0 for _, _, (index, segment) in allocations):
        return
    # Replay up to the peak once. Copying all live owners for each new high
    # would make long playlists expensive to summarize.
    by_input.clear()
    by_segment = Counter()
    for pos, (_, change, owner) in enumerate(allocations):
        by_input[owner[0]] += change
        by_segment[owner] += change
        if pos == at_peak:
            break
    stamp = allocations[at_peak][0]
    print(f"At payload peak ({stamp / 1e6:.3f} ms):", ", ".join(
        f"input {i} {by_input[i]} bytes (own peak {highs[i]})" for i in sorted(highs)))
    print("Largest buffered segments at that instant:", ", ".join(
        f"input {i} segment {s} {n} bytes" for (i, s), n in by_segment.most_common(5) if n))


def unread_payloads(segments):
    """Whole payloads between successful worker completion and the first AVIO copy."""
    for owner, row in segments.items():
        if row.get("success") and "first_copy" in row:
            end = row["start"] + row["download"]
            if end < row["first_copy"]:
                yield end, row["bytes"], owner
                yield row["first_copy"], -row["bytes"], owner


def read_ahead(allocations, waits, label="later blocks reserved"):
    """Count bytes for later segments only while a reader waits for an earlier segment."""
    edges = defaultdict(list)
    for stamp, change, (index, ordinal) in allocations:
        if index in waits and ordinal >= 0:
            edges[index].append((stamp, 0, ordinal, change))
    for index in sorted(edges):
        # Half-open waits. End the old wait before starting another at the
        # same timestamp, and count only states lasting a positive interval.
        timeline = edges[index]
        for start, end, ordinal in waits[index]:
            if start < end:
                timeline.extend(((start, 1, ordinal, 0), (end, -1, ordinal, 0)))
        live = Counter()
        waiting = peak_segment = None
        previous = ahead = peak = overlap = 0
        for stamp, kind, ordinal, change in sorted(timeline):
            if ahead > 0 and stamp > previous:
                overlap += stamp - previous
                if ahead > peak:
                    peak, peak_segment = ahead, waiting
            if kind == 0:
                live[ordinal] += change
                if not live[ordinal]:
                    del live[ordinal]
                if waiting is not None and ordinal > waiting:
                    ahead += change
            elif kind == 1:
                if waiting is not None:
                    raise ValueError("overlapping reader waits on the same input")
                waiting = ordinal
                ahead = sum(size for n, size in live.items() if n > ordinal)
            else:
                waiting = None
                ahead = 0
            previous = stamp
        if overlap:
            print(f"Input {index} waited {overlap / 1e6:.3f} ms with {label}, "
                  f"peak {peak} bytes while waiting for segment {peak_segment}")


def write_delays(durations):
    """Median, nearest-rank p95, maximum and time share of the slowest 5%."""
    ordered = sorted(durations)
    count = len(ordered)
    if not count:
        return -1, -1, -1, -1
    total = sum(ordered)
    slow = sum(ordered[95 * count // 100:])
    p95 = ordered[(95 * count - 1) // 100]
    return median(ordered) / 1e6, p95 / 1e6, ordered[-1] / 1e6, 100 * slow / total if total else -1


@dataclass
class WriteGap:
    start: int
    duration: int = 0
    packets: int = 0
    size: int = 0
    wait: int = 0


class StagingWrites:
    """Track gaps between output callbacks on the mux thread in preorder."""
    def __init__(self):
        self.thread = self.current = self.first = self.longest = None

    def observe(self, name, thread, start, end, size):
        if self.thread is None and name == "ffmpeg.write":
            self.thread = thread
            self.current = WriteGap(start)
        if thread != self.thread:
            return False
        gap = self.current
        if name == "ffmpeg.write":
            # Include the submission which invokes the next write.
            gap.packets += 1
            gap.size += size
        elif name in ("wait.segment", "wait.packet"):
            gap.wait += end - start
        elif name == "io.write" and size:
            gap.duration = start - gap.start
            if self.first is None:
                self.first = gap
            elif self.longest is None or gap.duration > self.longest.duration:
                self.longest = gap
            self.current = WriteGap(end)
            return True
        return False


@dataclass
class ReaderBatches:
    """Reconstruct handoffs from a reader's preorder events, including partial fills."""
    successful: bool = False
    pending: int = 0
    size: int = 0
    batches: int = 0
    partial: int = 0
    packets: int = 0
    total: int = 0
    largest: int = 0

    def finish(self, partial=False):
        if self.pending and (partial or self.successful):
            self.batches += 1
            self.partial += partial
            self.packets += self.pending
            self.total += self.size
            self.largest = max(self.largest, self.pending)
        self.pending = self.size = 0

    def observe(self, event):
        name = event["operation"]
        if name == "reader.fill":
            self.finish()
            self.successful = event["status"] >= 0
        elif name == "packet.prepare":
            self.pending += 1
            self.size += event["bytes"]
        elif name == "wait.reader_request" and event["function"] == "handoff_partial_batch":
            # A spurious wake can start another wait for the same batch.
            self.finish(partial=True)

    def describe(self, index):
        self.finish()
        if self.batches:
            print(f"Input {index} reader: {self.batches} handoffs, {self.partial} partial, "
                  f"{self.packets} packets, {self.total} bytes, "
                  f"mean {self.packets / self.batches:.2f} packets, peak {self.largest}")


@dataclass
class Track:
    first: dict | None = None
    count: int = 0
    located: int = 0
    size: int = 0
    end: int = 0
    longest_gap: int = 0
    gap_start: int = 0
    first_dts: float | None = None
    last_dts: float | None = None
    regressions: int = 0
    failures: int = 0
    timed_reads: int = 0
    missing_pts: int = 0
    missing_dts: int = 0
    no_duration: int = 0

    def read(self, event):
        self.timed_reads += 1
        self.missing_pts += event["pts"] == -(1 << 63)
        self.missing_dts += event["dts"] == -(1 << 63)
        self.no_duration += event["duration"] <= 0

    def submit(self, event):
        if self.first is None:
            self.first = event
        gap = event["start_ns"] - self.end
        if self.count and gap > self.longest_gap:
            self.longest_gap = gap
            self.gap_start = self.end
        self.end = event["end"]
        self.count += 1
        self.located += event["segment"] > 0
        self.size += event["bytes"]
        self.failures += event["status"] < 0
        if event["dts"] not in ("", -(1 << 63)) and event["time_base_den"]:
            dts = event["dts"] * event["time_base_num"] / event["time_base_den"]
            if self.first_dts is None:
                self.first_dts = dts
            elif dts < self.last_dts:
                self.regressions += 1
            self.last_dts = dts

    def describe(self, index, origin, segments):
        print(f"Track {index}: {self.count} packets, {self.size} bytes, {self.failures} write errors, "
              f"max submission gap {self.longest_gap / 1e6:.3f} ms at {self.gap_start / 1e6:.3f} ms")
        print(f"  Source segment known for {self.located}/{self.count} packets")
        if self.timed_reads:
            print(f"  Demux timing for {self.timed_reads} packets: {self.missing_pts} missing PTS, "
                  f"{self.missing_dts} missing DTS, {self.no_duration} without positive duration")
        first = self.first
        if first and origin is not None and first["input"]:
            elapsed = (first["start_ns"] - origin) / 1e6
            owner = first["input"] - 1, first["segment"] - 1
            detail = f"  Track {index} first submission: {elapsed:.3f} ms, input {owner[0]}"
            if owner[1] >= 0:
                detail += f", segment {owner[1]}"
                segment = segments.get(owner, {})
                pos = first.get("demux_position", "")
                if pos != "" and "io_start" in segment and segment["io_start"] <= pos < segment["io_end"]:
                    detail += f", offset {pos - segment['io_start']} bytes"
            print(detail)
        if self.first_dts is not None:
            print(f"  DTS {self.first_dts:.6f} -> {self.last_dts:.6f} s, {self.regressions} backwards")


@dataclass
class QueueStats:
    peak_pending: int = -1
    peak_audio: int = 0
    blocked: int = 0
    occupied: int = 0
    limit: int = 0
    pending: int = 0
    audio: int = 0

    def observe(self, event):
        if event.get("worker_limit", "") == "":
            return
        limit, occupied, pending, audio = (event[key] for key in QUEUE_FIELDS)
        self.peak_pending = max(self.peak_pending, pending)
        self.peak_audio = max(self.peak_audio, audio)
        if event["operation"] == "wait.window":
            duration = event["wall_ns"]
            self.blocked += duration
            self.limit += duration * limit
            self.occupied += duration * occupied
            self.pending += duration * pending
            self.audio += duration * audio

    def describe(self):
        if self.peak_pending >= 0:
            print(f"Scheduler peak pending media: {self.peak_pending}, peak buffered small audio: {self.peak_audio}")
        if self.blocked:
            print(f"  During window waits: mean {self.occupied / self.blocked:.2f} of "
                  f"{self.limit / self.blocked:.2f} slots occupied, {self.pending / self.blocked:.2f} "
                  f"pending media, {self.audio / self.blocked:.2f} buffered small audio")


@dataclass
class MutexStats:
    count: int = 0
    busy: int = 0
    busy_ns: int = 0
    longest_ns: int = 0

    def observe(self, status, duration):
        self.count += 1
        if status == 1:
            self.busy += 1
            self.busy_ns += duration
            self.longest_ns = max(self.longest_ns, duration)


class SegmentWaits:
    """Track waits by thread. A repeat is attributed to the preceding wait's result."""

    def __init__(self):
        self.previous = {}
        self.count = self.repeats = self.timeouts = self.after_timeout = 0
        self.known = True

    def observe(self, thread, event_id, parent, owner, status):
        self.count += 1
        # Older wait.segment events have status zero, with no timeout information.
        self.known &= status in (1, 2)
        self.timeouts += status == 2
        expected, expired = self.previous.get(thread, (None, False))
        self.previous[thread] = (event_id + 1, parent, owner), status == 2
        if expected != (event_id, parent, owner):
            return False
        self.repeats += 1
        self.after_timeout += expired
        return True


def mux_wait_metrics(statuses):
    """Return the number of reader-result waits and timer expirations."""
    count = sum(statuses.values())
    # Older traces have status zero even if a timer expired.
    return count, statuses[2] if count == statuses[1] + statuses[2] else -1


def split_waits(index, waits, segments):
    """Split only time spent blocked, even across a series of short waits."""
    before = body = buffer = later = unknown = 0
    for start, end, ordinal in waits:
        segment = segments[index, ordinal]
        if not all(key in segment for key in ("start", "received", "published")):
            unknown += end - start
            continue
        worker = min(end, max(start, segment["start"]))
        received = min(end, max(worker, segment["received"]))
        published = min(end, max(received, segment["published"]))
        before += worker - start
        body += received - worker
        buffer += published - received
        later += end - published
    return before, body, buffer, later, unknown


def describe_readiness(rows):
    modes = Counter(s["mode"] for s in rows if "mode" in s)
    if modes:
        print("  Response modes:", ", ".join(f"{key} x {n}" for key, n in sorted(modes.items())))
    stages = ("start", "received", "published", "first_copy")
    timings = []
    for s in rows:
        if all(key in s for key in stages):
            times = [s[key] for key in stages]
            if times != sorted(times):
                raise ValueError("invalid segment receive, publication or read order")
            timings.append(tuple((b - a) / 1e6 for a, b in zip(times, times[1:])))
    if timings:
        print(f"  First payload block ({len(timings)} segments, median ms): " + ", ".join(
            f"{name} {median(values):.3f}" for name, values in
            zip(("worker to bytes", "bytes to publish", "publish to read"), zip(*timings))))


def report(args, trace):
    totals = defaultdict(lambda: [0, 0, 0, 0, 0])
    versions = {}
    has_cpu = False
    usage = None
    selected = []
    roots = defaultdict(int)
    tracks = defaultdict(Track)
    prepared = defaultdict(list)
    submitted_packets = defaultdict(list)
    moments = {}
    staging = StagingWrites()
    segments = defaultdict(dict)
    byte_timing = defaultdict(ByteTiming)
    queue_stats = QueueStats()
    batches = defaultdict(ReaderBatches)
    io_position = {}
    gaps = defaultdict(BodyGaps)
    setup_time = Counter()
    input_reads = defaultdict(Counter)
    copies = defaultdict(list)
    packet_tail = PacketTail() if args.by_concurrency else None
    input_waits = defaultdict(Counter)
    destinations = defaultdict(Counter)
    http = defaultdict(list)
    connections = []
    handshakes = []
    allocations = []
    reader_waits = defaultdict(list)
    wait_stats = defaultdict(SegmentWaits)
    mux_waits = Counter()
    mutex_events = Counter()
    locks = defaultdict(MutexStats)
    storage = []
    intervals = defaultdict(list)
    media_writes = []
    staging_times = array("Q")
    plan = None
    manifest_fetches = []
    transfers = []
    receipts = defaultdict(list)
    callbacks = []
    last_dispatch = 0
    responses = Counter()
    retry_waits = []
    failures = resumed = 0
    if trace:
        trace.write("[")
    separator = ""
    for e in events(args.profile):
        name, role = e["operation"], e["role"]
        if name in ("wait.reader_open", "wait.packet"):
            mux_waits[e["status"]] += 1
        if name == "mutex.acquire":
            mutex_events[e["thread"]] += 1
            locks[role, e["function"]].observe(e["status"], e["wall_ns"])
        owner = e["input"] - 1, e["segment"] - 1
        start, end = e["start_ns"], e["end"]
        if packet_tail is not None:
            packet_tail.observe(name, e["ffmpeg"], owner[0], start, end)
        if not e["parent"]:
            roots[role] += e["cpu_ns"]
            if e.get("trace_bytes"):
                usage = e
        elif e["cpu_ns"]:
            has_cpu = True
        if name in RUNTIME_LIBRARIES:
            version = e["status"]
            versions[RUNTIME_LIBRARIES[name]] = f"{version >> 16}.{(version >> 8) & 255}.{version & 255}"
        if name in ("manifest.hls", "manifest.dash"):
            plan = name.removeprefix("manifest."), start, end
        elif name == "manifest.fetch":
            manifest_fetches.append((start, end))
        if name in ("run", "download.segment", "ffmpeg.write", "output.publish"):
            moments[name] = min(moments.get(name, start), start)
        if name == "download.segment":
            moments["last download"] = max(moments.get("last download", end), end)
            segments[owner]["bytes"] = e["bytes"]
            segments[owner]["download"] = e["wall_ns"]
            segments[owner]["success"] = e["status"] == 0
            segments[owner]["start"] = start
        if name in ("scheduler.dispatch", "wait.scheduler", "wait.window"):
            queue_stats.observe(e)
        if role == "reader" and owner[0] >= 0 and name in ("reader.fill", "packet.prepare", "wait.reader_request"):
            batches[owner[0]].observe(e)
        if name == "scheduler.dispatch":
            segments[owner]["assigned"] = start
            last_dispatch = max(last_dispatch, start)
        if name.startswith("response."):
            segments[owner]["mode"] = name.removeprefix("response.")
        if name == "download.receive" and e["bytes"]:
            segments[owner].setdefault("received", start)
            if args.by_concurrency and owner[1] >= 0:
                gaps[owner[0]].receive(e["thread"], owner[1], start, end, e["bytes"])
                receipts[owner].append((start, e["bytes"]))
                callbacks.append((start, end))
                byte_timing[owner].receive(start, e["bytes"])
        if name == "buffer.publish":
            segments[owner].setdefault("published", end)
            if args.by_concurrency and owner[1] >= 0:
                byte_timing[owner].publish(end, e["bytes"])
        if name in ("wait.packet", "wait.segment", "wait.window", "wait.first_media", "io.write",
                    "mux", "ffmpeg.trailer", "download.finish", "io.close"):
            direct = name == "wait.segment" and role != "reader" and e["ffmpeg"] == "ffmpeg.read"
            intervals["wait.direct" if direct else name].append((start, end))
        if name in ("ffmpeg.write", "io.write", "wait.segment", "wait.packet") and staging.observe(
                name, e["thread"], start, end, e["bytes"]):
            moments.setdefault("first media write", start)
            media_writes.append((end, e["bytes"]))
            staging_times.append(end - start)
        if args.by_concurrency and name == "packet.prepare" and e["track"]:
            prepared[e["track"] - 1].append((end, e["bytes"], e["segment"]))
        if (name == "ffmpeg.read" and e["status"] >= 0 and e["track"] and
                e.get("duration", "") != "" and e.get("pts", "") != "" and e.get("dts", "") != ""):
            tracks[e["track"] - 1].read(e)
        if name == "ffmpeg.write":
            tracks[e["track"] - 1].submit(e)
            if args.by_concurrency:
                submitted_packets[e["track"] - 1].append((start, e["bytes"], e["segment"]))
            if owner[1] >= 0:
                s = segments[owner]
                s["first_submit"] = min(s.get("first_submit", start), start)
                s["last_submit"] = max(s.get("last_submit", start), start)
                if args.by_concurrency and e["status"] >= 0:
                    # The mux thread can precede worker threads in the file.
                    s.setdefault("submissions", []).append((start, e["bytes"]))
        if name == "transfer.attempt" and e["status"]:
            failures += 1
        if name == "wait.retry":
            retry_waits.append(e["wall_ns"])
        if name == "transport.fetch" and owner[1] >= 0:
            if e.get("http_status"):
                responses[e["http_status"]] += 1
            if e.get("accepted_offset"):
                resumed += 1
            if args.by_concurrency:
                gaps[owner[0]].begin(e["thread"], owner[1], end)
            transfers.append((start, end, owner[0]))
            s = segments[owner]
            s["fetch_end"] = max(s.get("fetch_end", 0), end)
        if name in ("ffmpeg.open", "ffmpeg.probe") and owner[0] >= 0:
            setup_time[owner[0]] += end - start
        if name == "ffmpeg.open":
            # A new demux context restarts virtual positions for this input.
            io_position[owner[0]] = 0
        if name == "io.copy" and owner[1] >= 0:
            input_reads[owner[0]][e["ffmpeg"] or "other"] += e["bytes"]
            if args.by_concurrency:
                copies[owner[0]].append((start, owner[1], e["bytes"]))
                byte_timing[owner].copy(start, e["bytes"])
            s = segments[owner]
            if owner[0] in io_position:
                s.setdefault("io_start", io_position[owner[0]])
                io_position[owner[0]] += e["bytes"]
                s["io_end"] = io_position[owner[0]]
            s["first_copy"] = min(s.get("first_copy", start), start)
        if name in ("io.read", "io.read_external") and e["bytes"]:
            destinations[owner[0]][name] += e["bytes"]
        if name == "wait.segment":
            if owner[0] >= 0 and owner[1] >= 0:
                reader_waits[owner[0]].append((start, end, owner[1]))
                input_waits[owner[0]][e["ffmpeg"] or "other"] += end - start
                # Ignore optional mutex probes when testing for adjacent waits.
                sequence = e["id"] - mutex_events[e["thread"]]
                if wait_stats[owner[0]].observe(e["thread"], sequence, e["parent"], owner, e["status"]):
                    segments[owner]["repeats"] = segments[owner].get("repeats", 0) + 1
            segments[owner]["wait"] = segments[owner].get("wait", 0) + e["wall_ns"]
        if name == "buffer.alloc" and not e["status"]:
            allocations.append((end, e["bytes"], owner))
        elif name == "buffer.free":
            allocations.append((start, -e["bytes"], owner))
        elif name == "buffer.reserve" and not e["status"]:
            storage.append((end, e["bytes"]))
        elif name == "buffer.discard":
            storage.append((start, -e["bytes"]))
        if name == "http.perform":
            metrics = http_metrics(e)
            handshake = tls_handshake_us(metrics.get("new_connections", 0), metrics.get("connect_us", -1),
                                         metrics.get("tls_us", -1))
            if handshake is not None:
                handshakes.append(handshake)
            if "new_connections" in metrics:
                connections.append(metrics["new_connections"])
            for key in HTTP_TIMES:
                if metrics.get(key, 0) > 0:
                    http[key].append(metrics[key])
            if owner in segments and "first_byte_us" in metrics:
                s = segments[owner]
                if metrics["first_byte_us"] > s.get("max_ttfb", -1):
                    s["max_ttfb"] = metrics["first_byte_us"]
                    s["new_connections"] = metrics.get("new_connections")
        row = totals[role, name]
        row[0] += 1
        row[1] += e["wall_ns"]
        row[2] += e["wall_ns"]
        row[3] += e["bytes"]
        row[4] += e["cpu_ns"]
        if e["caller"]:
            totals[role, e["caller"]][2] -= e["wall_ns"]
            totals[role, e["caller"]][4] -= e["cpu_ns"]
        if args.segment and owner == tuple(args.segment):
            selected.append(e)
        if trace:
            trace.write(separator)
            separator = ",\n"
            event = dict(ph="X", pid=1, tid=e["thread"], ts=start / 1000, dur=e["wall_ns"] / 1000,
                         name=name, cat=role, args={k: v for k, v in e.items() if v != ""})
            trace.write(json.dumps(event))
    if trace:
        trace.write("]\n")
    for e in sorted(selected, key=lambda event: event["start_ns"]):
        detail = (f"  HTTP={e['http_status']} accepted_offset={e['accepted_offset']}"
                  if e.get("accepted_offset", "") != "" else "")
        if e["track"]:
            detail += f"  track={e['track'] - 1}"
        if e.get("demux_position", "") != "":
            detail += f"  pos={e['demux_position']}"
        if e["operation"] == "http.perform":
            detail += "".join(f" {key}={value}" for key, value in http_metrics(e).items())
        if e.get("worker_limit", "") != "":
            detail += "".join(f" {key}={e[key]}" for key in QUEUE_FIELDS)
        if e["time_base_den"]:
            detail += f"  pts={e['pts']} dts={e['dts']} time_base={e['time_base_num']}/{e['time_base_den']}"
        print(f"{e['start_ns'] / 1e6:10.3f} ms  {e['thread']:3}  {e['operation']:24} {e['wall_ns'] / 1e3:10.2f} us"
              f"  bytes={e['bytes']} status={e['status']}{detail}")
    milestones = sorted(moments.items(), key=lambda item: item[1])
    if versions:
        print("Loaded FFmpeg libraries:", ", ".join(f"{lib} {value}" for lib, value in versions.items()))
    print("From trace start (ms):", ", ".join(f"{key} {t / 1e6:.3f}" for key, t in milestones))
    if plan:
        manifest_activity(plan, manifest_fetches, moments)
    if usage:
        print(f"Process: user {usage['user_us'] / 1e3:.3f} ms, system {usage['system_us'] / 1e3:.3f} ms, "
              f"switches {usage['voluntary_switches']} voluntary / {usage['involuntary_switches']} involuntary, "
              f"faults {usage['minor_faults']} minor / {usage['major_faults']} major")
        if usage["peak_rss_end_bytes"]:
            print(f"Peak RSS including trace: {usage['peak_rss_start_bytes']} -> {usage['peak_rss_end_bytes']} bytes")
        print(f"Trace allocation: {usage['trace_bytes']} of {usage['trace_limit_bytes']} bytes")
    print("Thread CPU (ms):", ", ".join(f"{k} {v / 1e6:.3f}" for k, v in roots.items()))
    extra = "  Self CPU ms" if has_cpu else ""
    print(f"Role         Operation                   Count    Total ms     Self ms        Bytes{extra}")
    for (role, key), (count, wall, own, size, cpu) in sorted(totals.items(), key=lambda item: -item[1][2]):
        extra = f" {cpu / 1e6:12.3f}" if has_cpu else ""
        print(f"{role:12} {key:26} {count:6} {wall / 1e6:11.3f} {own / 1e6:11.3f} {size:12}{extra}")
    pipeline_activity(intervals, transfers, last_dispatch)
    count, expired = mux_wait_metrics(mux_waits)
    if count and expired >= 0:
        print(f"Mux waits for readers: {count}, timeouts: {expired}")
    if locks:
        print("Mutex acquisitions by role and calling function (busy time summed over threads)")
        for (role, function), stats in sorted(locks.items(), key=lambda item: (-item[1].busy_ns, item[0])):
            print(f"  {role} {function}: {stats.busy}/{stats.count} busy, "
                  f"{stats.busy_ns / 1e6:.3f} ms total, {stats.longest_ns / 1e6:.3f} ms max")
    receive_rates(transfers, receipts)
    startup_delivery(receipts, segments, moments.get("ffmpeg.write"))
    startup = intervals.get("wait.first_media", ())
    if startup:
        print(f"Waiting to start mux for first media: {sum(b - a for a, b in startup) / 1e6:.3f} ms")
    if args.by_concurrency:
        gap = ReceiveGap.measure(callbacks, ((a, b) for a, b, _ in transfers),
                                 chain(intervals["wait.segment"], intervals["wait.direct"]), intervals["wait.window"])
        if gap is not None:
            gap.describe()
        midpoint = delivery_midpoint(chain.from_iterable(receipts.values()), media_writes)
        if midpoint is not None:
            share, lag = midpoint
            print(f"Staging at half of received bytes: {share:.2f}% written, midpoint lag {lag / 1e6:.3f} ms")
    queue_stats.describe()
    for index, counts in sorted(batches.items()):
        counts.describe(index)
    written = sum(size for _, size in media_writes)
    first_write = staging.first
    if first_write is not None:
        calls = len(media_writes)
        print(f"Staging after first packet: {calls} writes, mean {written / (1024 * calls):.3f} KiB, "
              f"{sum(staging_times) / 1e6:.3f} ms in callbacks")
        middle, p95, maximum, share = write_delays(staging_times)
        print(f"  Write duration: median {middle:.3f} ms, p95 {p95:.3f} ms, max {maximum:.3f} ms")
        if share >= 0:
            print(f"  Slowest 5% of writes: {share:.2f}% of callback time")
        print(f"First packet submission to first media write: {first_write.duration / 1e6:.3f} ms")
        print(f"  By first media write: {first_write.packets} packets submitted, {first_write.size} bytes, "
              f"mux thread waiting for input {first_write.wait / 1e6:.3f} ms")
    gap = staging.longest
    if gap is not None:
        print(f"Longest gap between staging writes: {gap.duration / 1e6:.3f} ms at {gap.start / 1e6:.3f} ms")
        print(f"  During gap: {gap.packets} packets submitted, {gap.size} bytes, "
              f"mux thread waiting for input {gap.wait / 1e6:.3f} ms")
    if "last download" in moments:
        duration = moments["last download"] - moments["download.segment"]
        payload = sum(s.get("bytes", 0) for s in segments.values())
        if duration:
            print(f"Segment payload: {payload} bytes, {payload * 1000 / duration:.3f} MB/s over {duration / 1e6:.3f} ms")
        if media_writes:
            early = sum(size for end, size in media_writes if end <= moments["last download"])
            print(f"Staging writes by last download: {early}/{written} bytes ({100 * early / written:.2f}%)")
        if "output.publish" in moments:
            tail = moments["output.publish"] - moments["last download"]
            print(f"After last download to publication start: {tail / 1e6:.3f} ms")
            tail_activity(moments["last download"], moments["output.publish"], intervals)
            if packet_tail is not None:
                packet_tail.describe(moments["last download"], moments["output.publish"])
    if responses:
        print("Segment HTTP responses:", ", ".join(f"{key} x {n}" for key, n in sorted(responses.items())))
    if failures or retry_waits or resumed:
        print(f"Failed attempts {failures}, resumed requests {resumed}, retry waits {len(retry_waits)} "
              f"({sum(retry_waits) / 1e6:.3f} ms summed across workers)")
    if allocations:
        payload_usage(allocations, storage, moments.get("download.segment", 0), moments.get("last download", 0))
        read_ahead(allocations, reader_waits)
    if args.by_concurrency:
        read_ahead(unread_payloads(segments), reader_waits, "later segments downloaded but unread")
    for index, track in sorted(tracks.items()):
        track.describe(index, moments.get("download.segment"), segments)
        if args.by_concurrency and not track.failures:
            packet_delay(prepared[index], submitted_packets[index], moments.get("last download"))
    if connections:
        print(f"HTTP connections: {sum(connections)} new across {len(connections)} requests, "
              f"{connections.count(0)} requests without a new connection")
    if handshakes:
        print(f"TLS setup: median {median(handshakes) / 1000:.3f} ms, max {max(handshakes) / 1000:.3f} ms "
              f"({len(handshakes)} request{'s' if len(handshakes) != 1 else ''})")
    for key, times in http.items():
        print(f"HTTP {key} median {median(times):g}, max {max(times)} ({len(times)} nonzero)")
    downloads = defaultdict(list)
    last_fetch = max((end for _, end, _ in transfers), default=0)
    for (index, ordinal), segment in segments.items():
        if "download" in segment:
            if args.by_concurrency:
                segment["timing"] = byte_timing.get((index, ordinal))
            downloads[index].append(segment)
    for index, rows in sorted(downloads.items()):
        times = sorted(s["download"] / 1e6 for s in rows)
        early = [s["fetch_end"] - s["first_copy"] for s in rows
                 if "first_copy" in s and s["first_copy"] < s.get("fetch_end", 0)]
        print(f"Input {index}: {len(rows)} downloads, {sum(s['bytes'] for s in rows)} bytes, "
              f"p50 {median(times):.3f} ms, p95 {times[(len(times) * 95 - 1) // 100]:.3f} ms")
        describe_readiness(rows)
        if index in reader_waits:
            parts = split_waits(index, reader_waits[index], segments)
            stats = wait_stats[index]
            print(f"  Segment waits: {stats.count}, consecutive repeats: {stats.repeats}")
            if stats.known:
                print(f"  Cancellation poll timeouts: {stats.timeouts}, followed by another wait: {stats.after_timeout}")
            labels = ("before worker", "worker to bytes", "bytes to publish", "after first block", "unknown")
            print(f"  Reader blocked {sum(parts) / 1e6:.3f} ms: " + ", ".join(
                f"{label} {duration / 1e6:.3f}" for label, duration in zip(labels, parts)))
            print("  Reader waits by operation: " + ", ".join(
                f"{op} {duration / 1e6:.3f} ms" for op, duration in sorted(input_waits[index].items())))
        reads = input_reads[index]
        if index in setup_time:
            setup_bytes = reads["ffmpeg.open"] + reads["ffmpeg.probe"]
            waits = input_waits[index]
            setup_wait = waits["ffmpeg.open"] + waits["ffmpeg.probe"]
            print(f"  Input {index} open and probe: {setup_bytes} bytes in {setup_time[index] / 1e6:.3f} ms, "
                  f"including {setup_wait / 1e6:.3f} ms waiting for segments")
        if reads:
            print("  AVIO bytes by operation:", ", ".join(f"{key} {n}" for key, n in sorted(reads.items())))
        if index in destinations:
            sizes = destinations[index]
            direct = sizes["io.read_external"]
            print(f"  AVIO bytes returned: {sizes['io.read']} internal, {direct} external "
                  f"({100 * direct / sum(sizes.values()):.2f}% external)")
        queue = sorted((s["start"] - s["assigned"]) / 1e6 for s in rows if "assigned" in s)
        if queue:
            print(f"  Dispatch to worker p50 {median(queue):.3f} ms, max {queue[-1]:.3f} ms")
        buffered = sorted((s["first_copy"] - s["fetch_end"]) / 1e6 for s in rows
                          if "first_copy" in s and "fetch_end" in s and s["first_copy"] >= s["fetch_end"])
        if buffered:
            print(f"  {len(buffered)} segments buffered before first read, "
                  f"median {median(buffered):.3f} ms, max {buffered[-1]:.3f} ms")
        if early:
            print(f"  {len(early)} segments read before fetch returned, "
                  f"median overlap {median(early) / 1e6:.3f} ms")
        submitted = [s for s in rows if "first_submit" in s and "fetch_end" in s]
        if submitted:
            ahead = sum(s["first_submit"] < s["fetch_end"] for s in submitted)
            last = [(s["last_submit"] - s["fetch_end"]) / 1e6 for s in submitted]
            print(f"  {ahead}/{len(submitted)} located segments submitted packets before fetch returned, "
                  f"median last submission minus fetch end {median(last):.3f} ms")
        if args.by_concurrency:
            gap = gaps[index]
            if gap.peak is not None:
                duration, blocked, size, early = gap.metrics(reader_waits[index], moments.get("first media write"))
                print(f"  Input {index} longest body gap: {duration:.3f} ms, reader waiting {blocked:.3f} ms, "
                      f"after {size} bytes of this attempt for segment {gap.peak[1]}")
                overlap = gap.startup_overlap(startup)
                if overlap >= 0:
                    print(f"  Input {index} gap during first media wait: {overlap:.3f} ms")
                if early >= 0:
                    print(f"  First media write before input {index} gap ended: {'yes' if early else 'no'}")
            count, total, worst = gap.impact(reader_waits[index])
            if worst is not None:
                blocked, ordinal, span, prefix = worst
                print(f"  Input {index} reader waited {total / 1e6:.3f} ms across {count} body gaps, "
                      f"max {blocked / 1e6:.3f} ms of {span / 1e6:.3f} ms on segment {ordinal} "
                      f"after {prefix} bytes of this attempt")
            ByteTiming.describe(index, rows)
            size, share, count = tail_reads(copies[index], moments["last download"])
            if size >= 0:
                print(f"  Input {index} AVIO after last download: {size} bytes ({share:.2f}%), segments {count}")
            submission_timing(index, rows, last_fetch)
    delivery = wait_delivery(receipts, reader_waits) if args.by_concurrency else {}
    for (i, n), s in sorted(segments.items(), key=lambda item: -item[1].get("wait", 0))[:5]:
        if "wait" in s:
            detail = ""
            if "max_ttfb" in s:
                detail = f", max TTFB {s['max_ttfb'] / 1e3:.3f} ms"
                if s["new_connections"] is not None:
                    count = s["new_connections"]
                    detail += f" ({count} new connection{'s' if count != 1 else ''})"
            print(f"Input {i} segment {n}: reader waited {s['wait'] / 1e6:.3f} ms{detail}")
            if s.get("repeats"):
                print(f"  Consecutive repeats: {s['repeats']}")
            if args.by_concurrency and s["wait"]:
                current, later, earlier = delivery.get((i, n), (0, 0, 0))
                print(f"  Input bytes during waits: {current} requested, {later} later, {earlier} earlier")
            if s.get("success") and s["download"]:
                rate = s["bytes"] * 1000 / s["download"]
                label = f" ({s['mode']})" if "mode" in s else ""
                print(f"  Worker{label}: {s['bytes']} bytes in {s['download'] / 1e6:.3f} ms ({rate:.3f} MB/s)")
                spans = (span for span in reader_waits[i] if span[2] == n)
                before, body, buffer, later, unknown = split_waits(i, spans, segments)
                if not unknown and before + body + buffer + later:
                    print(f"  Blocked before first block {(before + body + buffer) / 1e6:.3f} ms, "
                          f"after first block {later / 1e6:.3f} ms")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("profile", type=Path)
    parser.add_argument("--segment", type=int, nargs=2, metavar=("INPUT", "ORDINAL"))
    parser.add_argument("--by-concurrency", action="store_true",
                        help="show delivery rates by active fetch count and packet bytes by submission time")
    parser.add_argument("--trace", type=Path, help="create a Perfetto-compatible JSON trace")
    args = parser.parse_args()
    try:
        if args.trace:
            with args.trace.open("x") as trace:
                report(args, trace)
        else:
            report(args, None)
    except (OSError, ValueError, KeyError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
