"""Benchmark manifest resolution, memory transport, demux, remux and publication."""

import argparse
from collections import Counter, defaultdict
import csv
from contextlib import contextmanager, nullcontext
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import re
import resource
import shutil
from threading import Event, Lock, Thread
import time
import os
import sys
from pathlib import Path
from statistics import median
import tempfile
from types import SimpleNamespace

from smoke import compare_remux, probe, run

sys.path.insert(0, str(Path(__file__).parents[1] / "tools"))
from profile_report import (BodyGaps, ByteTiming, delivery_midpoint, mux_wait_metrics, ReceiveGap, SegmentWaits,
                            StagingWrites, tail_reads, tls_handshake_us, write_delays)


def generate(ffmpeg, folder, seconds, size, avc, segment_ms=2000, stereo_kbps=None, hls_interleave=None,
             *, codec=None, transport_stream=True, b_frames=None, fps=30, audio_hz=48000):
    duration = f"{segment_ms / 1000:g}"
    source = [ffmpeg, "-nostdin", "-v", "error", "-f", "lavfi", "-i", f"testsrc2=size={size}:rate={fps}",
              "-f", "lavfi", "-i", f"sine=sample_rate={audio_hz}", "-t", str(seconds), "-map", "0:v", "-map", "1:a",
              "-threads:v", "2", "-g", str(segment_ms * fps // 1000), "-c:a", "aac"]
    if codec != "av1":
        if b_frames is None:
            b_frames = 3 if codec == "hevc" else 0
        source.extend(["-bf", str(b_frames)])
    if stereo_kbps:
        source.extend(["-ac:a", "2", "-b:a", f"{stereo_kbps}k"])
    if codec == "av1":
        video = ["-c:v", "libsvtav1", "-preset", "10", "-crf", "35", "-svtav1-params", "lp=2"]
    elif codec == "hevc":
        video = ["-c:v", "libx265", "-preset", "ultrafast", "-crf", "26",
                 "-x265-params", "pools=none:frame-threads=1:scenecut=0:open-gop=0:log-level=error"]
    elif avc:
        video = ["-c:v", "libx264", "-preset", "ultrafast", "-sc_threshold", "0", "-crf", "24"]
    else:
        video = ["-c:v", "mpeg4", "-q:v", "5"]
    if hls_interleave is not None:
        run(*source, *video, "-f", "hls", "-hls_time", duration, "-hls_playlist_type", "vod",
            "-hls_segment_type", "fmp4", "-hls_segment_options", f"frag_interleave={hls_interleave}",
            "-hls_fmp4_init_filename", "combined-init.m4s", "-hls_segment_filename", "combined-%05d.m4s",
            "master.m3u8", cwd=folder)
        return
    run(*source, *video, "-f", "dash", "-seg_duration", duration, "-use_timeline", "1", "-use_template", "1",
        "-adaptation_sets", "id=0,streams=v id=1,streams=a", "-hls_playlist", "1",
        "-hls_master_name", "master.m3u8", "stream.mpd", cwd=folder)
    if transport_stream:
        run(*source, *(video if avc or codec == "hevc" else ["-c:v", "mpeg2video", "-q:v", "6"]),
            "-f", "hls", "-hls_time", duration, "-hls_list_size", "0", "playlist.m3u8", cwd=folder)


def files_for(folder, kind):
    patterns = ("playlist.m3u8", "*.ts") if kind == "hls" else ("stream.mpd", "master.m3u8", "media*.m3u8", "*.m4s")
    return sorted(item for pattern in patterns for item in folder.glob(pattern))


SOURCE_METRICS = ("source bytes", "source chunks", "source busy ms", "source gap ms")
SOURCE_EDGES = ("before source ms", "after source ms")


class SourceActivity:
    """Accounting for one process on the loopback server's shared link."""

    def __init__(self):
        self.lock = Lock()
        self.size = self.chunks = self.busy = self.gaps = self.end = 0
        self.process_ns = None

    def record(self, start, end, size):
        # Called inside the same critical section that reserves the chunk.
        if self.chunks:
            self.gaps += start - self.end
        self.busy += end - start
        self.size += size
        self.chunks += 1
        self.end = end

    def take(self):
        with self.lock:
            if not self.chunks:
                raise AssertionError("no response body reservations on the simulated link")
            sample = self.size, self.chunks, self.busy / 1e6, self.gaps / 1e6
            if self.process_ns is not None:
                # Reservations and intervening gaps partition the span exactly.
                started, finished = self.process_ns
                first = self.end - self.busy - self.gaps
                if not started <= first <= self.end <= finished:
                    raise AssertionError("source reservation outside the client run")
                sample += ((first - started) / 1e6, (finished - self.end) / 1e6)
                self.process_ns = None
            self.size = self.chunks = self.busy = self.gaps = self.end = 0
            return sample


def loopback_tls(root):
    """Make a temporary HTTPS origin, without changing the machine trust store."""
    import ssl

    openssl = os.environ.get("FMD_TEST_OPENSSL") or shutil.which("openssl")
    if not openssl:
        raise SystemExit("--https needs the openssl executable to create a temporary certificate")
    cert, key = root / "loopback.pem", root / "loopback.key"
    config = root / "loopback.cnf"
    config.write_text("[req]\nprompt=no\ndistinguished_name=subject\nx509_extensions=ext\n"
                      "[subject]\nCN=127.0.0.1\n[ext]\nsubjectAltName=IP:127.0.0.1\n", encoding="ascii")
    run(openssl, "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
        "-config", config, "-out", cert, "-keyout", key)
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(cert, key)
    return context


class SegmentPause:
    """Pause only the specified response, after delivering its first chunk."""
    def __init__(self, filename, milliseconds):
        self.filename = filename
        self.milliseconds = milliseconds
        self.seen = Event()

    def apply(self):
        time.sleep(self.milliseconds / 1000)
        self.seen.set()

    def check(self):
        if not self.seen.is_set():
            raise AssertionError(f"no multi-chunk response for {self.filename}")
        self.seen.clear()


@contextmanager
def serve(source, delay_us, manifest_delay_ms, source_mbps=0, request_ms=0, connection_ms=0, chunk_kib=16,
          *, activity=None, tls=None, pause=None):
    """Serve the same immutable corpus via HTTP/1.1 with range and ETag support."""
    data = {"/" + f.name: memoryview(f.read_bytes()) for f in source.iterdir() if f.is_file()}
    line = activity.lock if activity else Lock()
    available_ns = 0
    chunk_bytes = chunk_kib * 1024

    def pace(length):
        # Reserve one slot on a single shared link. Sleep outside the lock so other
        # connections can queue the next chunk even if this thread wakes up late.
        nonlocal available_ns
        with line:
            start = max(available_ns, time.monotonic_ns())
            available_ns = start + (length * 1000 + source_mbps - 1) // source_mbps
            due = available_ns
            if activity:
                activity.record(start, due, length)
        delay = due - time.monotonic_ns()
        if delay > 0:
            time.sleep(delay / 1e9)

    class Origin(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"
        disable_nagle_algorithm = True
        fresh = True

        def do_GET(self):
            # A path prefix selects the origin behavior for the entire relative
            # playlist tree. Both runners share the same immutable corpus.
            path = self.path
            whole = path.startswith("/whole/")
            untagged = path.startswith("/untagged/")
            if whole or untagged:
                path = path[path.index("/", 1):]
            body = data.get(path)
            if body is None:
                self.send_error(404)
                return
            if self.fresh and connection_ms:
                time.sleep(connection_ms / 1000)
                self.fresh = False
            if request_ms:
                time.sleep(request_ms / 1000)
            if manifest_delay_ms and self.path.endswith((".m3u8", ".mpd")):
                time.sleep(manifest_delay_ms / 1000)
            header = self.headers.get("Range")
            if whole and header == "bytes=0-":
                header = None
            if header:
                match = re.fullmatch(r"bytes=(\d+)-(\d*)", header)
                if not match:
                    self.send_error(416)
                    return
                start = int(match[1])
                end = int(match[2]) if match[2] else len(body) - 1
                if not 0 <= start <= end < len(body):
                    self.send_error(416)
                    return
                self.send_response(206)
                self.send_header("Content-Range", f"bytes {start}-{end}/{len(body)}")
                body = body[start:end + 1]
            else:
                self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            if not untagged:
                self.send_header("ETag", '"fixture"')
            self.end_headers()
            paused = pause is not None and path == "/" + pause.filename
            for offset in range(0, len(body), chunk_bytes):
                if paused and offset == chunk_bytes:
                    pause.apply()
                if delay_us:
                    time.sleep(delay_us / 1e6)
                chunk = body[offset:offset + chunk_bytes]
                if source_mbps:
                    pace(len(chunk))
                self.wfile.write(chunk)

        def log_message(self, *args):
            pass

    class Server(ThreadingHTTPServer):
        # A burst of new connections must not hit the small default listen backlog.
        request_queue_size = 128

    with Server(("127.0.0.1", 0), Origin) as server:
        if tls:
            # Handshake on first I/O in the request thread, never in the accept loop.
            server.socket = tls.wrap_socket(server.socket, server_side=True, do_handshake_on_connect=False)
        thread = Thread(target=server.serve_forever)
        thread.start()
        try:
            yield f"{'https' if tls else 'http'}://127.0.0.1:{server.server_port}"
        finally:
            server.shutdown()
            thread.join()


TIMING_METRICS = ("wall ms", "cpu ms")
USAGE_METRICS = ("system ms", "minor faults", "voluntary switches", "involuntary switches")
PROGRESS_METRICS = ("segment bytes", "end-to-end MB/s")


def http_usage(before, after):
    """Only cumulative child counters can be differenced between successive runs."""
    system = after.ru_stime - before.ru_stime
    cpu = after.ru_utime - before.ru_utime + system
    return (cpu * 1000, system * 1000, after.ru_minflt - before.ru_minflt,
            after.ru_nvcsw - before.ru_nvcsw, after.ru_nivcsw - before.ru_nivcsw)


def http_progress(summary, seconds):
    match = re.fullmatch(r"events=(\d+) segments=(\d+)/(\d+) bytes=(\d+)", summary.strip())
    if not match:
        raise AssertionError(f"missing progress summary: {summary!r}")
    events, completed, total, size = map(int, match.groups())
    if not (completed == total > 0 and events >= 2 * total + 3 and size > 0 and seconds > 0):
        raise AssertionError(f"invalid final progress or elapsed time: {summary!r}, {seconds} s")
    return size, size / (seconds * 1e6)


def http_run(args, runner, base, out, kind, env, mux_option=None, response="range", workers=None, timeout=60,
             *, activity=None):
    url = {"dash": "stream.mpd", "hls-fmp4": "master.m3u8", "hls": "playlist.m3u8"}[kind]
    selection = ["--video-id", "0", "--audio-id", "1"] if kind == "dash" else []
    if mux_option:
        selection += ["--mux-option", mux_option]
    progress = getattr(args, "progress", False)
    if progress:
        selection.append("--progress-summary")
    if response != "range":
        base += f"/{response}"
    env.update(NO_PROXY="127.0.0.1", no_proxy="127.0.0.1")
    before = resource.getrusage(resource.RUSAGE_CHILDREN)
    start = time.monotonic_ns()
    summary = run(runner, out, "--dash" if kind == "dash" else "--hls", f"{base}/{url}", *selection,
                  "--parallel", str(args.workers if workers is None else workers), "--container", args.container,
                  env=env, timeout=timeout)
    end = time.monotonic_ns()
    after = resource.getrusage(resource.RUSAGE_CHILDREN)
    if activity is not None:
        activity.process_ns = start, end
    wall = (end - start) / 1e9
    payload = http_progress(summary, wall) if progress else ()
    return (wall * 1000, *http_usage(before, after), *payload)


TRACE_METRICS = ("first video read ms", "first mux packet ms", "publication start ms", "after download ms",
                 "download MB/s", "to publication MB/s", "mean active fetches", "peak active fetches", "peak payload MiB",
                 "planning ms", "manifest to packet ms", "manifest to publish ms", "first media write ms",
                 "peak storage MiB", "block reuses", "written by download %", "video wait ms",
                 "window wait ms", "mean free slots", "peak pending media", "tail output I/O ms",
                 "before own fetch %", "after last fetch %", "max write gap ms",
                 "pre-packet bytes", "unread at packet %", "tail packet wait ms", "tail trailer ms", "tail shutdown ms",
                 "written at half %", "midpoint lag ms", "video open+probe bytes", "video open+probe ms",
                 "video open+probe wait ms", "to first write packets", "to first write bytes",
                 "to first write wait ms", "segment waits", "repeat waits", "segment timeouts", "repeats after timeout",
                 "video tail read bytes", "video tail read %", "video tail segments",
                 "staging write calls", "mean write KiB", "staging write ms",
                 "median write ms", "p95 write ms", "max write ms", "slow write share %",
                 "video matched bytes", "video receive to publish ms", "video publish to AVIO ms",
                 "video body gap ms", "video gap wait ms", "video pre-gap bytes", "first write before gap end",
                 "video blocking gaps", "video blocked in gaps ms", "video worst gap wait ms",
                 "waiting for first media ms", "video gap during startup ms",
                 "max receive gap ms", "gap mean fetches", "gap without fetch ms",
                 "gap reader wait ms", "gap window wait ms", "mux waits", "mux timeouts")
TLS_METRICS = ("median TLS ms", "max TLS ms")
HTTP_METRICS = ("first video connections", "first video TTFB ms", "new connections")


def memory_peak(events):
    live = high = 0
    for _, delta in sorted(events):
        live += delta
        high = max(high, live)
        if live < 0:
            raise AssertionError("payload released before allocation")
    if live:
        raise AssertionError(f"{live} bytes of segment storage outstanding")
    return high


def check_source_activity(rows, sample, chunk_kib, rate):
    """Reconstruct the server reservations from completed client requests."""
    sizes = [int(row["bytes"]) for row in rows if row["operation"] in ("manifest.fetch", "download.segment")]
    chunk = chunk_kib * 1024
    counts = [divmod(size, chunk) for size in sizes]
    chunks = sum(full + bool(part) for full, part in counts)
    full_ns = (chunk * 1000 + rate - 1) // rate
    total_ns = sum(full * full_ns + (part * 1000 + rate - 1) // rate for full, part in counts)
    if sample[:3] != (sum(sizes), chunks, total_ns / 1e6) or sample[3] < 0:
        raise AssertionError(f"server reservations differ from client requests: {sample!r}")


def startup_times(path, kind, http=False, *, https=False):
    """Use timestamps inside the runner, excluding post-run trace export."""
    times = {}
    payload = last = busy = 0
    fetches = []
    allocations = []
    storage = []
    writes = []
    staging = StagingWrites()
    tail_spans = defaultdict(list)
    packets = []
    fetch_ends = {}
    receipts = []
    reader_waits = []
    window_waits = []
    first_copies = {}
    copies = []
    video_sizes = {}
    gaps = BodyGaps()
    video_waits = []
    byte_timing = defaultdict(ByteTiming)
    connections = []
    handshakes = []
    video_wait = window_wait = free_slot_time = 0
    waits = SegmentWaits()
    mux_waits = Counter()
    mutex_events = Counter()
    setup_ns = setup_wait = setup_bytes = 0
    setup_thread, setup_end = None, 0
    peak_pending = -1
    first_request = None
    first_media = "1" if kind == "hls" else "2"  # skip the MP4 initialization resource
    with path.open(newline="") as stream:
        reader = csv.reader(stream)
        header = next(reader, [])
        columns = {name: index for index, name in enumerate(header)}
        if "thread" not in columns or len(columns) != len(header):
            raise AssertionError("invalid startup trace header")
        # Resolve indices once instead of building a full dictionary for
        # every packet, buffer and I/O operation. Old traces lack queue data.
        col = SimpleNamespace(**columns)
        indexed = "id" in columns and "parent" in columns
        for event in reader:
            if event == ["# complete"]:
                if next(reader, None) is not None:
                    raise AssertionError("unexpected data after startup trace")
                break
            if len(event) != len(header):
                raise AssertionError(f"invalid startup trace row {reader.line_num}")
            name = event[col.operation]
            if name == "mutex.acquire":
                mutex_events[event[col.thread]] += 1
                continue
            if staging.first is None and name in ("ffmpeg.write", "io.write", "wait.packet", "wait.segment"):
                stamp = int(event[col.start_ns])
                staging.observe(name, event[col.thread], stamp, stamp + int(event[col.wall_ns]), int(event[col.bytes]))
            # Only one reader owns input zero at a time. Traces are in
            # preorder by thread. Count nested AVIO work across all epochs.
            if name in ("ffmpeg.open", "ffmpeg.probe") and event[col.input] == "1":
                duration = int(event[col.wall_ns])
                setup_ns += duration
                setup_thread = event[col.thread]
                setup_end = int(event[col.start_ns]) + duration
            if name in ("wait.reader_open", "wait.packet"):
                mux_waits[int(event[col.status])] += 1
            if name == "wait.segment":
                stamp = int(event[col.start_ns])
                duration = int(event[col.wall_ns])
                reader_waits.append((stamp, stamp + duration))
                if indexed:
                    owner = (event[col.input], event[col.segment])
                    thread = event[col.thread]
                    waits.observe(thread, int(event[col.id]) - mutex_events[thread], event[col.parent],
                                  owner, int(event[col.status]))
                else:
                    waits.count += 1
                if event[col.input] == "1":
                    video_wait += duration
                    video_waits.append((stamp, stamp + duration, event[col.segment]))
                    if event[col.thread] == setup_thread and stamp < setup_end:
                        setup_wait += duration
            if name == "wait.window":
                duration = int(event[col.wall_ns])
                stamp = int(event[col.start_ns])
                window_waits.append((stamp, stamp + duration))
                window_wait += duration
                if "worker_limit" in columns and event[col.worker_limit]:
                    free_slot_time += duration * (int(event[col.worker_limit]) - int(event[col.occupied_slots]))
            if "pending_media" in columns and event[col.pending_media]:
                peak_pending = max(peak_pending, int(event[col.pending_media]))
            if name == "buffer.publish" and event[col.input] == "1":
                end = int(event[col.start_ns]) + int(event[col.wall_ns])
                byte_timing[event[col.segment]].publish(end, int(event[col.bytes]))
            if name in ("io.copy", "download.receive"):
                segment = event[col.segment]
                if segment == "0":
                    continue
                stamp = int(event[col.start_ns])
                size = int(event[col.bytes])
                if name == "download.receive":
                    if not size:
                        continue
                    end = stamp + int(event[col.wall_ns])
                    video_segment = segment if event[col.input] == "1" else None
                    if video_segment is not None:
                        gaps.receive(event[col.thread], segment, stamp, end, size)
                        byte_timing[segment].receive(stamp, size)
                    receipts.append((stamp, video_segment, size, end))
                    continue
                if event[col.input] != "1":
                    continue
                byte_timing[segment].copy(stamp, size)
                copies.append((stamp, segment, size))
                if event[col.thread] == setup_thread and stamp < setup_end:
                    setup_bytes += size
                if segment not in first_copies or first_copies[segment] > stamp:
                    first_copies[segment] = stamp
                if segment != first_media:
                    continue
            if name in ("manifest.dash", "manifest.hls"):
                times["manifest"] = int(event[col.start_ns])
                times["planning"] = int(event[col.wall_ns])
            # The mux thread flushes the header before submitting packets. A
            # short Matroska file may write its only cluster during the trailer.
            if name == "io.write":
                start = int(event[col.start_ns])
                media = int(event[col.bytes]) if event[col.thread] == staging.thread else 0
                if media:
                    times.setdefault("media", start)
                writes.append((start, start + int(event[col.wall_ns]), media))
            elif name in ("wait.packet", "ffmpeg.trailer", "download.finish", "wait.first_media"):
                start = int(event[col.start_ns])
                tail_spans[name].append((start, start + int(event[col.wall_ns])))
            if name in ("download.segment", "io.copy", "ffmpeg.write", "output.publish"):
                stamp = int(event[col.start_ns])
                times[name] = min(stamp, times.get(name, stamp))
                if name == "download.segment":
                    size = int(event[col.bytes])
                    payload += size
                    if event[col.input] == "1" and int(event[col.status]) == 0:
                        video_sizes[event[col.segment]] = size
                    last = max(last, stamp + int(event[col.wall_ns]))
                elif name == "ffmpeg.write" and event[col.input] == "1":
                    if int(event[col.segment]) and int(event[col.status]) >= 0:
                        packets.append((event[col.segment], stamp, int(event[col.bytes])))
            elif name == "http.perform" and "new_connections" in columns and event[col.new_connections]:
                connections.append(int(event[col.new_connections]))
                if https:
                    handshake = tls_handshake_us(connections[-1], int(event[col.connect_us] or -1),
                                                 int(event[col.tls_us] or -1))
                    if handshake is not None:
                        handshakes.append(handshake)
                if event[col.input] == "1" and event[col.segment] == first_media:
                    start = int(event[col.start_ns])
                    if first_request is None or start < first_request[0]:
                        first_request = start, connections[-1], int(event[col.first_byte_us] or -1)
            elif name == "transport.fetch" and int(event[col.segment]):
                start = int(event[col.start_ns])
                duration = int(event[col.wall_ns])
                busy += duration
                fetches.append((start, start + duration))
                if event[col.input] == "1":
                    segment = event[col.segment]
                    gaps.begin(event[col.thread], segment, start + duration)
                    fetch_ends[segment] = max(fetch_ends.get(segment, 0), start + duration)
            elif name == "buffer.alloc" and not int(event[col.status]):
                allocations.append((int(event[col.start_ns]) + int(event[col.wall_ns]), int(event[col.bytes])))
            elif name == "buffer.free":
                allocations.append((int(event[col.start_ns]), -int(event[col.bytes])))
            elif name == "buffer.reserve" and not int(event[col.status]):
                storage.append((int(event[col.start_ns]) + int(event[col.wall_ns]), int(event[col.bytes])))
            elif name == "buffer.discard":
                storage.append((int(event[col.start_ns]), -int(event[col.bytes])))
        else:
            raise AssertionError("incomplete startup trace")
    active = peak = 0
    for _, delta in sorted(edge for a, b in fetches if a < b for edge in ((a, 1), (b, -1))):
        active += delta
        peak = max(active, peak)
    high = memory_peak(allocations)
    # Older builds allocate every block directly.
    reserved = memory_peak(storage) if storage else high
    reuses = (len(allocations) - len(storage)) // 2 if storage else 0
    if not payload or not peak or not high or reserved < high or reuses < 0:
        raise AssertionError(f"invalid segment trace: {payload} downloaded, {peak} fetches, {high}/{reserved} bytes")
    origin = times["download.segment"]
    transfer_ns = last - origin
    publication_ns = times["output.publish"] - origin
    written = sum(size for _, _, size in writes)
    early = sum(size for _, end, size in writes if end <= last)

    def tail_ms(spans):
        return sum(max(0, min(end, times["output.publish"]) - max(start, last)) for start, end in spans) / 1e6

    tail_io = tail_ms((start, end) for start, end, _ in writes)
    if not written:
        raise AssertionError("no staging writes after packet submission")
    media_writes = [(start, end) for start, end, size in writes if size]
    longest_gap = max(((b[0] - a[1]) / 1e6 for a, b in zip(media_writes, media_writes[1:])), default=-1)
    # Mux and transport events are grouped by thread, not by timestamp.
    last_fetch = max(end for _, end in fetches)
    first_packet = times["ffmpeg.write"]
    delivered = unread = 0
    for stamp, segment, size, _ in receipts:
        if segment is not None and stamp < first_packet:
            delivered += size
            if first_copies.get(segment, first_packet) >= first_packet:
                unread += size
    midpoint = delivery_midpoint(((stamp, size) for stamp, _, size, _ in receipts),
                                 [(end, size) for _, end, size in writes if size])
    located = before = after = 0
    for segment, stamp, size in packets:
        if segment in fetch_ends:
            located += size
            if stamp < fetch_ends[segment]:
                before += size
            elif stamp >= last_fetch:
                after += size
    metrics = ((times["io.copy"] - origin) / 1e6, (times["ffmpeg.write"] - origin) / 1e6,
               publication_ns / 1e6, (publication_ns - transfer_ns) / 1e6,
               payload * 1000 / transfer_ns, payload * 1000 / publication_ns,
               busy / transfer_ns, peak, high / 1048576, times["planning"] / 1e6,
               (times["ffmpeg.write"] - times["manifest"]) / 1e6,
               (times["output.publish"] - times["manifest"]) / 1e6, (times["media"] - origin) / 1e6,
               reserved / 1048576, reuses, 100 * early / written, video_wait / 1e6, window_wait / 1e6,
               free_slot_time / window_wait if window_wait and peak_pending >= 0 else -1, peak_pending, tail_io,
               100 * before / located if located else -1, 100 * after / located if located else -1, longest_gap,
               delivered or -1, 100 * unread / delivered if delivered else -1,
               tail_ms(tail_spans["wait.packet"]), tail_ms(tail_spans["ffmpeg.trailer"]), tail_ms(tail_spans["download.finish"]))
    metrics += (midpoint[0], midpoint[1] / 1e6) if midpoint else (-1, -1)
    metrics += (setup_bytes, setup_ns / 1e6, setup_wait / 1e6) if setup_thread else (-1, -1, -1)
    first = staging.first
    if first is None or first.start + first.duration != times["media"] or first.wait > first.duration:
        raise AssertionError("incorrect first media write or mux wait")
    metrics += (first.packets, first.size, first.wait / 1e6, waits.count, waits.repeats if indexed else -1)
    metrics += (waits.timeouts, waits.after_timeout) if indexed and waits.known else (-1, -1)
    metrics += tail_reads(copies, last)
    calls = len(media_writes)
    durations = [end - start for start, end in media_writes]
    metrics += (calls, written / (calls * 1024), sum(durations) / 1e6)
    metrics += write_delays(durations)
    samples = ((byte_timing.get(segment), size) for segment, size in video_sizes.items())
    _, matched, to_publish, to_copy, _ = ByteTiming.totals(samples)
    metrics += (matched, to_publish, to_copy)
    metrics += gaps.metrics(video_waits, times["media"])
    count, total, worst = gaps.impact(video_waits)
    metrics += (count, total / 1e6, worst[0] / 1e6 if worst else 0)
    startup = tail_spans["wait.first_media"]
    metrics += (sum(b - a for a, b in startup) / 1e6 if startup else -1, gaps.startup_overlap(startup))
    gap = ReceiveGap.measure(((a, b) for a, _, _, b in receipts), fetches, reader_waits, window_waits)
    metrics += gap.metrics() if gap is not None else (-1,) * 5
    metrics += mux_wait_metrics(mux_waits)
    if https:
        if not handshakes:
            raise AssertionError("no TLS handshake recorded on the HTTPS origin")
        metrics += (median(handshakes) / 1000, max(handshakes) / 1000)
    if http:
        opens, ttfb = first_request[1:] if first_request else (-1, -1)
        metrics += (opens, ttfb / 1000 if ttfb >= 0 else -1,
                    sum(connections) if connections and min(connections) >= 0 else -1)
    return metrics


def memory_sample(raw, paced, startup):
    """The memory runner reports its source counters as bytes, chunks and nanoseconds."""
    wall, cpu, *source = raw.split()
    timing = float(wall), float(cpu)
    if not paced and not source:
        return timing, ()
    if not paced or len(source) != 6:
        raise AssertionError("incorrect memory runner source counters")
    size, chunks, *intervals = map(int, source)
    if min(size, chunks, intervals[0]) <= 0 or min(intervals) < 0 or sum(intervals) != round(timing[0] * 1e6):
        raise AssertionError("memory source intervals must partition the manifest call")
    if startup:
        intervals = intervals[:2]
    return timing, (size, chunks, *(value / 1e6 for value in intervals))


def sample_labels(args):
    if args.startup:
        tls = TLS_METRICS if getattr(args, "https", False) else ()
        labels = TRACE_METRICS + tls + (HTTP_METRICS if args.http else ())
    else:
        labels = TIMING_METRICS + (USAGE_METRICS if args.http else ())
        if args.http and getattr(args, "progress", False):
            labels += PROGRESS_METRICS
    if getattr(args, "source_mbps", 0):
        labels += SOURCE_METRICS
        if not args.startup:
            labels += SOURCE_EDGES
    return labels


def run_order(pair):
    return (1, 0) if pair % 2 else (0, 1)


def paired_timing(samples, index):
    """Return median change, median absolute deviation and count of shorter runs."""
    changes = [after[index] - before[index] for before, after in zip(*samples, strict=True)]
    change = median(changes)
    return change, median(abs(value - change) for value in changes), sum(value < 0 for value in changes)


def video_connections(labels, samples):
    """Split the first media request by connection setup, omitting unavailable timings."""
    opened = labels.index("first video connections")
    ttfb = labels.index("first video TTFB ms")
    first = labels.index("manifest to packet ms")
    for build, rows in zip(("reference", "candidate"), samples, strict=True):
        groups = {"reused": [], "new": []}
        for row in rows:
            if row[opened] >= 0:
                groups["new" if row[opened] else "reused"].append(row)
        for label, requests in groups.items():
            if requests:
                times = [r[ttfb] for r in requests if r[ttfb] >= 0]
                ready = median(r[first] for r in requests)
                response = f"{median(times):.3f} ms" if times else "unavailable"
                print(f"  First video {build} {label} {len(requests)}/{len(rows)}, "
                      f"median TTFB {response}, manifest to packet {ready:.3f} ms")


def video_info(ffprobe, path):
    return run(ffprobe, "-v", "error", "-select_streams", "v:0", "-show_entries",
               "stream=codec_name,width,height,avg_frame_rate,r_frame_rate,extradata_hash,has_b_frames",
               "-show_data_hash", "sha256", "-of", "csv=p=0", path).strip()


def join_fmp4(source, index, complete):
    if (source / "combined-init.m4s").is_file():
        parts = [source / "combined-init.m4s", *sorted(source.glob("combined-[0-9]*.m4s"))]
    else:
        parts = [source / f"init-stream{index}.m4s", *sorted(source.glob(f"chunk-stream{index}-*.m4s"))]
    with complete.open("xb") as target:
        for part in parts:
            with part.open("rb") as stream:
                shutil.copyfileobj(stream, target)


def verify_av1_frames(args, source, output):
    """A stream copy can preserve broken encoder output byte for byte."""
    for decoder in dict.fromkeys((os.environ.get("FMD_TEST_AV1_ENCODER", args.ffmpeg), args.ffmpeg)):
        names = run(decoder, "-hide_banner", "-decoders").split()
        codec = next((name for name in ("libdav1d", "libaom-av1") if name in names), None)
        if (codec and "framehash" in run(decoder, "-hide_banner", "-muxers").split() and
                "rawvideo" in run(decoder, "-hide_banner", "-encoders").split()):
            break
    else:
        print("Skipping AV1 frame check (requires a software decoder, rawvideo and framehash)", file=sys.stderr)
        return

    def frames(path):
        digest = run(decoder, "-nostdin", "-v", "error", "-xerror", "-c:v", codec, "-threads:v", "2", "-i", path,
                     "-map", "0:v:0", "-fps_mode", "passthrough", "-c:v", "rawvideo", "-threads:v", "1",
                     "-f", "framehash", "-hash", "sha256", "pipe:1", timeout=args.runner_timeout)
        return [line.rsplit(",", 1)[-1].strip() for line in digest.splitlines() if line and not line.startswith("#")]

    with tempfile.TemporaryDirectory(dir=output.parent) as temp:
        video = Path(temp) / "source.mp4"
        join_fmp4(source, 0, video)
        original = frames(video)
        if len(original) != args.fps * args.seconds or any(len(value) != 64 for value in original):
            raise AssertionError(f"unexpected generated AV1 frame count or hash ({len(original)} frames)")
        if frames(output) != original:
            raise AssertionError("AV1 frame hashes changed during remux")


def stock_fmp4_inputs(root, source):
    inputs = []
    combined = (source / "combined-init.m4s").is_file()
    for index in range(1 if combined else 2):
        complete = root / f"stream{index}.mp4"
        join_fmp4(source, index, complete)
        inputs.extend(["-i", complete])
    return inputs, "0:a:0" if combined else "1:a:0"


def stock_ts_input(root, source):
    """Keep playlist order even for unpadded names such as playlist10.ts."""
    segments = {path.name: path for path in source.glob("*.ts")}
    entries = [line.strip() for line in (source / "playlist.m3u8").read_text(encoding="utf-8").splitlines()
               if line.strip() and not line.startswith("#")]
    if not entries or any(name not in segments for name in entries):
        raise ValueError("the stock TS check requires a generated playlist of local .ts files")
    complete = root / "stream.ts"
    with complete.open("xb") as target:
        for name in entries:
            with segments[name].open("rb") as stream:
                shutil.copyfileobj(stream, target)
    return complete


def stock_remuxes(args, root, source, transport_stream=False):
    """Make independent timing references for the generated two-track corpus."""
    # Match the downloader's nonseekable MPEG-TS demuxer. Prepare once, outside timing.
    transport = stock_ts_input(root, source) if transport_stream else None
    if transport:
        inputs, audio = ["-f", "mpegts", "-i", "pipe:0"], "0:a:0"
    else:
        inputs, audio = stock_fmp4_inputs(root, source)
    outputs = []
    for index, executable in enumerate((args.reference_ffmpeg, args.ffmpeg)):
        output = root / f"stock-{'ts' if transport_stream else 'mp4'}-{index}.mkv"
        with (transport.open("rb") if transport else nullcontext()) as stdin:
            run(executable, "-nostdin", "-v", "error", "-copyts", *inputs, "-map", "0:v:0", "-map", audio,
                "-c", "copy", "-avoid_negative_ts", "make_zero", "-flush_packets", "1",
                "-max_interleave_delta", "10000000", output, stdin=stdin)
        outputs.append(output)
    # AAC encoder delay can shift timestamps and change the last packet duration
    # between FFmpeg releases. Still require byte-identical samples in the same order.
    left, right = [probe(args.ffprobe, output) for output in outputs]
    if left[0] != right[0] or any([p[3] for p in left[1][k]] != [p[3] for p in right[1][k]] for k in left[1]):
        raise AssertionError("FFmpeg versions produced different streams or packet data")
    return outputs


def check_packet_sources(rows, kind, summary):
    """Reconstruct AVIO boundaries independently for the continuous generated fixtures."""
    sizes = defaultdict(dict)
    for event in rows:
        if event["operation"] == "download.segment":
            sizes[event["input"]][int(event["segment"])] = int(event["bytes"])
    intervals = {}
    for index, parts in sizes.items():
        offset = 0
        for segment, size in sorted(parts.items()):
            intervals[index, segment] = offset, offset + size
            offset += size
    counts = defaultdict(Counter)
    first_requests = min(int(e["start_ns"]) for e in rows if e["operation"] == "download.segment")
    tracks = set()
    reads = defaultdict(list)
    blocks = Counter()
    for e in rows:
        operation = e["operation"]
        if operation in ("scheduler.dispatch", "wait.window"):
            occupied = int(e["occupied_slots"])
            limit = int(e["worker_limit"])
            if not 0 <= occupied <= limit or (operation == "wait.window" and occupied == limit):
                raise AssertionError("incorrect scheduler slot accounting")
            if not 0 <= int(e["buffered_audio"]) <= int(e["pending_media"]):
                raise AssertionError("incorrect buffered media counters")
        if operation in ("buffer.alloc", "buffer.free") and not int(e["status"]):
            owner = e["input"], int(e["segment"])
            if owner not in intervals:
                raise AssertionError("payload block has no source segment")
            blocks[owner, int(e["bytes"])] += 1 if operation == "buffer.alloc" else -1
        if operation not in ("ffmpeg.read", "packet.prepare", "ffmpeg.write") or int(e["status"]) < 0:
            continue
        segment = int(e["segment"])
        counts[operation][e["input"], e["track"], segment] += 1
        if operation == "ffmpeg.read":
            if (not all(e[key] for key in ("pts", "dts", "duration", "time_base_num", "time_base_den")) or
                    int(e["time_base_num"]) <= 0 or int(e["time_base_den"]) <= 0):
                raise AssertionError("missing original packet timing")
            reads[e["track"]].append(e)
        if operation != "ffmpeg.write":
            continue
        if not int(e["track"]):
            raise AssertionError("packet not mapped to its output track")
        if e["track"] not in tracks:
            tracks.add(e["track"])
            elapsed = (int(e["start_ns"]) - first_requests) / 1e6
            label = f"Track {int(e['track']) - 1} first submission: {elapsed:.3f} ms, input {int(e['input']) - 1}"
            if segment:
                begin, _ = intervals[e["input"], segment]
                label += f", segment {segment - 1}, offset {int(e['demux_position']) - begin} bytes"
            if label not in summary:
                raise AssertionError(f"missing or incorrect first packet location: {label}")
        if kind == "hls" and not e["demux_position"]:
            if segment:
                raise AssertionError("attributed a packet without a known TS position")
            continue
        if not segment or not e["demux_position"]:
            raise AssertionError("missing packet source")
        start, end = intervals[e["input"], segment]
        if not start <= int(e["demux_position"]) < end:
            raise AssertionError("packet attributed to the wrong segment")
    if not counts["ffmpeg.write"] or not counts["ffmpeg.read"] == counts["packet.prepare"] == counts["ffmpeg.write"]:
        raise AssertionError("packet sources changed across the demux-to-mux handoff")
    if not blocks or any(blocks.values()):
        raise AssertionError("payload blocks changed owner or size before release")
    for track, packets in reads.items():
        missing_pts = sum(int(e["pts"]) == -(1 << 63) for e in packets)
        missing_dts = sum(int(e["dts"]) == -(1 << 63) for e in packets)
        no_duration = sum(int(e["duration"]) <= 0 for e in packets)
        detail = (f"Demux timing for {len(packets)} packets: {missing_pts} missing PTS, "
                  f"{missing_dts} missing DTS, {no_duration} without positive duration")
        section = summary.partition(f"Track {int(track) - 1}: ")[2].partition("\nTrack ")[0]
        if detail not in section:
            raise AssertionError(f"incorrect input packet timing for track {track}")


def check_http_response(rows, kind, response):
    """Only strong, validated ranges should make media bytes available early."""
    first = "1" if kind == "hls" else "2"
    events = [row for row in rows if row["input"] == "1" and row["segment"] == first]
    codes = [row["http_status"] for row in events if row["operation"] == "transport.fetch"]
    published = [row["status"] for row in events if row["operation"] == "buffer.publish"]
    modes = [row["operation"] for row in events if row["operation"].startswith("response.")]
    if modes != [f"response.{response}"]:
        raise AssertionError(f"incorrect HTTP response mode for {response}: {modes}")
    if codes != ["200" if response == "whole" else "206"]:
        raise AssertionError(f"unexpected HTTP response for {response}: {codes}")
    if not published or set(published) != {"1" if response == "range" else "0"}:
        raise AssertionError(f"incorrect segment streaming mode for {response}")
    request, = (row for row in events if row["operation"] == "http.perform")
    return int(request["new_connections"]), int(request["first_byte_us"]) / 1000


def benchmark(args, root, source, kind, base, stock, activity=None, pause=None):
    files = files_for(source, kind)
    extension = "mkv" if args.container == "matroska" else "mp4"
    outputs = [root / f"{kind}-{i}.{extension}" for i in range(2)]
    runners = [args.reference or args.cli, args.cli]
    samples = [[], []]
    for cycle in range(args.runs + 1):
        for i in run_order(cycle):
            out = outputs[i]
            out.unlink(missing_ok=True)
            flags = [] if args.reference or i == 1 else ["--full"]
            if args.progress:
                flags.append("--progress")
            if args.delay_us:
                flags.append(f"--delay-us={args.delay_us}")
            env = os.environ.copy()
            if args.https:
                env["FMD_TEST_HTTPS_CA_FILE"] = str((root / "loopback.pem").resolve())
            if not i and args.reference_runtime:
                env["FMD_TEST_FFMPEG_DIR"] = str(args.reference_runtime.resolve())
            env.pop("FMD_PROFILE", None)
            trace = root / f"{kind}.csv"
            if args.startup and cycle:
                trace.unlink(missing_ok=True)
                env["FMD_PROFILE"] = str(trace)
            if args.profile and not cycle and i:
                env["FMD_PROFILE"] = str(trace)
                env["FMD_PROFILE_PACKETS"] = "1"
                env["FMD_PROFILE_CPU"] = "1"
            option = args.candidate_mux_option if i else args.reference_mux_option
            workers = args.workers if i else args.reference_workers
            if base:
                response = args.response if i else args.reference_response
                timing = http_run(args, runners[i], base, out, kind, env, option, response, workers,
                                  timeout=args.runner_timeout, activity=None if args.startup else activity)
                if pause:
                    pause.check()
                # Reset link counters after each run, including warm-ups.
                origin = activity.take() if activity else ()
            else:
                if args.source_mbps:
                    flags.append(f"--source-MBps={args.source_mbps}")
                if args.request_ms:
                    flags.append(f"--request-ms={args.request_ms}")
                if args.source_chunk_kib != 16:
                    flags.append(f"--source-chunk-kib={args.source_chunk_kib}")
                if option:
                    flags.append(f"--mux-option={option}")
                raw = run(runners[i], out, kind, str(workers), args.container, *flags, *files,
                          env=env, timeout=args.runner_timeout)
                timing, origin = memory_sample(raw, args.source_mbps, args.startup)
            if cycle:
                metrics = startup_times(trace, kind, args.http, https=args.https) if args.startup else timing
                if args.startup and metrics[TRACE_METRICS.index("peak active fetches")] > workers:
                    raise AssertionError(f"segment concurrency exceeded {workers} workers")
                samples[i].append((*metrics, *origin, out.stat().st_size))
        if not cycle or cycle == args.runs:
            if stock:
                for actual, expected in zip(outputs, stock):
                    compare_remux(args.ffprobe, actual, expected)
            else:
                compare_remux(args.ffprobe, outputs[1], outputs[0])
            if not cycle:
                previous, current = [video_info(args.ffprobe, output) for output in outputs]
                if (args.avc or args.codec) and args.fixtures is None and kind != "hls":
                    rates = run(args.ffprobe, "-v", "error", "-select_streams", "v:0", "-show_entries",
                                "stream=avg_frame_rate,r_frame_rate", "-of", "csv=p=0", outputs[1]).strip()
                    if rates != f"{args.fps}/1,{args.fps}/1":
                        raise AssertionError(f"generated {args.fps} fps video changed rate to {rates}")
                # FFmpeg releases can write distinct HEVC configuration records.
                # Require each to match the corresponding stock muxer exactly.
                if stock:
                    for actual, expected in zip((previous, current), stock):
                        original = video_info(args.ffprobe, expected)
                        if actual != original:
                            raise AssertionError(f"video metadata differs from {expected.name}: {actual!r} != {original!r}")
                    previous, current = (value.partition(",SHA256:")[0] for value in (previous, current))
                if previous != current:
                    raise AssertionError(f"video metadata changed: {previous!r} -> {current!r}")
        if not cycle and args.profile:
            if args.codec == "av1":
                verify_av1_frames(args, source, outputs[1])
            path = root / f"{kind}.csv"
            metrics = startup_times(path, kind, args.http, https=args.https)
            if args.http and metrics[-1] < 1:
                raise AssertionError("missing HTTP connection counts")
            if metrics[TRACE_METRICS.index("peak active fetches")] > args.workers:
                raise AssertionError("segment concurrency exceeded the selected number of workers")
            text = path.read_text()
            if "fixture.invalid" in text or not text.endswith("# complete\n"):
                raise AssertionError("invalid or unredacted profile")
            summary = run(sys.executable, "-B", Path(__file__).parents[1] / "tools/profile_report.py",
                          path, "--by-concurrency")
            if args.https:
                middle, maximum = metrics[len(TRACE_METRICS):len(TRACE_METRICS) + 2]
                if f"TLS setup: median {middle:.3f} ms, max {maximum:.3f} ms" not in summary:
                    raise AssertionError("TLS setup times differ from profile report")
            planning = metrics[TRACE_METRICS.index("planning ms")]
            publication = metrics[TRACE_METRICS.index("manifest to publish ms")]
            if f"planning took {planning:.3f} ms" not in summary or f"publication start {publication:.3f} ms" not in summary:
                raise AssertionError("manifest timings differ from profile report")
            pending = metrics[TRACE_METRICS.index("peak pending media")]
            if pending < 1 or f"Scheduler peak pending media: {pending}," not in summary:
                raise AssertionError("pending media counts differ from profile report")
            writes = metrics[TRACE_METRICS.index("staging write calls")]
            mean = metrics[TRACE_METRICS.index("mean write KiB")]
            elapsed = metrics[TRACE_METRICS.index("staging write ms")]
            expected = f"Staging after first packet: {writes} writes, mean {mean:.3f} KiB, {elapsed:.3f} ms in callbacks"
            if expected not in summary:
                raise AssertionError("staging writes differ from profile report")
            pos = TRACE_METRICS.index("median write ms")
            middle, p95, maximum, share = metrics[pos:pos + 4]
            line = f"Write duration: median {middle:.3f} ms, p95 {p95:.3f} ms, max {maximum:.3f} ms"
            if line not in summary or (share >= 0 and f"Slowest 5% of writes: {share:.2f}%" not in summary):
                raise AssertionError("write latencies differ from profile report")
            pos = TRACE_METRICS.index("video body gap ms")
            duration, blocked, size, early = metrics[pos:pos + 4]
            if duration >= 0:
                line = (f"Input 0 longest body gap: {duration:.3f} ms, reader waiting {blocked:.3f} ms, "
                        f"after {size} bytes of this attempt")
                gap_line = f"First media write before input 0 gap ended: {'yes' if early else 'no'}"
                if not 0 <= blocked <= duration or line not in summary or gap_line not in summary:
                    raise AssertionError("body gap differs from profile report")
            count, total, worst = metrics[pos + 4:pos + 7]
            line = f"Input 0 reader waited {total:.3f} ms across {count} body gaps, max {worst:.3f} ms"
            if count and line not in summary:
                raise AssertionError("blocking body gaps differ from profile report")
            startup, overlap = metrics[pos + 7:pos + 9]
            if f"Waiting to start mux for first media: {startup:.3f} ms" not in summary:
                raise AssertionError("session startup wait differs from profile report")
            pos = TRACE_METRICS.index("mux waits")
            count, expired = metrics[pos:pos + 2]
            if count and expired >= 0:
                line = f"Mux waits for readers: {count}, timeouts: {expired}"
                if line not in summary or not 0 <= expired <= count:
                    raise AssertionError("mux reader waits differ from profile report")
            if overlap >= 0 and f"Input 0 gap during first media wait: {overlap:.3f} ms" not in summary:
                raise AssertionError("body gap during mux startup differs from profile report")
            pos = TRACE_METRICS.index("max receive gap ms")
            duration, active, idle, waiting, window = metrics[pos:pos + 5]
            if duration >= 0:
                line = (f"During receive gap: mean {active:.2f} active fetches, {idle:.3f} ms without a fetch, "
                        f"{waiting:.3f} ms with a reader waiting, {window:.3f} ms with a full window")
                if f"Longest receive gap across inputs: {duration:.3f} ms" not in summary or line not in summary:
                    raise AssertionError("receive gap across inputs differs from profile report")
            tail_io = metrics[TRACE_METRICS.index("tail output I/O ms")]
            packet_wait = metrics[TRACE_METRICS.index("tail packet wait ms")]
            trailer = metrics[TRACE_METRICS.index("tail trailer ms")]
            shutdown = metrics[TRACE_METRICS.index("tail shutdown ms")]
            tail = f"Within mux: output I/O {tail_io:.3f} ms, packet wait {packet_wait:.3f} ms, trailer {trailer:.3f} ms"
            if tail not in summary or f"download shutdown {shutdown:.3f} ms" not in summary:
                raise AssertionError("work after downloads differs from profile report")
            pending = metrics[TRACE_METRICS.index("video tail read bytes")]
            fraction = metrics[TRACE_METRICS.index("video tail read %")]
            count = metrics[TRACE_METRICS.index("video tail segments")]
            if f"Input 0 AVIO after last download: {pending} bytes ({fraction:.2f}%), segments {count}" not in summary:
                raise AssertionError("input copies after downloads differ from profile report")
            share = metrics[TRACE_METRICS.index("written by download %")]
            if "Staging writes by last download:" not in summary or f"({share:.2f}%)" not in summary:
                raise AssertionError("staging write overlap differs from profile report")
            halfway = metrics[TRACE_METRICS.index("written at half %")]
            lag = metrics[TRACE_METRICS.index("midpoint lag ms")]
            if not 0 <= halfway <= 100 or f"{halfway:.2f}% written, midpoint lag {lag:.3f} ms" not in summary:
                raise AssertionError("staging midpoint differs from profile report")
            gap = metrics[TRACE_METRICS.index("max write gap ms")]
            if gap >= 0 and f"Longest gap between staging writes: {gap:.3f} ms" not in summary:
                raise AssertionError("maximum write gap differs from profile report")
            n = metrics[TRACE_METRICS.index("to first write packets")]
            size = metrics[TRACE_METRICS.index("to first write bytes")]
            wait = metrics[TRACE_METRICS.index("to first write wait ms")]
            if (f"By first media write: {n} packets submitted, {size} bytes, "
                    f"mux thread waiting for input {wait:.3f} ms") not in summary:
                raise AssertionError("first media write counters differ from profile report")
            matched = metrics[TRACE_METRICS.index("video matched bytes")]
            publish = metrics[TRACE_METRICS.index("video receive to publish ms")]
            copy = metrics[TRACE_METRICS.index("video publish to AVIO ms")]
            delay = next((s for s in summary.splitlines() if "Input 0 mean byte delay" in s), "")
            if (not matched or f"({matched} bytes," not in delay or
                    f"receive to publish {publish:.3f} ms, publish to AVIO {copy:.3f} ms" not in delay):
                raise AssertionError("mean byte delay differs from profile report")
            setup_bytes = metrics[TRACE_METRICS.index("video open+probe bytes")]
            setup_ms = metrics[TRACE_METRICS.index("video open+probe ms")]
            setup_wait = metrics[TRACE_METRICS.index("video open+probe wait ms")]
            detail = (f"Input 0 open and probe: {setup_bytes} bytes in {setup_ms:.3f} ms, "
                      f"including {setup_wait:.3f} ms waiting for segments")
            if not 0 <= setup_wait <= setup_ms or detail not in summary:
                raise AssertionError("AVIO bytes or wait time during open and probe differ from profile report")
            delivered = metrics[TRACE_METRICS.index("pre-packet bytes")]
            unread = metrics[TRACE_METRICS.index("unread at packet %")]
            line = next((s for s in summary.splitlines() if s.startswith("Input 0 before first packet:")), "")
            if delivered <= 0 or f": {delivered} bytes received," not in line or f"({unread:.2f}%)" not in line:
                raise AssertionError("delivery before first packet differs from profile report")
            before = metrics[TRACE_METRICS.index("before own fetch %")]
            after = metrics[TRACE_METRICS.index("after last fetch %")]
            if before >= 0:
                submission = summary.partition("Input 0 packet submissions:")[2].splitlines()
                if (len(submission) < 2 or f"({before:.2f}%)" not in submission[1].split(",", 1)[0] or
                        not submission[1].endswith(f"({after:.2f}%)")):
                    raise AssertionError("packet submission timing differs from profile report")
            if ((args.avc or args.codec) and args.fixtures is None and kind != "hls"
                    and min(args.seconds * 1000, args.segment_ms) * args.fps >= 21000):
                # For larger interleave limits the actual first AAC position
                # depends on the encoder and the muxer's packet ordering.
                early_audio = args.hls_interleave is None or 0 < args.hls_interleave < 20
                if early_audio and "ffmpeg.index_rate" not in summary:
                    raise AssertionError("constant-rate video fixture did not use the fragment index")
                if args.hls_interleave == 0 and "ffmpeg.index_rate" in summary:
                    raise AssertionError("grouped video followed by AAC should use regular probing")
            rows = list(csv.DictReader(text.splitlines()[:-1]))
            if base and args.progress:
                size = sum(int(row["bytes"]) for row in rows if row["operation"] == "download.segment")
                if size != timing[-2]:
                    raise AssertionError("progress payload differs from downloaded segment sizes")
            if args.source_mbps and args.fixtures is None:
                # The generated origin returns each resource once, without retries.
                check_source_activity(rows, origin, args.source_chunk_kib, args.source_mbps)
            calls = Counter(row["operation"] for row in rows)
            waits = re.findall(r"^  Segment waits: (\d+), consecutive repeats: (\d+)$", summary, re.MULTILINE)
            counts = tuple(sum(int(pair[i]) for pair in waits) for i in range(2))
            if (counts[0] != calls["wait.segment"] or counts[0] != metrics[TRACE_METRICS.index("segment waits")]
                    or counts[1] != metrics[TRACE_METRICS.index("repeat waits")]):
                raise AssertionError("segment wait counts differ from profile report")
            if metrics[TRACE_METRICS.index("segment timeouts")] >= 0:
                pattern = r"^  Cancellation poll timeouts: (\d+), followed by another wait: (\d+)$"
                polls = re.findall(pattern, summary, re.MULTILINE)
                totals = tuple(sum(int(pair[i]) for pair in polls) for i in range(2))
                if (totals[0] != metrics[TRACE_METRICS.index("segment timeouts")]
                        or totals[1] != metrics[TRACE_METRICS.index("repeats after timeout")]):
                    raise AssertionError("segment timeout counts differ from profile report")
            for library in ("avformat", "avcodec", "avutil"):
                name = f"runtime.{library}_version"
                if calls[name] != 1:
                    raise AssertionError(f"expected exactly one {name} call in the muxer")
                version = next(int(row["status"]) for row in rows if row["operation"] == name)
                parts = version.to_bytes(3, "big")
                if not parts[0] or f"lib{library} {'.'.join(map(str, parts))}" not in summary:
                    raise AssertionError(f"missing or incorrect lib{library} runtime version")
            callbacks = calls["progress.callback"]
            if callbacks != calls["progress.snapshot"] or bool(callbacks) != args.progress:
                raise AssertionError("progress events do not match the observer setting")
            if callbacks and callbacks < 2 * calls["download.segment"] + 3:
                raise AssertionError("missing dispatch, completion or stage callbacks")
            if args.fixtures is None:
                copied, returned = Counter(), Counter()
                for row in rows:
                    if row["operation"] == "io.copy":
                        copied[row["input"]] += int(row["bytes"])
                    elif row["operation"] in ("io.read", "io.read_external"):
                        returned[row["input"]] += int(row["bytes"])
                if not copied or "0" in returned or returned != copied:
                    raise AssertionError(f"AVIO bytes differ from input copies: {returned} vs {copied}")
                check_packet_sources(rows, kind, summary)
                if kind != "hls" and args.hls_interleave is None:
                    for index in range(2):
                        sizes = [int(row["bytes"]) for row in rows
                                 if row["operation"] == "ffmpeg.write" and row["input"] == str(index + 1)]
                        expected = f"{len(sizes)} packets, {sum(sizes)} bytes,"
                        if not sizes or not any(line.startswith(f"Input {index} reader:") and expected in line
                                                for line in summary.splitlines()):
                            raise AssertionError(f"reader handoffs differ from submitted packets for input {index}")
                if kind == "hls" and args.workers > 1:
                    work = [row["operation"] for row in rows
                            if row["operation"] in ("scheduler.grow", "scheduler.dispatch")]
                    if work.count("scheduler.dispatch") > 1 and work[:3] != [
                        "scheduler.grow", "scheduler.dispatch", "scheduler.grow"
                    ]:
                        raise AssertionError("first media request did not overlap worker startup")
                if args.hls_interleave is not None and args.workers > 1:
                    work = [row for row in rows if row["operation"] in ("scheduler.grow", "scheduler.dispatch")]
                    if ([row["operation"] for row in work[:3]] != [
                            "scheduler.dispatch", "scheduler.dispatch", "scheduler.grow"
                    ] or [row["segment"] for row in work[:2]] != ["1", "2"]):
                        raise AssertionError("expected map and first media dispatches before worker startup")
                if base:
                    if args.response in ("whole", "untagged") and before > 0:
                        raise AssertionError("buffered response submitted packets before its fetch returned")
                    opens, ttfb = check_http_response(rows, kind, args.response)
                    if opens not in (0, 1) or ttfb < 0 or metrics[-3:-1] != (opens, ttfb):
                        raise AssertionError("incorrect first video request timing")
            if base:
                if calls["http.perform"] > args.workers and metrics[-1] >= calls["http.perform"]:
                    raise AssertionError("no loopback HTTP connections reused")
            else:
                blocks = [int(e["bytes"]) for e in rows if e["operation"] == "buffer.alloc"]
                payload = sum(int(e["bytes"]) for e in rows if e["operation"] == "download.segment")
                if not blocks or not payload <= sum(blocks) <= payload + 64 * len(blocks):
                    raise AssertionError("known lengths should only need the payload plus block headers")
            for key in ("download.segment", "io.copy", "ffmpeg.write", "Track 0:", "Track 1:", " 0 bytes outstanding",
                        "Self CPU ms", "Segment fetches:", "Trace allocation:", "Process: user",
                        "max submission gap", "DTS ", "transfer.attempt", "Dispatch to worker",
                        "Segment payload:", "Output I/O:", "After last download", "Within mux: output I/O",
                        "AVIO bytes by operation:", "AVIO bytes returned:",
                        "Source segment known for", "At payload peak", "Largest buffered segments",
                        "Mean block capacity during download:", "MiB including spares",
                        "By first media write:", "mux thread waiting for input",
                        "Segment body delivery by concurrent fetches:", " active for ",
                        "Input 0 fetches: mean", "After last dispatch:", "Scheduler peak pending media:",
                        "Storage including spares", "Response modes:", "First payload block", "publish to read"):
                if key not in summary:
                    raise AssertionError(f"missing profile data: {key}")
            broken = root / "truncated.csv"
            broken.write_text(text[:-12])
            run(sys.executable, "-B", Path(__file__).parents[1] / "tools/profile_report.py", broken, expect_success=False)
    labels = sample_labels(args)
    if args.runs and args.reference_workers != args.workers:
        print(f"{kind:9} parallel segments {args.reference_workers} -> {args.workers}")
    if args.startup and args.runs:
        print(f"{kind:9} from first segment request (n={args.runs})")
        for k, label in enumerate(labels):
            before, after = [median(row[k] for row in sample) for sample in samples]
            print(f"  {label:22} {before:9.3f} -> {after:9.3f}")
        if args.http:
            video_connections(labels, samples)
    elif args.runs:
        wall, cpu = (
            [median(row[k] for row in sample) for sample in samples] for k in (0, 1))
        print(f"{kind:9} wall {wall[0]:.3f} -> {wall[1]:.3f} ms  {wall[0] / wall[1]:.2f}x  "
              f"CPU {cpu[0]:.3f} -> {cpu[1]:.3f} ms  n={args.runs}", flush=True)
        for k, label in enumerate(labels[len(TIMING_METRICS):], len(TIMING_METRICS)):
            before, after = [median(row[k] for row in sample) for sample in samples]
            print(f"  {label:22} {before:9.3f} -> {after:9.3f}")
    if args.runs > 1:
        timings = ("manifest to packet ms", "first media write ms", "manifest to publish ms") if args.startup else TIMING_METRICS
        for label in timings:
            change, deviation, shorter = paired_timing(samples, labels.index(label))
            print(f"  Paired {label:22} {change:+9.3f}  MAD {deviation:8.3f}  shorter in {shorter}/{args.runs}")
    if args.runs and (args.candidate_mux_option or args.reference_mux_option):
        previous_size, current_size = [median(row[-1] for row in sample) for sample in samples]
        print(f"  Output bytes {previous_size:.0f} -> {current_size:.0f} ({current_size - previous_size:+.0f})")
    return samples


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", required=True, type=Path)
    parser.add_argument("--reference", type=Path, help="another manifest-memory build, default: full response mode")
    parser.add_argument("--reference-runtime", type=Path, help="FFmpeg shared library directory for --reference")
    parser.add_argument("--reference-ffmpeg", type=Path,
                        help="check generated fMP4 and TS to MKV timestamps against each version's stock CLI")
    parser.add_argument("--samples", type=Path, help="save raw paired measurements in a new CSV file")
    parser.add_argument("--http", action="store_true", help="use the curl CLI and a loopback origin")
    parser.add_argument("--https", action="store_true", help="serve the loopback benchmark over HTTPS (needs openssl)")
    parser.add_argument("--response", choices=["range", "whole", "untagged"],
                        help="HTTP media response mode for both builds (default: range)")
    parser.add_argument("--reference-response", choices=["range", "whole", "untagged"],
                        help="override HTTP media responses for the reference run")
    parser.add_argument("--pause-segment", nargs=2, metavar=("FILE", "MS"),
                        help="pause one HTTP segment after its first server chunk in each run")
    parser.add_argument("--fixtures", type=Path, help="reuse generated test files")
    parser.add_argument("--work-dir", type=Path)
    parser.add_argument("--runs", type=int, default=5, help="paired runs following one warm-up pair")
    parser.add_argument("--runner-timeout", type=int, default=60, metavar="SECONDS",
                        help="time limit for each downloader process, including warm-up (default 60)")
    parser.add_argument("--workers", type=int, default=4)
    parser.add_argument("--reference-workers", type=int,
                        help="compare another parallelism setting, reusing --cli if --reference is omitted")
    parser.add_argument("--seconds", type=int, default=60)
    parser.add_argument("--fps", type=int, choices=(15, 24, 25, 30, 48, 50, 60, 120),
                        help="generated video frame rate (default 30)")
    parser.add_argument("--segment-ms", type=int, default=2000,
                        help="generated segment length in milliseconds, aligned to whole frames")
    parser.add_argument("--audio-hz", type=int, metavar="HZ",
                        choices=(7350, 8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000, 64000, 88200, 96000),
                        help="generated AAC sample rate (default 48000)")
    parser.add_argument("--stereo-kbps", type=int, help="generate stereo AAC at this bitrate in kbit/s")
    parser.add_argument("--b-frames", type=int, help="maximum consecutive B-frames in generated video except AV1")
    parser.add_argument("--hls-interleave", type=int, metavar="N",
                        help="generate one HLS fMP4 input with video and audio, using FFmpeg frag_interleave=N")
    parser.add_argument("--size", default="640x360")
    parser.add_argument("--avc", action="store_true", help="use libx264 for both segment formats")
    optional = parser.add_mutually_exclusive_group()
    optional.add_argument("--hevc", dest="codec", action="store_const", const="hevc",
                          help="generate HEVC with B-frames using libx265")
    optional.add_argument("--av1", dest="codec", action="store_const", const="av1",
                          help="generate fMP4 using libsvtav1")
    parser.add_argument("--prefer-avc", action="store_true", help="use libx264 if the local FFmpeg provides it")
    parser.add_argument("--progress", action="store_true", help="enable progress callbacks on both runs")
    parser.add_argument("--startup", action="store_true", help="compare startup timings with two profiling builds")
    parser.add_argument("--profile", action="store_true", help="check the first trace for each workload")
    parser.add_argument("--manifest-delay-ms", type=int, default=0, help="HTTP delay for each playlist response")
    parser.add_argument("--source-MBps", dest="source_mbps", type=int, default=0,
                        help="shared source speed in decimal MB/s across all requests (0 = unlimited)")
    parser.add_argument("--request-ms", type=int, default=0, help="latency before each response in milliseconds")
    parser.add_argument("--connection-ms", type=int, default=0, help="HTTP delay once per new connection")
    parser.add_argument("--source-chunk-kib", type=int, help="source write size in KiB (default 16)")
    parser.add_argument("--delay-us", type=int, default=0, help="delay before each source chunk (default size 16 KiB)")
    parser.add_argument("--container", choices=["matroska", "mp4"], default="matroska")
    parser.add_argument("--reference-mux-option", metavar="NAME=VALUE",
                        help="set one FFmpeg output option on the reference build")
    parser.add_argument("--candidate-mux-option", metavar="NAME=VALUE",
                        help="set one FFmpeg output option only on the candidate build")
    parser.add_argument("--kinds", nargs="+", choices=["hls", "hls-fmp4", "dash"])
    parser.add_argument("--ffmpeg", default="ffmpeg")
    parser.add_argument("--ffprobe", default="ffprobe")
    args = parser.parse_args()
    args.http = args.http or args.https
    if args.codec and (args.avc or args.prefer_avc or args.fixtures):
        parser.error(f"--{args.codec} generates fixtures and cannot be combined with --avc, --prefer-avc or --fixtures")
    if not args.kinds:
        args.kinds = ["hls-fmp4", "dash"] if args.codec == "av1" else ["hls", "hls-fmp4", "dash"]
    if args.codec == "av1" and "hls" in args.kinds:
        parser.error("--av1 generates only fMP4, use --kinds hls-fmp4 dash")
    if args.b_frames is not None and (args.b_frames < 0 or args.fixtures or args.codec == "av1"):
        parser.error("--b-frames requires a nonnegative value and generated video other than AV1")
    if args.runner_timeout <= 0:
        parser.error("--runner-timeout must be a positive number of seconds")
    if args.fps is not None and args.fixtures:
        parser.error("--fps applies only when generating fixtures")
    if args.audio_hz is not None and args.fixtures:
        parser.error("--audio-hz applies only when generating fixtures")
    args.audio_hz = args.audio_hz or 48000
    args.fps = args.fps or 30
    if args.segment_ms <= 0 or args.segment_ms * args.fps % 1000 or (args.stereo_kbps is not None and args.stereo_kbps <= 0):
        parser.error(f"use a positive segment duration aligned to {args.fps} fps and a positive audio bitrate")
    if args.fixtures and (args.segment_ms != 2000 or args.stereo_kbps is not None):
        parser.error("segment duration and audio bitrate apply only when generating fixtures")
    if args.hls_interleave is not None and (args.fixtures or args.hls_interleave < 0 or args.kinds != ["hls-fmp4"]):
        parser.error("--hls-interleave requires --kinds hls-fmp4, a nonnegative value and generated media")
    if args.reference_workers is None:
        args.reference_workers = args.workers
    elif not args.reference:
        # Compare the same response mode when varying just the worker count.
        args.reference = args.cli
    if args.runs < 0 or min(args.workers, args.reference_workers) < 1 or args.delay_us < 0 or args.manifest_delay_ms < 0:
        parser.error("invalid run count, worker count or delay")
    if args.source_chunk_kib is not None and args.source_chunk_kib < 1:
        parser.error("--source-chunk-kib requires a positive size")
    args.source_chunk_kib = args.source_chunk_kib or 16
    if not args.http and (args.response or args.reference_response):
        parser.error("HTTP response modes require --http")
    args.response = args.response or "range"
    args.reference_response = args.reference_response or (args.response if args.reference else "whole")
    if args.reference_runtime and not args.reference:
        parser.error("--reference-runtime requires --reference")
    for option in (args.reference_mux_option, args.candidate_mux_option):
        if option is not None and (not args.reference or not re.fullmatch(r"[^=]+=.*", option)):
            parser.error("mux options require --reference and NAME=VALUE")
    if args.reference_ffmpeg and (not args.reference_runtime or args.container != "matroska"):
        parser.error("--reference-ffmpeg requires --reference-runtime and Matroska output")
    pause = None
    if args.pause_segment:
        filename, delay = args.pause_segment
        if not args.http or not re.fullmatch(r"[a-zA-Z0-9_][a-zA-Z0-9_.-]*\.(ts|m4s)", filename):
            parser.error("--pause-segment requires HTTP and a local .ts or .m4s filename")
        try:
            milliseconds = int(delay)
        except ValueError:
            parser.error("--pause-segment needs an integer delay in milliseconds")
        if not 0 < milliseconds < args.runner_timeout * 1000:
            parser.error("pause in milliseconds must be positive and shorter than --runner-timeout")
        pause = SegmentPause(filename, milliseconds)
    network = (args.source_mbps, args.request_ms, args.connection_ms, args.manifest_delay_ms)
    if min(network) < 0:
        parser.error("source speed and latency options must be nonnegative")
    if not args.http and (args.connection_ms or args.manifest_delay_ms):
        parser.error("--connection-ms and --manifest-delay-ms require --http")
    if not args.http and max(args.source_mbps, args.request_ms, args.source_chunk_kib) > 4294967295:
        parser.error("memory source settings must fit in an unsigned 32-bit integer")
    with tempfile.TemporaryDirectory(dir=args.work_dir) as directory:
        root = Path(directory)
        source = args.fixtures or root / "source"
        if args.fixtures is None:
            source.mkdir()
            if args.prefer_avc:
                args.avc = "libx264" in run(args.ffmpeg, "-hide_banner", "-encoders").split()
            encoder = args.ffmpeg
            if args.codec:
                variable = f"FMD_TEST_{args.codec.upper()}_ENCODER"
                encoder = os.environ.get(variable, args.ffmpeg)
                required = "libx265" if args.codec == "hevc" else "libsvtav1"
                if required not in run(encoder, "-hide_banner", "-encoders").split():
                    print(f"{args.codec} fixtures need FFmpeg with {required} ({variable})", file=sys.stderr)
                    sys.exit(77)
            generate(encoder, source, args.seconds, args.size, args.avc, args.segment_ms, args.stereo_kbps,
                     args.hls_interleave, codec=args.codec, transport_stream="hls" in args.kinds, b_frames=args.b_frames,
                     fps=args.fps, audio_hz=args.audio_hz)
        if pause:
            target = source / pause.filename
            if not target.is_file() or target.stat().st_size <= args.source_chunk_kib * 1024:
                parser.error("--pause-segment needs an existing segment larger than one server chunk")
            if any(target not in files_for(source, kind) for kind in args.kinds):
                parser.error("--pause-segment must be available for every selected manifest kind")
        stock_ts = stock_mp4 = None
        if args.reference_ffmpeg:
            if "hls" in args.kinds:
                stock_ts = stock_remuxes(args, root, source, transport_stream=True)
            if any(kind != "hls" for kind in args.kinds):
                stock_mp4 = stock_remuxes(args, root, source)
        activity = SourceActivity() if args.http and args.source_mbps else None
        tls = loopback_tls(root) if args.https else None
        server = serve(source, args.delay_us, args.manifest_delay_ms, args.source_mbps, args.request_ms,
                       args.connection_ms, args.source_chunk_kib, activity=activity, tls=tls, pause=pause)
        with (server if args.http else nullcontext()) as base, \
                (args.samples.open("x", newline="") if args.samples else nullcontext()) as stream:
            if stream:
                writer = csv.writer(stream)
                labels = sample_labels(args)
                writer.writerow(("kind", "container", "workers", "progress", "segment ms", "stereo kbps", "hls interleave", "b-frames",
                                 "fps", "audio Hz", "source MB/s", "request ms", "connection ms",
                                 "manifest delay ms", "chunk KiB", "chunk us", "paused file", "pause ms",
                                 "pair", "build", "order", "response", "mux option",
                                 "transport", *labels, "output bytes"))
            for kind in args.kinds:
                samples = benchmark(args, root, source, kind, base, stock_ts if kind == "hls" else stock_mp4,
                                    activity, pause)
                if stream:
                    for pair, values in enumerate(zip(*samples), 1):
                        for index, (label, metrics) in enumerate(zip(("reference", "candidate"), values)):
                            writer.writerow((kind, args.container, args.workers if index else args.reference_workers,
                                             int(args.progress), None if args.fixtures else args.segment_ms,
                                             args.stereo_kbps, args.hls_interleave, args.b_frames,
                                             None if args.fixtures else args.fps, None if args.fixtures else args.audio_hz,
                                             *network, args.source_chunk_kib, args.delay_us,
                                             pause.filename if pause else "", pause.milliseconds if pause else 0,
                                             pair, label, run_order(pair).index(index) + 1,
                                             args.response if label == "candidate" else args.reference_response,
                                             args.candidate_mux_option if label == "candidate" else args.reference_mux_option,
                                             "https" if args.https else "http" if args.http else "memory", *metrics))


if __name__ == "__main__":
    main()
