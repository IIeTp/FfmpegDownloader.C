"""Verify generated, unencrypted DASH over localhost against an FFmpeg remux."""

import argparse
import csv
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import re
import struct
import tempfile
import threading

from hls_smoke import expect_status, packet_hashes
from mux_smoke import packets as stream_packets
from smoke import compare_remux, run


def boxes(data):
    offset = 0
    while offset < len(data):
        size, kind = struct.unpack_from(">I4s", data, offset)
        if size < 8 or offset + size > len(data):
            raise AssertionError("Unexpected box size in generated MP4 fixture")
        yield kind, offset, offset + size
        offset += size


def children(data, start, end):
    payload = start + 8
    return ((kind, payload + left, payload + right) for kind, left, right in boxes(memoryview(data)[payload:end]))


def video_timescale(data):
    (_, moov, moov_end), = [box for box in boxes(data) if box[0] == b"moov"]
    (_, trak, trak_end), = [box for box in children(data, moov, moov_end) if box[0] == b"trak"]
    (_, mdia, mdia_end), = [box for box in children(data, trak, trak_end) if box[0] == b"mdia"]
    (_, mdhd, _), = [box for box in children(data, mdia, mdia_end) if box[0] == b"mdhd"]
    width = 8 if data[mdhd + 8] == 1 else 4
    return struct.unpack_from(">I", data, mdhd + 12 + width * 2)[0]


def shift_decode_time(fragment, ticks):
    data = bytearray(fragment)
    for kind, start, end in boxes(fragment):
        if kind != b"moof":
            continue
        for kind, start, end in children(fragment, start, end):
            if kind != b"traf":
                continue
            (_, tfdt, _), = [box for box in children(fragment, start, end) if box[0] == b"tfdt"]
            field = ">Q" if data[tfdt + 8] == 1 else ">I"
            origin = struct.unpack_from(field, data, tfdt + 12)[0]
            struct.pack_into(field, data, tfdt + 12, origin + ticks)
    return bytes(data)


def make_sources(ffmpeg, folder):
    video = folder / "video.mp4"
    audio = folder / "audio.m4a"
    run(
        ffmpeg, "-v", "error", "-nostdin",
        "-f", "lavfi", "-i", "testsrc2=size=64x48:rate=25", "-t", "0.48",
        "-c:v", "mpeg4", "-g", "4", "-bf", "0", "-threads:v", "1",
        "-movflags", "+empty_moov+frag_keyframe+default_base_moof+global_sidx", video,
    )
    run(
        ffmpeg, "-v", "error", "-nostdin",
        "-f", "lavfi", "-i", "sine=frequency=600:sample_rate=48000", "-t", "0.48",
        "-c:a", "aac", "-frag_duration", "160000",
        "-movflags", "+empty_moov+default_base_moof+global_sidx", audio,
    )
    reference = folder / "reference.mkv"
    run(
        ffmpeg, "-v", "error", "-nostdin", "-i", video, "-i", audio,
        "-map", "0:v:0", "-map", "1:a:0", "-c", "copy", reference,
    )
    return video.read_bytes(), audio.read_bytes(), reference


def make_routes(video, audio):
    (_, index_start, index_end), = [box for box in boxes(video) if box[0] == b"sidx"]
    video_fragments = [start for kind, start, _ in boxes(video) if kind == b"moof"]
    if len(video_fragments) != 3 or index_end != video_fragments[0]:
        raise AssertionError("Unexpected video fragments in generated fixture")

    audio_boundaries = [start for kind, start, _ in boxes(audio) if kind == b"moof"]
    (_, audio_index, audio_end), = [box for box in boxes(audio) if box[0] == b"sidx"]
    audio_boundaries.append(len(audio))
    audio_rows = "".join(
        f'<SegmentURL mediaRange="{start}-{end - 1}"/>'
        for start, end in zip(audio_boundaries, audio_boundaries[1:])
    )
    static = f"""<MPD xmlns="urn:mpeg:dash:schema:mpd:2011" type="static"
                     mediaPresentationDuration="PT0.48S">
      <BaseURL>content/</BaseURL>
      <Period>
        <AdaptationSet mimeType="video/mp4">
          <BaseURL>v/</BaseURL>
          <Representation id="templated" bandwidth="10000">
            <SegmentTemplate timescale="25" startNumber="7" initialization="$RepresentationID$-init.mp4"
                             media="$Number%03d$-$Time$.m4s">
              <SegmentTimeline><S t="0" d="4" r="-1"/></SegmentTimeline>
            </SegmentTemplate>
          </Representation>
          <Representation id="numbered" bandwidth="10000">
            <SegmentTemplate timescale="25" duration="4" startNumber="7"
                             initialization="templated-init.mp4" media="$Number%03d$.m4s"/>
          </Representation>
          <Representation id="indexed" bandwidth="10000">
            <BaseURL>indexed.mp4</BaseURL>
            <SegmentBase indexRange="{index_start}-{index_end - 1}">
              <Initialization range="0-{index_start - 1}"/>
            </SegmentBase>
          </Representation>
          <Representation id="open" bandwidth="10000">
            <BaseURL>indexed.mp4</BaseURL>
            <SegmentBase><Initialization range="0-{index_start - 1}"/></SegmentBase>
          </Representation>
        </AdaptationSet>
        <AdaptationSet mimeType="audio/mp4">
          <Representation id="audio-index" bandwidth="64000">
            <BaseURL>index-a.m4a</BaseURL>
            <SegmentBase indexRange="{audio_index}-{audio_end - 1}">
              <Initialization range="0-{audio_index - 1}"/>
            </SegmentBase>
          </Representation>
          <Representation id="ranged" bandwidth="64000">
            <BaseURL>a.m4a</BaseURL>
            <SegmentList>
              <Initialization range="0-{audio_boundaries[0] - 1}"/>
              {audio_rows}
            </SegmentList>
          </Representation>
          <Representation id="alternate" bandwidth="64000">
            <BaseURL>b.m4a</BaseURL>
            <SegmentList>
              <Initialization range="0-{audio_boundaries[0] - 1}"/>
              {audio_rows}
            </SegmentList>
          </Representation>
        </AdaptationSet>
        <AdaptationSet mimeType="text/vtt">
          <Representation id="caption-one" bandwidth="256"><BaseURL>one.vtt</BaseURL></Representation>
          <Representation id="caption-two" bandwidth="256"><BaseURL>two.vtt</BaseURL></Representation>
        </AdaptationSet>
        <AdaptationSet mimeType="application/x-subrip" contentType="text">
          <Representation id="caption-srt" bandwidth="256"><BaseURL>raw.srt</BaseURL></Representation>
        </AdaptationSet>
      </Period>
    </MPD>"""
    routes = {
        "/asset/static.mpd": static.encode(),
        "/redirect.mpd": "/asset/offset.mpd",
        "/asset/offset.mpd": static.replace('<SegmentTemplate timescale="25" startNumber="7"',
                                            '<SegmentTemplate timescale="25" startNumber="7" presentationTimeOffset="25"'
                                            ).replace('<S t="0" d="4" r="-1"/>', '<S t="25" d="4" r="-1"/>').encode(),
        "/asset/live.mpd": static.replace('type="static"', 'type="dynamic"').encode(),
        "/asset/protected.mpd": static.replace(
            '<Representation id="templated" bandwidth="10000">',
            '<Representation id="templated" bandwidth="10000">'
            '<ContentProtection schemeIdUri="urn:mpeg:dash:mp4protection:2011" value="cenc"/>',
        ).encode(),
        "/asset/content/v/templated-init.mp4": video[:index_start],
        "/asset/content/v/indexed.mp4": video,
        "/asset/content/a.m4a": audio,
        "/asset/content/index-a.m4a": audio,
        "/asset/content/b.m4a": audio,
        "/asset/content/one.vtt": b"WEBVTT\n\n00:00:00.050 --> 00:00:00.350\nFirst caption\n",
        "/asset/content/two.vtt": b"WEBVTT\n\n00:00:00.080 --> 00:00:00.380\nSecond caption\n",
        "/asset/content/raw.srt": b"1\n00:00:00,080 --> 00:00:00,380\nRaw SubRip caption\n",
    }
    first_period = static[static.index("<Period>") + len("<Period>"):static.index("</Period>")]
    second_period = first_period.replace('<SegmentTemplate timescale="25" startNumber="7"',
                                         '<SegmentTemplate timescale="50" startNumber="7"'
                                         ).replace('<S t="0" d="4" r="-1"/>', '<S t="0" d="8" r="-1"/>')
    routes["/asset/periods.mpd"] = static.replace('mediaPresentationDuration="PT0.48S"', 'mediaPresentationDuration="PT0.96S"').replace(
        "<Period>", '<Period start="PT0S" duration="PT0.48S">').replace(
        "</Period>", '</Period><Period start="PT0.48S" duration="PT0.48S">' + second_period + '</Period>').encode()
    offset_ticks = video_timescale(video)
    for ordinal, (start, end) in enumerate(zip(video_fragments, video_fragments[1:] + [len(video)])):
        fragment = video[start:end]
        routes[f"/asset/content/v/{7 + ordinal:03d}-{4 * ordinal}.m4s"] = fragment
        routes[f"/asset/content/v/{7 + ordinal:03d}-{8 * ordinal}.m4s"] = fragment
        # MPD time/PTO and the underlying fMP4 decode clock all declare the same 1s origin.
        routes[f"/asset/content/v/{7 + ordinal:03d}-{25 + 4 * ordinal}.m4s"] = shift_decode_time(fragment, offset_ticks)
        routes[f"/asset/content/v/{7 + ordinal:03d}.m4s"] = fragment
    return routes


def check_dash(options, folder):
    video, audio, reference = make_sources(options.ffmpeg, folder)
    routes = make_routes(video, audio)
    run(options.ffmpeg, "-v", "error", "-nostdin", "-f", "lavfi", "-i", "testsrc2=size=320x180:rate=25",
        "-t", "2", "-c:v", "mpeg2video", "-g", "25", "-bf", "0", "-sc_threshold", "1000000000",
        "-f", "hls", "-hls_time", "1", folder / "transport.m3u8")
    for i in range(2):
        routes[f"/asset/transport{i}.ts"] = (folder / f"transport{i}.ts").read_bytes()
    routes["/asset/transport.mpd"] = b"""<MPD xmlns="urn:mpeg:dash:schema:mpd:2011" type="static"
        mediaPresentationDuration="PT2S"><Period><AdaptationSet mimeType="video/mp2t">
        <Representation id="ts" bandwidth="1000000"><SegmentList timescale="1" duration="1">
        <SegmentURL media="transport0.ts"/><SegmentURL media="transport1.ts"/>
        </SegmentList></Representation></AdaptationSet></Period></MPD>"""
    routes["/asset/auto-ts.mpd"] = routes["/asset/transport.mpd"].replace(
        b'mimeType="video/mp2t"', b'contentType="video"')
    ts_ranges = []
    ranged_paths = {"/asset/content/v/indexed.mp4", "/asset/content/a.m4a", "/asset/content/b.m4a"}
    ranged_paths.add("/asset/content/index-a.m4a")
    index_gate = None
    index_requests = []
    corrupt_index = None
    release_index = threading.Event()
    peer_timed_out = threading.Event()
    requested_media = []
    video_ranges = []
    routes["/asset/probe.mpd"] = routes["/asset/static.mpd"].replace(
        b'mimeType="video/mp4"', b'contentType="video"')
    routes["/asset/parameter.mpd"] = routes["/asset/static.mpd"].replace(
        b'mimeType="video/mp4"', b'mimeType="Video/MP4 ; codecs=&quot;mp4v.20.9&quot;"')
    routes["/asset/other.mpd"] = routes["/asset/static.mpd"].replace(
        b'mimeType="video/mp4"', b'mimeType="video/mp4-other"')

    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):
            body = routes.get(self.path)
            if body is None:
                self.send_error(404)
                return
            if isinstance(body, str):
                self.send_response(302)
                self.send_header("Location", body)
                self.send_header("Content-Length", "0")
                self.end_headers()
                return
            range_header = self.headers.get("Range")
            if self.path.endswith(".m4s"):
                video_ranges.append(range_header)
            if self.path.endswith(".ts"):
                ts_ranges.append(range_header)
            elif range_header == "bytes=0-":
                range_header = None  # Other fixtures ignore optional whole-resource probes.
            if not self.path.endswith(".mpd"):
                requested_media.append(self.path)
            if range_header is None:
                if self.path in ranged_paths:
                    self.send_error(416)
                    return
                self.send_response(200)
            else:
                match = re.fullmatch(r"bytes=(\d+)-(\d*)", range_header)
                if match is None:
                    self.send_error(416)
                    return
                first = int(match[1])
                last = int(match[2]) if match[2] else len(body) - 1
                if not 0 <= first <= last < len(body):
                    self.send_error(416)
                    return
                self.send_response(206)
                self.send_header("Content-Range", f"bytes {first}-{last}/{len(body)}")
                if self.path.endswith(".ts"):
                    self.send_header("ETag", '"transport"')
                body = body[first:last + 1]
                if body[4:8] == b"sidx":
                    index_requests.append(self.path)
                    stall = corrupt_index == "/asset/content/v/indexed.mp4" and self.path.endswith("index-a.m4a")
                    if index_gate is not None:
                        index_gate.wait(timeout=5)
                    if stall:
                        # The caller must stop and join this worker when the video index fails.
                        if not release_index.wait(8):
                            peer_timed_out.set()
                        return
                    if corrupt_index == self.path:
                        body = bytes(len(body))
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, format, *args):
            pass

    env = os.environ | {"NO_PROXY": "127.0.0.1", "no_proxy": "127.0.0.1"}
    with ThreadingHTTPServer(("127.0.0.1", 0), Handler) as server:
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        try:
            base_url = f"http://127.0.0.1:{server.server_port}/asset"
            for name, expected in (("auto-ts", None), ("transport", "bytes=0-")):
                ts_ranges.clear()
                run(options.cli, folder / f"{name}.mkv", "--dash", f"{base_url}/{name}.mpd",
                    "--video-only", "--video-id", "ts", "--parallel", "20", env=env)
                if ts_ranges != [expected, expected]:
                    raise AssertionError(f"Unexpected DASH TS ranges for {name}: {ts_ranges}")
            original_ts = stream_packets(options.ffprobe, folder / "auto-ts.mkv")
            if len(original_ts) != 50 or stream_packets(options.ffprobe, folder / "transport.mkv") != original_ts:
                raise AssertionError("DASH TS probe changed packets or timing")
            for video_id in ("templated", "numbered", "indexed", "open"):
                output = folder / f"{video_id}.mkv"
                run(
                    options.cli, output, "--dash", f"{base_url}/static.mpd",
                    "--video-id", video_id, "--audio-id", "ranged", env=env,
                )
                compare_remux(options.ffprobe, output, reference)
            pair = ("--dash", f"{base_url}/static.mpd", "--video-id", "indexed", "--audio-id", "audio-index")
            indexes = ["/asset/content/v/indexed.mp4", "/asset/content/index-a.m4a"]
            for workers in (1, 20):
                index_requests.clear()
                index_gate = threading.Barrier(2) if workers > 1 else None
                output = folder / f"indexed-{workers}.mkv"
                run(options.cli, output, *pair, "--parallel", str(workers), env=env)
                if sorted(index_requests) != sorted(indexes) or (workers == 1 and index_requests != indexes):
                    raise AssertionError(f"Unexpected DASH index requests: {index_requests}")
                compare_remux(options.ffprobe, output, reference)
            for corrupt_index in indexes:
                output = folder / "invalid-index.mkv"
                try:
                    expect_status(7, options.cli, output, *pair, "--parallel", "20", env=env)
                finally:
                    release_index.set()
                if output.exists() or peer_timed_out.is_set():
                    raise AssertionError("Invalid DASH index published a file or failed to stop a stalled peer")
            index_gate = corrupt_index = None
            if not video_ranges or any(header != "bytes=0-" for header in video_ranges):
                raise AssertionError(f"Expected whole-resource MP4 probes: {video_ranges}")
            for name, expected in (("probe", None), ("other", None), ("parameter", "bytes=0-")):
                video_ranges.clear()
                output = folder / f"{name}.mkv"
                run(options.cli, output, "--dash", f"{base_url}/{name}.mpd",
                    "--video-id", "templated", "--audio-id", "ranged", env=env)
                compare_remux(options.ffprobe, output, reference)
                if video_ranges != [expected] * 3:
                    raise AssertionError(f"Unexpected MP4 range mode for {name}: {video_ranges}")
            custom_output = folder / "custom-timescale.mp4"
            run(options.cli, custom_output, "--dash", f"{base_url}/static.mpd", "--video-only",
                "--video-id", "templated", "--container", "mp4",
                "--mux-option", "video_track_timescale=25000", env=env)
            time_base = run(options.ffprobe, "-v", "error", "-select_streams", "v:0",
                            "-show_entries", "stream=time_base", "-of", "csv=p=0", custom_output).strip()
            if time_base != "1/25000":
                raise AssertionError(f"DASH muxer option did not set the MP4 time base: {time_base}")
            if packet_hashes(options.ffprobe, custom_output, "v:0") != packet_hashes(options.ffprobe, reference, "v:0"):
                raise AssertionError("DASH muxer option changed video packet content")
            multitrack = folder / "multitrack.mkv"
            run(options.cli, multitrack, "--dash", f"{base_url}/static.mpd", "--video-id", "templated",
                "--audio-id", "ranged", "--audio-id", "alternate", "--subtitle-id", "caption-one",
                "--subtitle-id", "caption-two", env=env)
            expected_audio = packet_hashes(options.ffprobe, reference, "a:0")
            for stream in ("a:0", "a:1"):
                if packet_hashes(options.ffprobe, multitrack, stream) != expected_audio:
                    raise AssertionError(f"DASH explicit selection changed {stream} packet content")
            subtitles = [packet_hashes(options.ffprobe, multitrack, stream) for stream in ("s:0", "s:1")]
            if any(len(packets) != 1 for packets in subtitles) or subtitles[0] == subtitles[1]:
                raise AssertionError("DASH WebVTT selections did not produce two distinct subtitle tracks")
            raw_subtitles = folder / "dash-srt.mkv"
            run(options.cli, raw_subtitles, "--dash", f"{base_url}/static.mpd", "--video-only",
                "--video-id", "templated", "--subtitle-id", "caption-srt", env=env)
            codec = run(options.ffprobe, "-v", "error", "-select_streams", "s:0",
                        "-show_entries", "stream=codec_name", "-of", "csv=p=0", raw_subtitles).strip()
            if codec != "subrip" or len(packet_hashes(options.ffprobe, raw_subtitles, "s:0")) != 1:
                raise AssertionError("DASH did not write the raw SubRip representation")
            offset = folder / "offset.mkv"
            run(options.cli, offset, "--dash", base_url.removesuffix("/asset") + "/redirect.mpd",
                "--video-id", "templated", "--audio-id", "ranged", env=env)
            compare_remux(options.ffprobe, offset, reference)

            periods = folder / "periods.mkv"
            trace = folder / "periods.csv"
            run(options.cli, periods, "--dash", f"{base_url}/periods.mpd", "--video-only", "--video-id", "templated",
                env=dict(env, FMD_PROFILE=str(trace), FMD_PROFILE_PACKETS="1") if options.profile else env)
            if options.profile:
                # Each demuxer starts at byte zero. The same initialization bytes
                # and fragments appear twice, but the plan ordinals keep advancing.
                with trace.open(newline="") as stream:
                    events = list(csv.DictReader(stream))
                writes = [e for e in events if e["operation"] == "ffmpeg.write"]
                expected = [n for n in (2, 3, 4, 6, 7, 8) for _ in range(4)]
                positions = [int(e["demux_position"]) for e in writes]
                if [int(e["segment"]) for e in writes] != expected or positions[:12] != positions[12:]:
                    raise AssertionError("incorrect packet source across DASH periods")

                def blocks(operation):
                    return sorted((e["input"], int(e["segment"]), int(e["bytes"]))
                                  for e in events if e["operation"] == operation)

                allocated = blocks("buffer.alloc")
                if allocated != blocks("buffer.free") or {s for _, s, _ in allocated} != {1, 2, 3, 4, 6, 7, 8}:
                    raise AssertionError("shared initialization must retain the first request as its buffer owner")

            def packets(path):
                return json.loads(run(options.ffprobe, "-v", "error", "-select_streams", "v:0",
                                      "-show_packets", "-show_entries", "packet=pts,data_hash",
                                      "-show_data_hash", "sha256", "-of", "json", path))["packets"]

            original = packets(reference)
            joined = packets(periods)
            if [packet["data_hash"] for packet in joined] != [packet["data_hash"] for packet in original] * 2:
                raise AssertionError("DASH Periods changed the selected video packet payload sequence")
            if joined[len(original)]["pts"] <= joined[len(original) - 1]["pts"]:
                raise AssertionError("DASH Periods reset the output packet timeline")

            media_count = len(requested_media)
            wrong_case = folder / "wrong-case.mkv"
            expect_status(7, options.cli, wrong_case, "--dash", f"{base_url}/parameter.mpd",
                          "--video-only", "--video-id", "Templated", env=env)
            if wrong_case.exists() or len(requested_media) != media_count:
                raise AssertionError("MIME normalization changed case-sensitive DASH representation IDs")
            for manifest in ("live", "protected"):
                output = folder / f"{manifest}.mkv"
                expect_status(8, options.cli, output, "--dash", f"{base_url}/{manifest}.mpd", env=env)
                if output.exists() or len(requested_media) != media_count:
                    raise AssertionError(f"Unsupported {manifest} manifest reached media download or output")
        finally:
            server.shutdown()
            thread.join()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True, help="Path to ffmpeg-downloader")
    parser.add_argument("--profile", action="store_true")
    parser.add_argument("--ffmpeg", default="ffmpeg")
    parser.add_argument("--ffprobe", default="ffprobe")
    options = parser.parse_args()
    options.cli = options.cli.resolve()
    artifacts = Path(__file__).resolve().parents[1] / "_artifacts"
    artifacts.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="dash-smoke-", dir=artifacts) as folder:
        check_dash(options, Path(folder))
    print("C downloader DASH smoke test passed")


if __name__ == "__main__":
    main()
