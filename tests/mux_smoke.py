"""Verify independent demux opening and absolute fMP4 byte ranges on localhost."""

import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import tempfile
import threading
import time
from zlib import crc32

from smoke import compare_remux, run


def boxes(data, start=0, end=None):
    end = len(data) if end is None else end
    while start < end:
        size, kind = struct.unpack_from(">I4s", data, start)
        if not 8 <= size <= end - start:
            raise AssertionError(f"Invalid fixture box at {start}")
        yield kind, start, start + size
        start += size


def ebml_elements(data, start, end):
    while start < end:
        width = 9 - data[start].bit_length()
        identifier = int.from_bytes(data[start:start + width], "big")
        length_field = start + width
        width = 9 - data[length_field].bit_length()
        payload = length_field + width
        size = int.from_bytes(data[length_field:payload], "big") ^ (1 << (7 * width))
        following = end if size == (1 << (7 * width)) - 1 else payload + size
        if not payload <= following <= end:
            raise AssertionError(f"Invalid EBML element at {start}")
        yield identifier, payload, following
        start = following


def matroska_children(data):
    (_, segment, end), = [item for item in ebml_elements(data, 0, len(data)) if item[0] == 0x18538067]
    return list(ebml_elements(data, segment, end))


def ebml_child_elements(data, elements, identifier):
    (_, start, end), = [element for element in elements if element[0] == identifier]
    return list(ebml_elements(data, start, end))


def matroska_track_fields(data):
    tracks = ebml_child_elements(data, matroska_children(data), 0x1654AE6B)
    return {kind: data[start:end] for kind, start, end in ebml_child_elements(data, tracks, 0xAE)}


def matroska_cluster_times(data):
    times = []
    for kind, start, end in matroska_children(data):
        if kind == 0x1F43B675:
            (_, time_start, time_end), = [item for item in ebml_elements(data, start, end) if item[0] == 0xE7]
            times.append(int.from_bytes(data[time_start:time_end], "big"))
    return times


def check_matroska_crc(data, enabled):
    for kind, start, end in matroska_children(data):
        if kind not in (0x1549A966, 0x1654AE6B, 0x1F43B675):
            continue
        first, crc_start, crc_end = next(ebml_elements(data, start, end))
        if (first == 0xBF) != enabled:
            raise AssertionError(f"write_crc32 did not control the CRC for Matroska element {kind:#x}")
        if enabled and data[crc_start:crc_end] != struct.pack("<I", crc32(data[crc_end:end])):
            raise AssertionError(f"Invalid CRC for Matroska element {kind:#x}")


def base_offset_fields(data, moofs):
    fields = []
    for start, end in moofs:
        for kind, traf_start, traf_end in boxes(data, start + 8, end):
            if kind != b"traf":
                continue
            for name, pos, _ in boxes(data, traf_start + 8, traf_end):
                if name == b"tfhd" and struct.unpack_from(">I", data, pos + 8)[0] & 1:
                    fields.append(pos + 16)
    if len(fields) != len(moofs):
        raise AssertionError("Expected one absolute tfhd offset per generated fragment")
    return fields


def insert_free_box(data, at, size, fields):
    for field in fields:
        old = struct.unpack_from(">Q", data, field)[0]
        struct.pack_into(">Q", data, field, old + size)
    return data[:at] + struct.pack(">I4s", size, b"free") + bytes(size - 8) + data[at:]


def offset_fixture(ffmpeg, folder):
    raw = folder / "base.mp4"
    run(
        ffmpeg, "-v", "error", "-nostdin",
        "-f", "lavfi", "-i", "testsrc2=size=128x72:rate=25", "-t", "1.2",
        "-c:v", "mpeg4", "-g", "5", "-bf", "0", "-threads:v", "1",
        "-movflags", "+empty_moov+frag_keyframe", raw,
    )
    data = bytearray(raw.read_bytes())
    whole = list(boxes(data))
    moofs = [(start, end) for kind, start, end in whole if kind == b"moof"]
    first = moofs[0][0]
    media_end = next((start for kind, start, _ in whole if kind == b"mfra"), len(data))
    skipped = 1024 * 1024
    offset_fields = base_offset_fields(data, moofs)
    # Split the first eight-byte offset across the downloader's 64 KiB blocks.
    prefix_size = 65536 - (offset_fields[0] - first) - 4
    padding = skipped + prefix_size
    for field in offset_fields:
        old = struct.unpack_from(">Q", data, field)[0]
        struct.pack_into(">Q", data, field, old + padding)
    free_boxes = b"".join(struct.pack(">I4s", size, b"free") + bytes(size - 8) for size in (skipped, prefix_size))
    origin = data[:first] + free_boxes + data[first:media_end]
    origin_path = folder / "origin.mp4"
    origin_path.write_bytes(origin)
    starts = [start + padding for start, _ in moofs] + [media_end + padding]
    starts[0] -= prefix_size
    media = "".join(
        f"#EXTINF:0.2,\n#EXT-X-BYTERANGE:{end - start}@{start}\norigin.mp4\n"
        for start, end in zip(starts, starts[1:])
    )
    playlist_header = (
        "#EXTM3U\n#EXT-X-VERSION:7\n#EXT-X-TARGETDURATION:1\n"
        f'#EXT-X-MAP:URI="origin.mp4",BYTERANGE="{first}@0"\n'
    )
    playlist = playlist_header + media + "#EXT-X-ENDLIST\n"
    epochs = playlist_header + media + "#EXT-X-DISCONTINUITY\n" + media + "#EXT-X-ENDLIST\n"
    return origin_path, origin, playlist.encode(), epochs.encode()


def packets(ffprobe, path, stream="v:0"):
    report = json.loads(run(
        ffprobe, "-v", "error", "-select_streams", stream, "-show_packets",
        "-show_entries", "packet=pts,dts,duration,data_hash", "-show_data_hash", "sha256", "-of", "json", path,
    ))
    return report["packets"]


def subtitle_codec(ffprobe, path):
    return run(
        ffprobe, "-v", "error", "-select_streams", "s:0",
        "-show_entries", "stream=codec_name", "-of", "csv=p=0", path,
    ).strip()


def early_fixture(ffmpeg, folder):
    source = folder / "early.mp4"
    run(
        ffmpeg, "-v", "error", "-nostdin",
        "-f", "lavfi", "-i", "testsrc2=size=128x72:rate=25", "-t", "12",
        "-c:v", "mpeg4", "-g", "25", "-bf", "0", "-threads:v", "1",
        "-movflags", "+empty_moov+frag_keyframe", source,
    )
    data = bytearray(source.read_bytes())
    moofs = [(start, end) for kind, start, end in boxes(data) if kind == b"moof"]
    first, *fragments = [start for start, _ in moofs]
    prefix_size = fragments[-1] - first
    skipped = 1024 * 1024
    fields = base_offset_fields(data, moofs)
    shifted = insert_free_box(bytearray(data), first, skipped, fields)
    routes = {}
    for name, body, start in (("early", data, first), ("shifted", shifted, first + skipped)):
        routes[f"/{name}.mp4"] = body
        routes[f"/{name}.m3u8"] = (
            "#EXTM3U\n#EXT-X-VERSION:7\n#EXT-X-TARGETDURATION:12\n"
            f'#EXT-X-MAP:URI="{name}.mp4",BYTERANGE="{first}@0"\n'
            f"#EXTINF:12,\n#EXT-X-BYTERANGE:{len(data) - first}@{start}\n{name}.mp4\n#EXT-X-ENDLIST\n"
        ).encode()
    routes["/early.mpd"] = f"""<MPD xmlns="urn:mpeg:dash:schema:mpd:2011" type="static"
        mediaPresentationDuration="PT12S"><Period><AdaptationSet mimeType="video/mp4">
        <Representation id="video" bandwidth="200000"><BaseURL>early.mp4</BaseURL>
        <SegmentList timescale="1" duration="12"><Initialization range="0-{first - 1}"/>
        <SegmentURL mediaRange="{first}-{len(data) - 1}"/></SegmentList></Representation>
        </AdaptationSet></Period></MPD>""".encode()
    reference = folder / "early-reference.mkv"
    run(ffmpeg, "-v", "error", "-nostdin", "-i", source, "-c", "copy", reference)
    return routes, prefix_size, reference


def raw_rgb_fixture(ffmpeg, folder):
    source = folder / "raw-rgb.mov"
    run(ffmpeg, "-v", "error", "-nostdin", "-f", "lavfi", "-i", "testsrc=size=32x24:rate=5",
        "-frames:v", "2", "-c:v", "rawvideo", "-pix_fmt", "rgb24", "-threads:v", "1",
        "-movflags", "+empty_moov+frag_keyframe", source)
    data = bytearray(source.read_bytes())
    (_, moov, moov_end), = [box for box in boxes(data) if box[0] == b"moov"]
    (_, trak, trak_end), = [box for box in boxes(data, moov + 8, moov_end) if box[0] == b"trak"]
    (_, tkhd, _), = [box for box in boxes(data, trak + 8, trak_end) if box[0] == b"tkhd"]
    # MOV enables one video track automatically. Clear the track-header enabled bit to test MKV default inference.
    data[tkhd + 11] &= 0xFE
    source.write_bytes(data)
    return source


def wait_for_stage(folder, name, process, timeout, minimum=1):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline and process.poll() is None:
        for stage in folder.glob(name + ".part.*"):
            if stage.stat().st_size >= minimum:
                return
        time.sleep(0.01)
    raise AssertionError(f"Staged mux output did not reach {minimum} bytes before the held response")


def check_faststart_mp4(options, faststart, reference):
    data = faststart.read_bytes()
    (_, moov, moov_end), = [box for box in boxes(data) if box[0] == b"moov"]
    (_, mdat, _), = [box for box in boxes(data) if box[0] == b"mdat"]
    if moov_end > mdat:
        raise AssertionError("MP4 faststart did not place moov before mdat")
    (_, udta, udta_end), = [box for box in boxes(data, moov + 8, moov_end) if box[0] == b"udta"]
    (_, meta, meta_end), = [box for box in boxes(data, udta + 8, udta_end) if box[0] == b"meta"]
    metadata = {kind: start for kind, start, _ in boxes(data, meta + 12, meta_end)}
    handler = metadata.get(b"hdlr")
    if b"keys" not in metadata or handler is None or data[handler + 16:handler + 20] != b"mdta":
        raise AssertionError("MP4 did not write the requested mdta metadata")
    timescale = run(options.ffprobe, "-v", "error", "-select_streams", "v:0",
                    "-show_entries", "stream=time_base", "-of", "csv=p=0", faststart).strip()
    if timescale != "1/25000":
        raise AssertionError(f"Second muxer option did not set the MP4 time base: {timescale}")
    if packets(options.ffprobe, faststart) != packets(options.ffprobe, reference):
        raise AssertionError("MP4 faststart changed the video packets")


def check_manifest_mux_defaults(options, normal, folder, source, env):
    explicit_mkv = folder / "explicit-defaults.mkv"
    mkv_options = (
        "reserve_index_space=0", "cues_to_front=0", "cluster_size_limit=-1", "cluster_time_limit=-1",
        "write_crc32=1", "default_mode=passthrough", "live=0", "dash=0", "dash_track_number=1",
        "allow_raw_vfw=0", "flipped_raw_rgb=0",
    )
    run(options.cli, explicit_mkv, *source, "--container", "matroska",
        *(arg for option in mkv_options for arg in ("--mux-option", option)), env=env)
    if matroska_children(normal.read_bytes()) != matroska_children(explicit_mkv.read_bytes()):
        raise AssertionError("Omitted Matroska options differ from the C# defaults")
    if packets(options.ffprobe, normal) != packets(options.ffprobe, explicit_mkv):
        raise AssertionError("Explicit Matroska defaults changed the packets")

    plain_mp4 = folder / "default-options.mp4"
    explicit_mp4 = folder / "explicit-defaults.mp4"
    run(options.cli, plain_mp4, *source, "--container", "mp4", env=env)
    run(options.cli, explicit_mp4, *source, "--container", "mp4",
        "--mux-option", "faststart=0", "--mux-option", "use_metadata_tags=0", "--mux-option", "write_tmcd=auto", env=env)
    layout = list(boxes(plain_mp4.read_bytes()))
    if layout != list(boxes(explicit_mp4.read_bytes())):
        raise AssertionError("Omitted MP4 options differ from the C# defaults")
    types = [kind for kind, _, _ in layout]
    if types.index(b"mdat") > types.index(b"moov"):
        raise AssertionError("MP4 faststart was enabled without a caller option")
    if packets(options.ffprobe, plain_mp4) != packets(options.ffprobe, explicit_mp4):
        raise AssertionError("Explicit MP4 defaults changed the packets")


def check_matroska_layout_options(options, normal, plain_packets, folder, source, env):
    outputs = {}
    for name, mux_options in (
        ("cluster-size", ("cluster_size_limit=1536",)),
        ("cluster-time", ("cluster_time_limit=120",)),
        ("without-crc", ("write_crc32=0",)),
        ("live", ("live=1",)),
        ("dash-number-control", ("dash_track_number=7",)),
        ("dash", ("dash=1", "dash_track_number=7")),
    ):
        path = folder / f"{name}.mkv"
        run(options.cli, path, *source, *(arg for option in mux_options for arg in ("--mux-option", option)), env=env)
        if packets(options.ffprobe, path) != plain_packets:
            raise AssertionError(f"The {name} Matroska option changed the packets")
        outputs[name] = path.read_bytes()

    default_data = normal.read_bytes()
    default_times = matroska_cluster_times(default_data)
    size_limited = matroska_cluster_times(outputs["cluster-size"])
    time_limited = matroska_cluster_times(outputs["cluster-time"])
    if len(size_limited) <= len(default_times) or size_limited[1] != 40:
        raise AssertionError("cluster_size_limit did not start a new cluster after the oversized first packet")
    if not len(default_times) < len(time_limited) < len(size_limited) or time_limited[1] != 160:
        raise AssertionError("cluster_time_limit did not start a new cluster after 120 ms was exceeded")

    check_matroska_crc(default_data, enabled=True)
    check_matroska_crc(outputs["without-crc"], enabled=False)

    for data, live in ((default_data, False), (outputs["live"], True)):
        children = matroska_children(data)
        info = ebml_child_elements(data, children, 0x1549A966)
        has_duration = any(kind == 0x4489 for kind, _, _ in info)
        has_cues = any(kind == 0x1C53BB6B for kind, _, _ in children)
        if has_duration == live or has_cues == live:
            raise AssertionError("live did not control the Matroska duration and index")

    if (matroska_track_fields(outputs["dash-number-control"])[0xD7] != b"\x01" or
            matroska_track_fields(outputs["dash"])[0xD7] != b"\x07"):
        raise AssertionError("dash did not enable the requested Matroska DASH track number")


def check_raw_vfw_options(options, raw_mov, folder, url, env):
    def default_flag(path):
        return run(options.ffprobe, "-v", "error", "-select_streams", "v:0", "-show_entries",
                   "stream_disposition=default", "-of", "csv=p=0", path).strip()

    source = ("--input", url, "--video", "0")
    rejected = folder / "raw-without-vfw.mkv"
    run(options.cli, rejected, *source, "--mux-option", "allow_raw_vfw=0",
        env=env, expect_success=False, expected_status=6)
    if rejected.exists() or any(folder.glob(rejected.name + ".part.*")):
        raise AssertionError("Raw RGB rejection left an output file")

    expected_hashes = [packet["data_hash"] for packet in packets(options.ffprobe, raw_mov)]
    if len(expected_hashes) != 2 or default_flag(raw_mov) != "0":
        raise AssertionError("Raw RGB fixture must contain two video packets and lack a default disposition")
    baseline = None
    for flipped, expected_height, mode, expected_default in (
        (0, -24, "passthrough", "0"), (1, 24, "passthrough", "0"), (0, -24, "infer", "1"),
    ):
        output = folder / f"vfw-raw-{flipped}-{mode}.mkv"
        run(options.cli, output, *source, "--mux-option", "allow_raw_vfw=1",
            "--mux-option", f"flipped_raw_rgb={flipped}", "--mux-option", f"default_mode={mode}", env=env)
        track = matroska_track_fields(output.read_bytes())
        if track[0x86] != b"V_MS/VFW/FOURCC" or struct.unpack_from("<i", track[0x63A2], 8)[0] != expected_height:
            raise AssertionError("Raw RGB VFW header did not store the requested orientation")
        if default_flag(output) != expected_default:
            raise AssertionError(f"default_mode={mode} set the wrong video disposition")
        observed = packets(options.ffprobe, output)
        if [packet["data_hash"] for packet in observed] != expected_hashes:
            raise AssertionError("Raw RGB VFW options changed the packet payloads")
        if baseline is not None and observed != baseline:
            raise AssertionError("Raw RGB VFW settings changed packet timing")
        baseline = observed


def check_manifest_mux_options(options, normal, origin, folder, url, env):
    source = ("--hls", url, "--video-only")
    check_manifest_mux_defaults(options, normal, folder, source, env)
    plain_packets = packets(options.ffprobe, normal)
    reserved = folder / "reserved-index.mkv"
    run(options.cli, reserved, *source, "--container", "matroska",
        "--mux-option", "reserve_index_space=65536", "--mux-option", "cluster_size_limit=4096",
        "--mux-option", "cluster_time_limit=100", "--mux-option", "write_crc32=0",
        "--mux-option", "default_mode=passthrough", "--mux-option", "live=0",
        "--mux-option", "dash=0", "--mux-option", "allow_raw_vfw=1",
        "--mux-option", "flipped_raw_rgb=0", env=env)
    if reserved.stat().st_size < normal.stat().st_size + 60000:
        raise AssertionError("Matroska did not reserve the requested index space")
    if packets(options.ffprobe, reserved) != plain_packets:
        raise AssertionError("Reserving Matroska index space changed the packets")

    cues = folder / "front-cues.mkv"
    run(options.cli, cues, *source, "--mux-option", "cues_to_front=1", env=env)
    children = [kind for kind, _, _ in matroska_children(cues.read_bytes())]
    cues_id, cluster_id = 0x1C53BB6B, 0x1F43B675
    if cues_id not in children or cluster_id not in children or children.index(cues_id) > children.index(cluster_id):
        raise AssertionError("Matroska did not place cues before the first cluster")
    if packets(options.ffprobe, cues) != plain_packets:
        raise AssertionError("Relocating Matroska cues changed the packets")
    check_matroska_layout_options(options, normal, plain_packets, folder, source, env)

    movflags = "+faststart+use_metadata_tags"
    reference = folder / "faststart-reference.mp4"
    run(options.ffmpeg, "-v", "error", "-nostdin", "-i", origin, "-map", "0:v:0", "-c", "copy",
        "-movflags", movflags, "-video_track_timescale", "25000", reference)
    for name, flags in (
        ("faststart", ("--mux-option", f"movflags={movflags}")),
        ("faststart-aliases", ("--mux-option", "faststart=1", "--mux-option", "movflags=-faststart-use_metadata_tags",
                               "--mux-option", "use_metadata_tags=1", "--mux-option", "write_tmcd=0")),
    ):
        faststart = folder / f"{name}.mp4"
        run(options.cli, faststart, *source, "--container", "mp4", *flags,
            "--mux-option", "video_track_timescale=25000", env=env)
        check_faststart_mp4(options, faststart, reference)

    rejected = folder / "unknown-option.mkv"
    run(options.cli, rejected, *source, "--mux-option", "fmd_unknown_muxer_option=1",
        env=env, expect_success=False, expected_status=1)
    if rejected.exists() or any(folder.glob(rejected.name + ".part.*")):
        raise AssertionError("Rejected muxer option left an output file")


def check_mux(options, folder):
    origin_path, origin, playlist, epochs = offset_fixture(options.ffmpeg, folder)
    reference = folder / "reference.mkv"
    run(options.ffmpeg, "-v", "error", "-nostdin", "-i", origin_path, "-map", "0:v:0", "-c", "copy", reference)
    expected = packets(options.ffprobe, reference)
    if len(expected) != 30 or not all("data_hash" in packet for packet in expected):
        raise AssertionError("Unexpected packet sequence in the FFmpeg fixture")
    early_routes, prefix_size, early_reference = early_fixture(options.ffmpeg, folder)
    reordered_video = folder / "reordered.mp4"
    short_audio = folder / "short.m4a"
    run(options.ffmpeg, "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=128x72:rate=25",
        "-t", "2.4", "-c:v", "mpeg4", "-bf", "2", "-g", "12", "-threads:v", "1",
        "-movflags", "+empty_moov+frag_keyframe+default_base_moof", reordered_video)
    run(options.ffmpeg, "-v", "error", "-f", "lavfi", "-i", "sine=frequency=600:sample_rate=48000",
        "-t", "0.12", "-c:a", "aac", "-movflags", "+empty_moov+frag_keyframe", short_audio)
    late_audio = folder / "late-audio.ts"
    run(options.ffmpeg, "-v", "error", "-f", "lavfi", "-i", "sine=frequency=800:sample_rate=48000",
        "-t", "0.24", "-c:a", "mp2", "-f", "mpegts", late_audio)
    reordered_reference = folder / "reordered-reference.mkv"
    run(options.ffmpeg, "-v", "error", "-copyts", "-i", reordered_video, "-i", short_audio,
        "-map", "0:v:0", "-map", "1:a:0", "-c", "copy", "-avoid_negative_ts", "make_zero",
        "-flush_packets", "1", "-max_interleave_delta", "10000000", reordered_reference)
    raw_mov = raw_rgb_fixture(options.ffmpeg, folder)
    routes = {
        "/held.mp4": origin,
        "/invalid.mp4": b"not a media file",
        "/origin.mp4": origin,
        "/reordered.mp4": reordered_video.read_bytes(),
        "/raw-rgb.mov": raw_mov.read_bytes(),
        "/short.m4a": short_audio.read_bytes(),
        "/absolute.m3u8": playlist,
        "/epochs.m3u8": epochs,
        **early_routes,
        "/captions-master.m3u8": (
            b'#EXTM3U\n#EXT-X-MEDIA:TYPE=SUBTITLES,GROUP-ID="subs",NAME="English",LANGUAGE="en",URI="captions.m3u8"\n'
            b'#EXT-X-MEDIA:TYPE=SUBTITLES,GROUP-ID="subs",NAME="Empty",LANGUAGE="en",URI="empty-captions.m3u8"\n'
            b'#EXT-X-STREAM-INF:BANDWIDTH=200000,SUBTITLES="subs"\nabsolute.m3u8\n'
        ),
        "/captions.m3u8": (
            b"#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXTINF:1,\npart1.vtt\n#EXTINF:1,\npart2.vtt\n#EXT-X-ENDLIST\n"
        ),
        "/part1.vtt": (
            b"WEBVTT\n\n00:00:00.100 --> 00:00:00.600\nOpening\n\n00:00:00.900 --> 00:00:01.300\nBoundary\n"
        ),
        "/part2.vtt": (
            b"WEBVTT\n\n00:00:00.900 --> 00:00:01.300\nBoundary\n\n00:00:01.400 --> 00:00:01.700\nEnding\n"
        ),
        "/empty-captions.m3u8": (
            b"#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXTINF:1,\nempty.vtt\n#EXT-X-ENDLIST\n"
        ),
        "/empty.vtt": b"WEBVTT\n\n",
    }
    routes.update({
        "/late-master.m3u8": (
            b'#EXTM3U\n#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="sound",NAME="Audio",URI="late-audio.m3u8"\n'
            b'#EXT-X-MEDIA:TYPE=SUBTITLES,GROUP-ID="subtitles",NAME="Late",URI="late-captions.m3u8"\n'
            b'#EXT-X-STREAM-INF:BANDWIDTH=200000,AUDIO="sound",SUBTITLES="subtitles"\nlate-video.m3u8\n'
        ),
        "/late-video.m3u8": early_routes["/early.m3u8"].replace(b"early.mp4", b"late-video.mp4"),
        "/late-video.mp4": early_routes["/early.mp4"],
        "/late-audio.m3u8": b"#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXTINF:0.24,\nlate-audio.ts\n#EXT-X-ENDLIST\n",
        "/late-audio.ts": late_audio.read_bytes(),
        "/late-captions.m3u8": (
            b'#EXTM3U\n#EXT-X-VERSION:6\n#EXT-X-TARGETDURATION:1\n#EXT-X-MAP:URI="captions-init.vtt"\n'
            b"#EXTINF:1,\nheld-subtitles.vtt\n#EXTINF:1,\nlate-tail.vtt\n#EXT-X-ENDLIST\n"
        ),
        "/captions-init.vtt": b"WEBVTT\n\n",
        "/held-subtitles.vtt": routes["/part1.vtt"].removeprefix(b"WEBVTT\n\n"),
        "/late-tail.vtt": routes["/part2.vtt"].removeprefix(b"WEBVTT\n\n"),
    })

    routes["/early-pair.m3u8"] = routes["/late-master.m3u8"].replace(b"late-video.m3u8", b"early.m3u8")
    waiting = threading.Event()
    invalid_sent = threading.Event()
    release = threading.Event()
    early_prefix_sent = threading.Event()
    release_early = threading.Event()
    subtitle_waiting = threading.Event()
    release_subtitle = threading.Event()

    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):
            body = routes.get(self.path)
            if body is None:
                self.send_error(404)
                return
            if self.path == "/held.mp4":
                waiting.set()
                if not release.wait(12):
                    self.send_error(504)
                    return
            if self.path == "/invalid.mp4" and not waiting.wait(4):
                self.send_error(504)
                return
            if self.path == "/held-subtitles.vtt":
                subtitle_waiting.set()
                if not release_subtitle.wait(12):
                    self.send_error(504)
                    return
            gated = False
            if self.path in ("/origin.mp4", "/early.mp4", "/shifted.mp4", "/late-video.mp4"):
                match = re.fullmatch(r"bytes=(\d+)-(\d+)", self.headers.get("Range", ""))
                if match is None:
                    self.send_error(416)
                    return
                first, last = map(int, match.groups())
                if not 0 <= first <= last < len(body):
                    self.send_error(416)
                    return
                self.send_response(206)
                self.send_header("Content-Range", f"bytes {first}-{last}/{len(body)}")
                self.send_header("ETag", '"mux-smoke"')
                body = body[first:last + 1]
                gated = self.path in ("/early.mp4", "/shifted.mp4") and first != 0
            else:
                self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            try:
                if gated:
                    self.wfile.write(body[:prefix_size])
                    self.wfile.flush()
                    early_prefix_sent.set()
                    if not release_early.wait(12):
                        return
                    body = body[prefix_size:]
                self.wfile.write(body)
            except ConnectionError:
                pass
            if self.path == "/invalid.mp4":
                invalid_sent.set()

        def log_message(self, format, *args):
            pass

    env = os.environ | {"NO_PROXY": "127.0.0.1", "no_proxy": "127.0.0.1"}
    with ThreadingHTTPServer(("127.0.0.1", 0), Handler) as server:
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        try:
            base_url = f"http://127.0.0.1:{server.server_port}"
            reordered_output = folder / "reordered.mkv"
            run(options.cli, reordered_output, "--input", base_url + "/reordered.mp4",
                "--input", base_url + "/short.m4a", "--video", "0", "--audio", "1", env=env)
            compare_remux(options.ffprobe, reordered_output, reordered_reference)
            output = folder / "absolute.mkv"
            run(options.cli, output, "--hls", base_url + "/absolute.m3u8", "--video-only", env=env)
            actual = packets(options.ffprobe, output)
            if actual != expected:
                raise AssertionError(f"Ranged fMP4 differs from FFmpeg ({len(actual)} vs {len(expected)} packets)")
            check_manifest_mux_options(options, output, origin_path, folder, base_url + "/absolute.m3u8", env)
            check_raw_vfw_options(options, raw_mov, folder, base_url + "/raw-rgb.mov", env)

            output = folder / "epochs.mkv"
            run(options.cli, output, "--hls", base_url + "/epochs.m3u8", "--video-only", env=env)
            epoch_offset = expected[-1]["pts"] + expected[-1]["duration"]
            second_epoch = [
                dict(packet, pts=packet["pts"] + epoch_offset, dts=packet["dts"] + epoch_offset)
                for packet in expected
            ]
            actual = packets(options.ffprobe, output)
            if actual != expected + second_epoch:
                raise AssertionError("Discontinuous fMP4 lost packets or failed to place the second epoch on the timeline")

            captions = folder / "captions.vtt"
            captions.write_bytes(routes["/part1.vtt"] + b"\n00:00:01.400 --> 00:00:01.700\nEnding\n")
            subtitle_selection = ("--hls", base_url + "/captions-master.m3u8",
                                  "--video-only", "--subtitle-rendition", "0")
            for requested, expected_codec in ((None, "subrip"), ("copy", "webvtt"), ("webvtt", "webvtt"), ("ass", "ass")):
                name = requested or "default"
                subtitle_reference = folder / f"{name}-reference.mkv"
                run(
                    options.ffmpeg, "-v", "error", "-nostdin", "-copyts", "-i", captions,
                    "-map", "0:s:0", "-c:s", requested or expected_codec, subtitle_reference,
                )
                output = folder / f"{name}-captions.mkv"
                selection = ("--subtitle-codec", requested) if requested else ()
                run(options.cli, output, *subtitle_selection, *selection, env=env)
                if subtitle_codec(options.ffprobe, output) != expected_codec or packets(
                    options.ffprobe, output, "s:0"
                ) != packets(options.ffprobe, subtitle_reference, "s:0"):
                    raise AssertionError(f"{requested or 'default'} subtitle codec, cue payloads, or timing changed")

            empty_subtitles = folder / "empty-captions.mkv"
            run(options.cli, empty_subtitles, *subtitle_selection[:-1], "1", env=env)
            if subtitle_codec(options.ffprobe, empty_subtitles) != "subrip" or packets(
                options.ffprobe, empty_subtitles, "s:0"
            ):
                raise AssertionError("A valid cue-free subtitle segment changed the declared output track")

            incompatible = folder / "incompatible-subtitles.mp4"
            run(options.cli, incompatible, *subtitle_selection, "--container", "mp4",
                env=env, expect_success=False, expected_status=8)
            if incompatible.exists() or any(folder.glob(incompatible.name + ".part.*")):
                raise AssertionError("Incompatible default subtitle codec left output behind")
            mp4_subtitles = folder / "mp4-captions.mp4"
            run(options.cli, mp4_subtitles, *subtitle_selection, "--container", "mp4",
                "--subtitle-codec", "mov_text", env=env)
            mp4_reference = folder / "mp4-captions-reference.mp4"
            run(options.ffmpeg, "-v", "error", "-nostdin", "-copyts", "-i", origin_path, "-i", captions,
                "-map", "0:v:0", "-map", "1:s:0", "-c:v", "copy", "-c:s", "mov_text", mp4_reference)
            if subtitle_codec(options.ffprobe, mp4_subtitles) != "mov_text" or packets(
                options.ffprobe, mp4_subtitles, "s:0"
            ) != packets(options.ffprobe, mp4_reference, "s:0"):
                raise AssertionError("MP4 subtitle encoder changed cue payloads or timing")

            late_output = folder / "late-captions.mkv"
            args = [options.cli, late_output, "--hls", base_url + "/late-master.m3u8", "--subtitle-rendition", "0"]
            with subprocess.Popen(args, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as process:
                try:
                    if not subtitle_waiting.wait(4):
                        raise AssertionError("Test did not reach the held subtitle response")
                    try:
                        wait_for_stage(folder, late_output.name, process, 5, minimum=16384)
                    except AssertionError as failure:
                        if process.poll() is not None:
                            _, stderr = process.communicate(timeout=10)
                            raise AssertionError(f"Late subtitle run exited before release\n{stderr}") from failure
                        raise
                    release_subtitle.set()
                    _, stderr = process.communicate(timeout=10)
                    if process.returncode != 0:
                        raise AssertionError(f"Late subtitle stream failed after release\n{stderr}")
                finally:
                    release_subtitle.set()
                    if process.poll() is None:
                        process.kill()
                        process.communicate()
            if subtitle_codec(options.ffprobe, late_output) != "subrip" or packets(
                options.ffprobe, late_output, "s:0"
            ) != packets(options.ffprobe, folder / "default-captions.mkv", "s:0"):
                raise AssertionError("Late subtitle packets differ from early subtitle packets")
            for input_file, stream in ((early_reference, "v:0"), (late_audio, "a:0")):
                expected_hashes = [packet["data_hash"] for packet in packets(options.ffprobe, input_file, stream)]
                observed_hashes = [packet["data_hash"] for packet in packets(options.ffprobe, late_output, stream)]
                if not expected_hashes or observed_hashes != expected_hashes:
                    raise AssertionError(f"Late subtitles changed {stream} media packets")

            reference_packets = packets(options.ffprobe, early_reference)
            pair_reference = folder / "pair-reference.mkv"
            run(options.cli, pair_reference, "--hls", base_url + "/late-master.m3u8", env=env)
            cases = {
                "early": ["--hls", base_url + "/early.m3u8", "--video-only"],
                "shifted": ["--hls", base_url + "/shifted.m3u8", "--video-only"],
                "early-pair": ["--hls", base_url + "/early-pair.m3u8"],
            }
            if options.dash:
                cases["early-dash"] = ["--dash", base_url + "/early.mpd", "--video-only", "--video-id", "video"]
            for name, selection in cases.items():
                output = folder / f"{name}.mkv"
                args = [options.cli, output, *selection]
                early_prefix_sent.clear()
                release_early.clear()
                with subprocess.Popen(args, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as process:
                    try:
                        if not early_prefix_sent.wait(4):
                            raise AssertionError(f"{name}: ranged fMP4 fixture did not deliver its media prefix")
                        # Require media data, since a header alone does not demonstrate early packet submission.
                        wait_for_stage(folder, output.name, process, 5, minimum=16384)
                        if output.exists():
                            raise AssertionError(f"{name}: published before the response completed")
                        release_early.set()
                        _, stderr = process.communicate(timeout=10)
                        if process.returncode != 0:
                            raise AssertionError(f"{name}: incremental fMP4 failed\n{stderr}")
                    finally:
                        release_early.set()
                        if process.poll() is None:
                            process.kill()
                            process.communicate()
                if name == "early-pair":
                    compare_remux(options.ffprobe, output, pair_reference)
                elif packets(options.ffprobe, output) != reference_packets:
                    raise AssertionError(f"{name}: incremental fMP4 changed the packet sequence")

            rejected = folder / "rejected.mkv"
            args = [
                options.cli, rejected, "--input", base_url + "/held.mp4", "--input", base_url + "/invalid.mp4",
                "--video", "0", "--audio", "1", "--parallel", "2",
            ]
            with subprocess.Popen(args, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as process:
                try:
                    if not waiting.wait(4) or not invalid_sent.wait(4):
                        raise AssertionError("Test did not reach both probe inputs")
                    try:
                        _, stderr = process.communicate(timeout=5)
                    except subprocess.TimeoutExpired as failure:
                        raise AssertionError("A failing probe could not stop a stalled peer") from failure
                    if process.returncode != 1 or "Could not open media input" not in stderr:
                        raise AssertionError(f"Expected media probe failure, got {process.returncode}\n{stderr}")
                    if rejected.exists() or list(folder.glob("rejected.mkv.part.*")):
                        raise AssertionError("Failed media probe left an output file")
                finally:
                    release.set()
                    if process.poll() is None:
                        process.kill()
                        process.communicate()
        finally:
            server.shutdown()
            thread.join()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True, help="Path to ffmpeg-downloader")
    parser.add_argument("--ffmpeg", default="ffmpeg")
    parser.add_argument("--ffprobe", default="ffprobe")
    parser.add_argument("--dash", action="store_true")
    options = parser.parse_args()
    options.cli = options.cli.resolve()
    artifacts = Path(__file__).resolve().parents[1] / "_artifacts"
    artifacts.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="mux-smoke-", dir=artifacts) as folder:
        check_mux(options, Path(folder))
    print("C downloader mux smoke test passed")


if __name__ == "__main__":
    main()
