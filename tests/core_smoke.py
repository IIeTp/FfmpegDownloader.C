"""Verify early muxing and cancellation with a caller-provided file transport."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time

from mux_smoke import ebml_child_elements, ebml_elements, matroska_children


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
    output = (folder / "new-output" / "nested" if mode == "gate" else folder) / f"{mode}.mkv"
    gate = folder / f"{mode}.gate"
    original = b"existing output"
    existing = mode in ("overwrite", "cancel-overwrite", "collision")
    if existing:
        output.write_bytes(original)
    args = [cli, output, mode, gate, *files]
    with subprocess.Popen(args, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as process:
        try:
            if mode != "fail":
                wait_for_packets(process, output)
                if existing:
                    assert output.read_bytes() == original
                else:
                    assert not output.exists()
                gate.touch()
            _, stderr = process.communicate(timeout=10)
        finally:
            if process.poll() is None:
                process.kill()
                process.communicate()
        assert process.returncode == expected_status, stderr.decode(errors="replace")
    assert output.exists() == (expected_status == 0 or existing)
    assert not list(output.parent.glob(output.name + ".part.*"))
    if mode == "overwrite":
        assert output.read_bytes() != original
    elif existing:
        assert output.read_bytes() == original


def probe_tracks(ffprobe, path):
    return json.loads(subprocess.run(
        [ffprobe, "-v", "error", "-show_format", "-show_streams", "-show_packets", "-show_chapters",
         "-show_data_hash", "sha256", "-of", "json", path],
        check=True, capture_output=True, text=True, timeout=20,
    ).stdout)


def packet_hashes(report, stream_index):
    return [packet["data_hash"] for packet in report["packets"] if packet["stream_index"] == stream_index]


def check_input_group_formats(args, folder, source):
    output = folder / "input-groups.mkv"
    control = folder / "inherited-input-groups.mkv"
    subprocess.run([args.cli, output, "input-groups", source], check=True, timeout=10)
    subprocess.run([args.cli, control, "inherited-input-groups", source], check=True, timeout=10)
    expected = packet_hashes(probe_tracks(args.ffprobe, source), 0)
    report = probe_tracks(args.ffprobe, output)
    assert expected and packet_hashes(report, 0) == expected * 3
    fields = ("stream_index", "data_hash", "pts", "dts", "duration")
    actual = [tuple(packet.get(field) for field in fields) for packet in report["packets"]]
    reference = [tuple(packet.get(field) for field in fields)
                 for packet in probe_tracks(args.ffprobe, control)["packets"]]
    assert actual == reference


def check_output_naming(args, folder, source):
    output_dir = folder / "named" / "results"
    temp = folder / "local-temp"
    temp.mkdir()
    subprocess.run([args.cli, "output-naming", output_dir, source], check=True, timeout=10,
                   env={**os.environ, "TEMP": str(temp), "TMP": str(temp), "TMPDIR": str(temp),
                        "LW_OUTPUT_FILE_TEMPLATE": "", "LW_PROGRESS_TRACK_TEMPLATE": ""})
    assert {path.name for path in output_dir.iterdir()} == {
        "Original Series", "S01E02.1080p.HDR10.mkv", "Test.Film.2026.1080p.HDR10.New.Cut.Group.mkv",
        "Готовый файл.mkv",
    }
    named_path = output_dir / "Test.Film.2026.1080p.HDR10.New.Cut.Group.mkv"
    named = json.loads(subprocess.run(
        [args.ffprobe, "-v", "error", "-nofind_stream_info", "-show_streams", "-show_format", "-of", "json", named_path],
        check=True, capture_output=True, text=True, timeout=20,
    ).stdout)
    stream, = named["streams"]
    assert stream["tags"]["title"] == "1920x1080 (1920x1080, HDR10)"
    assert (stream["width"], stream["height"]) == (1920, 1080)
    tags = {key.lower(): value for key, value in named["format"]["tags"].items()}
    assert tags["artist"] == "Prepared artist" and tags["x-container"] == "explicit"
    assert tags["title"].strip() == "Test Film S01E02"
    assert "output.titlesuffix" not in tags and "output.tag" not in tags
    assert (temp / "widevine-lightweight" / "outputs" / "Fallback.mkv").stat().st_size > 0
    series_dir = output_dir / "Original Series"
    series_file, = series_dir.iterdir()
    assert series_file.name == "Undated.S00E00.First.Story.Local.Studio.Restored.HDR10.mkv", series_file
    tags = {key.lower(): value for key, value in probe_tracks(args.ffprobe, series_file)["format"]["tags"].items()}
    assert (tags["title"], tags["artist"], tags["x-container"]) == ("Final title", "Final artist", "series"), tags
    assert tags["creation_time"].startswith("2026-03-04T05:06:07"), tags
    assert "internal.manifest" not in tags, tags


def check_cover_art(args, folder, media):
    png = folder / "path-cover.png"
    jpeg = folder / "memory-cover.jpg"
    for path, codec in ((png, "png"), (jpeg, "mjpeg")):
        subprocess.run(
            [args.ffmpeg, "-v", "error", "-f", "lavfi", "-i", "testsrc=size=32x32:rate=1",
             "-frames:v", "1", "-threads:v", "1", "-c:v", codec, path],
            check=True, timeout=20,
        )
    output = folder / "cover-art.mkv"
    invalid = folder / "invalid-cover-art.mkv"
    unsupported = folder / "unsupported-cover-art.mp4"
    subprocess.run([args.cli, output, "cover-art", media, png, jpeg, invalid, unsupported], check=True, timeout=20)
    if any(path.exists() or list(folder.glob(path.name + ".part.*")) for path in (invalid, unsupported)):
        raise AssertionError("Invalid cover options produced an output")

    report = probe_tracks(args.ffprobe, output)
    streams = report["streams"]
    if [stream["codec_name"] for stream in streams] != ["mpeg2video", "png", "mjpeg", "png"]:
        raise AssertionError("Cover art must follow media in the order supplied")
    chapter, = report["chapters"]
    if (chapter["start_time"], chapter["end_time"], chapter["tags"]["title"]) != ("0.000000", "0.400000", "Opening"):
        raise AssertionError(f"Incorrect chapter alongside cover art: {chapter}")
    for stream, path, name, mime in zip(
        streams[1:], (png, jpeg, png), ("path-cover.png", "custom-cover.jpg", "alternate-cover.png"),
        ("image/png", "image/jpeg", "image/png"), strict=True,
    ):
        tags = stream.get("tags", {})
        if stream["disposition"]["attached_pic"] != 1 or (tags.get("filename"), tags.get("mimetype")) != (name, mime):
            raise AssertionError(f"Incorrect artwork descriptor: {stream}")
        expected = "SHA256:" + hashlib.sha256(path.read_bytes()).hexdigest()
        if packet_hashes(report, stream["index"]) != [expected]:
            raise AssertionError(f"Cover art payload changed for {name}")


def check_generic_attachments(args, folder, media):
    audio = folder / "soundtrack.mp3"
    subprocess.run(
        [args.ffmpeg, "-v", "error", "-f", "lavfi", "-i", "sine=frequency=600", "-t", "0.2",
         "-c:a", "libmp3lame", audio], check=True, timeout=10,
    )
    video = folder / "tracks.mp4"
    font = folder / "source.bdf"
    font.write_text(
        "STARTFONT 2.1\nFONT -fmd-fixture-medium-r-normal--8-80-75-75-c-80-iso10646-1\n"
        "SIZE 8 75 75\nFONTBOUNDINGBOX 8 8 0 0\nSTARTPROPERTIES 2\nFONT_ASCENT 8\nFONT_DESCENT 0\n"
        "ENDPROPERTIES\nCHARS 1\nSTARTCHAR A\nENCODING 65\nSWIDTH 1000 0\nDWIDTH 8 0\nBBX 8 8 0 0\n"
        "BITMAP\n18\n24\n42\n42\n7E\n42\n42\n00\nENDCHAR\nENDFONT\n", encoding="ascii", newline="\n",
    )
    output = folder / "generic-attachments.mkv"
    (folder / "empty-attachment.bin").touch()
    subprocess.run([args.cli, "generic-attachments", output, media, audio, video, font],
                   cwd=folder, check=True, timeout=20)
    assert not list(folder.glob(output.name + ".part.*"))
    assert not (folder / "unsupported-attachment.webm").exists()

    extracted = folder / "extracted"
    extracted.mkdir()
    expected = [
        ("soundtrack.mp3", "audio/mpeg", "Original soundtrack", audio),
        ("Feature excerpt.mp4", "video/mp4", None, video),
        ("Tiny.bdf", "application/x-font-bdf", "Single-glyph font", font),
    ]
    dump_options = [value for index, (name, *_) in enumerate(expected)
                    for value in (f"-dump_attachment:t:{index}", name)]
    subprocess.run(
        [args.ffmpeg, "-v", "error", "-nostdin", *dump_options, "-i", output,
         "-map", "0:v:0", "-c:v", "copy", "-frames:v", "1", "-f", "null", "-"],
        cwd=extracted, check=True, timeout=10,
    )
    assert {file.name for file in extracted.iterdir()} == {item[0] for item in expected}
    report = probe_tracks(args.ffprobe, output)
    assert [stream["codec_type"] for stream in report["streams"]] == ["video"] + ["attachment"] * 3
    for (name, mime_type, description, source), stream in zip(expected, report["streams"][1:], strict=True):
        tags = stream["tags"]
        assert (tags.get("filename"), tags.get("mimetype"), tags.get("title")) == (name, mime_type, description), tags
        assert stream["disposition"]["attached_pic"] == 0
        digest = hashlib.sha256(source.read_bytes()).hexdigest()
        assert stream["extradata_hash"] == "SHA256:" + digest
        assert hashlib.sha256((extracted / name).read_bytes()).hexdigest() == digest


def check_prepared_cenc_key(args, folder):
    plain = folder / "clear.mp4"
    encrypted = folder / "encrypted.mp4"
    alternate = folder / "encrypted-alternate.mp4"
    subprocess.run(
        [args.ffmpeg, "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=128x72:rate=25",
         "-f", "lavfi", "-i", "sine=frequency=450:sample_rate=48000", "-t", "1",
         "-c:v", "mpeg4", "-threads:v", "1", "-bf", "0", "-c:a", "aac", plain], check=True, timeout=20,
    )
    subprocess.run(
        [args.ffmpeg, "-v", "error", "-i", plain, "-c", "copy", "-movflags", "+faststart",
         "-encryption_scheme", "cenc-aes-ctr", "-encryption_key", "00112233445566778899aabbccddeeff",
         "-encryption_kid", "00000000000000000000000000000001", encrypted], check=True, timeout=20,
    )
    expected = packet_hashes(probe_tracks(args.ffprobe, plain), 0)
    for mode in ("encrypted-mp4", "encrypted-kid", "encrypted-track", "encrypted-first"):
        output = folder / (mode + ".mkv")
        subprocess.run([args.cli, mode, output, encrypted], check=True, timeout=10)
        assert packet_hashes(probe_tracks(args.ffprobe, output), 0) == expected

    subprocess.run(
        [args.ffmpeg, "-v", "error", "-i", plain, "-c", "copy", "-movflags", "+faststart",
         "-encryption_scheme", "cenc-aes-ctr", "-encryption_key", "ffeeddccbbaa99887766554433221100",
         "-encryption_kid", "00000000000000000000000000000002", alternate], check=True, timeout=20,
    )
    combined = folder / "decrypted-map.mkv"
    compatibility = subprocess.run(
        [args.cli, "encrypted-map", combined, encrypted, alternate], check=False, timeout=10,
    )
    if compatibility.returncode == 77:
        assert not combined.exists()
        return
    compatibility.check_returncode()
    report = probe_tracks(args.ffprobe, combined)
    assert [track["tags"]["title"] for track in report["streams"]] == ["Encrypted", "Encrypted"]
    control = probe_tracks(args.ffprobe, plain)
    for index in (0, 1):
        assert packet_hashes(report, index) == packet_hashes(control, index) * 2


def check_ready_defaults(args, folder):
    source = folder / "audio-selection.mp4"
    subprocess.run(
        [args.ffmpeg, "-v", "error", "-f", "lavfi", "-i", "sine=frequency=450", "-f", "lavfi", "-i",
         "sine=frequency=880", "-t", "0.4", "-map", "0:a", "-map", "1:a", "-c:a", "aac",
         "-disposition:a:0", "0", "-disposition:a:1", "default", "-metadata:s:a:0", "language=eng",
         "-metadata:s:a:1", "language=jpn", "-movflags", "+faststart", source],
        check=True, timeout=10,
    )
    expected = probe_tracks(args.ffprobe, source)
    for mode in ("auto-audio", "audio-index-0", "chapter-without-end", "negative-pto", "empty-subtitle"):
        output = folder / (mode + ".mkv")
        subprocess.run([args.cli, "ready-default", mode, output, source], check=True, timeout=10)
        actual = probe_tracks(args.ffprobe, output)
        tracks = actual["streams"]
        assert len(tracks) == 1 and tracks[0]["codec_type"] == "audio"
        index = 0 if mode == "audio-index-0" else 1
        expected_hashes = packet_hashes(expected, index)
        assert expected_hashes and packet_hashes(actual, 0) == expected_hashes
        if mode == "auto-audio":
            automatic = actual["packets"]
        if mode == "negative-pto":
            values = ("pts", "dts", "duration")
            assert [tuple(p.get(k) for k in values) for p in actual["packets"]] == [
                tuple(p.get(k) for k in values) for p in automatic
            ]
        if mode == "chapter-without-end":
            report = json.loads(subprocess.run(
                [args.ffprobe, "-v", "error", "-show_chapters", "-of", "json", output],
                check=True, capture_output=True, text=True, timeout=10,
            ).stdout)
            chapters = [
                (chapter["id"], chapter["start_time"], chapter["end_time"],
                 {key.lower(): value for key, value in chapter["tags"].items()})
                for chapter in report["chapters"]
            ]
            assert chapters == [
                (2**63 - 1, "0.025000", "0.080000", {"title": "Opening", "summary": "Opening description"}),
                (2, "0.100000", "0.100000", {"title": "End omitted", "summary": "Implicit UID"}),
            ], chapters

    output = folder / "preset-mux.mkv"
    subprocess.run([args.cli, "preset-mux", output, source], check=True, timeout=10)
    actual = probe_tracks(args.ffprobe, output)
    assert [s["tags"]["title"] for s in actual["streams"]] == ["Japanese preset", "English preset"]
    for index in (0, 1):
        assert packet_hashes(actual, index) == packet_hashes(expected, 1 - index)


def check_native_stream_parameters(args, folder, media, captions, source, source_caption):
    output = folder / "native-stream-parameters.mkv"
    subprocess.run([args.cli, output, "stream-parameters", media, captions], check=True, timeout=10)
    report = probe_tracks(args.ffprobe, output)
    assert [stream["codec_type"] for stream in report["streams"]] == ["video", "audio", "subtitle"]
    for output_index, (input_report, input_index) in enumerate(((source, 0), (source, 2), (source_caption, 0))):
        assert packet_hashes(report, output_index) == packet_hashes(input_report, input_index)
    data = output.read_bytes()

    def fields(element):
        return {kind: (kind, start, end) for kind, start, end in ebml_elements(data, element[1], element[2])}

    def number(element):
        return int.from_bytes(data[element[1]:element[2]], "big")

    segments = {element[0]: element for element in matroska_children(data)}
    info = fields(segments[0x1549A966])
    assert data[info[0x5741][1]:info[0x5741][2]] == b"FMD Matroska API"
    track_list = segments[0x1654AE6B]
    video, audio, text = [fields(entry) for entry in ebml_elements(data, track_list[1], track_list[2])
                          if entry[0] == 0xAE]
    assert number(video[0x23E383]) == 20_000_000  # 50 fps in TrackEntry DefaultDuration
    picture = fields(video[0xE0])
    assert [number(picture[key]) for key in (0x54B0, 0x54BA, 0x54B2)] == [32, 9, 3]
    colour = fields(picture[0x55B0])
    assert [number(colour[key]) for key in (0x55B1, 0x55B9, 0x55BA, 0x55BB, 0x55BC, 0x55BD)] == [
        9, 2, 16, 9, 1000, 400,
    ]
    assert number(fields(audio[0xE1])[0x6264]) == 24  # BitDepth
    assert number(audio[0x55AE]) == 0  # FlagOriginal on the dubbed audio
    assert number(text[0x55AD]) == 1   # FlagTextDescriptions on the subtitle


def check_track_metadata(args, folder):
    media = folder / "tracks.mp4"
    captions = folder / "caption.vtt"
    other_captions = folder / "other-caption.vtt"
    captions.write_text("WEBVTT\n\n00:00:00.080 --> 00:00:00.800\nTest caption\n", encoding="utf-8")
    other_captions.write_text("WEBVTT\n\n00:00:00.160 --> 00:00:00.900\nOther caption\n", encoding="utf-8")
    subprocess.run(
        [args.ffmpeg, "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=128x72:rate=25",
         "-f", "lavfi", "-i", "smptebars=size=96x64:rate=25",
         "-f", "lavfi", "-i", "sine=frequency=600:sample_rate=48000",
         "-f", "lavfi", "-i", "sine=frequency=900:sample_rate=48000", "-t", "1",
         "-map", "0:v:0", "-map", "1:v:0", "-map", "2:a:0", "-map", "3:a:0", "-c:v", "mpeg4",
         "-g", "12", "-bf", "0", "-threads:v", "1", "-c:a", "aac",
         "-disposition:v:0", "default", "-disposition:v:1", "default",
         "-disposition:a:0", "default", "-disposition:a:1", "default",
         "-metadata:s:v:0", "language=spa", "-metadata:s:v:1", "language=fra", "-metadata:s:a:0", "language=eng",
         "-metadata:s:a:1", "language=jpn", "-movflags", "+empty_moov+frag_keyframe+default_base_moof", media],
        check=True, timeout=20,
    )
    source = probe_tracks(args.ffprobe, media)
    if [stream["disposition"]["default"] for stream in source["streams"]] != [1, 1, 1, 1]:
        raise AssertionError("Fixture should have a source default on each MP4 stream")
    output = folder / "track-metadata.mkv"
    mux = subprocess.run([args.cli, output, "track-metadata", media, captions, other_captions],
                         capture_output=True, text=True, timeout=10)
    if not output.is_file():
        raise AssertionError(f"Track-order fixture produced no MKV: {mux.stderr}")
    report = probe_tracks(args.ffprobe, output)
    streams = report["streams"]
    stream_types = [stream["codec_type"] for stream in streams]
    if stream_types != ["video", "video", "audio", "audio", "subtitle", "subtitle", "attachment"]:
        raise AssertionError(f"Unexpected MKV stream order: {stream_types}")
    attachment = streams[-1]
    attachment_hash = "SHA256:" + hashlib.sha256(b"Track order\n").hexdigest()
    if (attachment["tags"]["filename"], attachment["tags"]["mimetype"], attachment["extradata_hash"]) != (
        "order.txt", "text/plain", attachment_hash,
    ):
        raise AssertionError(f"Unexpected MKV attachment: {attachment}")
    streams = streams[:-1]
    source_caption = probe_tracks(args.ffprobe, captions)
    other_source_caption = probe_tracks(args.ffprobe, other_captions)
    for (input_report, input_index), stream in zip(
        [(source, 1), (source, 0), (source, 3), (source, 2), (other_source_caption, 0), (source_caption, 0)],
        streams, strict=True,
    ):
        expected = packet_hashes(input_report, input_index)
        if not expected or packet_hashes(report, stream["index"]) != expected:
            raise AssertionError(f"Track {stream['index']} has different packet payloads")

    tags = [{key.lower(): value for key, value in stream.get("tags", {}).items()} for stream in streams]
    expected_names = [
        ("Video 1/1", "fra"), ("Video label", "spa"),
        ("Accessibility audio", "jpn"), ("API audio", "deu"),
        ("Secondary caption (CC2, wvtt, SDH)", "ita"), ("Caption tag", "eng"),
    ]
    if [(tag.get("title"), tag.get("language")) for tag in tags] != expected_names:
        raise AssertionError(f"Incorrect track titles or languages: {tags}")
    if tags[3].get("artist") != "Track artist" or tags[3].get("x-track-tag") != "custom value":
        raise AssertionError(f"Missing filtered metadata or explicit tag: {tags[3]}")
    if tags[2].get("artist") != "Explicit artist":
        raise AssertionError(f"Explicit tag did not override filtered metadata: {tags[2]}")
    excluded = {"label.api", "displayname", "internal.manifest", "vendor_id", "audio_description"}
    if any(excluded.intersection(tag) for tag in tags):
        raise AssertionError(f"Internal metadata leaked to container tags: {tags}")

    flags = ("default", "forced", "hearing_impaired", "visual_impaired", "comment", "original")
    expected_flags = [
        (1, 0, 0, 0, 0, 0), (1, 0, 0, 0, 0, 0), (0, 0, 1, 1, 0, 1),
        (1, 1, 1, 0, 1, 1), (0, 0, 1, 0, 0, 0), (1, 1, 0, 0, 0, 0),
    ]
    dispositions = [tuple(stream["disposition"][flag] for flag in flags) for stream in streams]
    if dispositions != expected_flags:
        raise AssertionError(f"Track disposition mismatch for {flags}: {dispositions}")
    if mux.returncode:
        raise AssertionError(f"Track-order progress check failed: {mux.stderr}")
    check_native_stream_parameters(args, folder, media, captions, source, source_caption)


def check_presentation_containers(args, folder):
    media = folder / "tracks.mp4"
    cover = folder / "path-cover.png"
    original_packets = packet_hashes(probe_tracks(args.ffprobe, media), 0)
    for mode in ("mov", "mov-timecode"):
        output = folder / f"{mode}.mov"
        subprocess.run([args.cli, "presentation-container", mode, output, media, cover], check=True, timeout=10)
        report = probe_tracks(args.ffprobe, output)
        assert report["format"]["tags"]["major_brand"] == "qt  ", report["format"]
        assert original_packets and packet_hashes(report, 0) == original_packets
        data = [stream for stream in report["streams"] if stream["codec_type"] == "data"]
        tags = {key.lower(): value for key, value in report["format"]["tags"].items()}
        if mode == "mov-timecode":
            assert [stream["codec_tag_string"] for stream in data] == ["tmcd"], data
            assert data[0]["tags"]["timecode"] == "00:00:12:03", data
            assert tags["x-presentation"] == "Private tag", tags
        else:
            assert not data and "x-presentation" not in tags, (data, tags)

    source = folder / "opus.webm"
    subprocess.run(
        [args.ffmpeg, "-v", "error", "-f", "lavfi", "-i", "sine=frequency=600:sample_rate=48000", "-t", "0.3",
         "-c:a", "opus", "-strict", "experimental", source], check=True, timeout=10,
    )
    output = folder / "webm-cover-omitted.webm"
    subprocess.run([args.cli, "presentation-container", "webm", output, source, cover], check=True, timeout=10)
    report = probe_tracks(args.ffprobe, output)
    assert b"\x42\x82\x84webm" in output.read_bytes()[:64], "WebM output DocType is missing"
    assert [stream["codec_name"] for stream in report["streams"]] == ["opus"], report["streams"]
    expected = packet_hashes(probe_tracks(args.ffprobe, source), 0)
    assert expected and packet_hashes(report, 0) == expected


def check_webm_text_roles(args, folder):
    opus = folder / "opus.webm"
    text_inputs = []
    for name, cue in (("captions", "[bell]"), ("descriptions", "A bell rings"), ("metadata", '{"bell":true}')):
        captions = folder / f"webm-{name}.vtt"
        captions.write_text(f"WEBVTT\n\n00:00:00.020 --> 00:00:00.200\n{cue}\n", encoding="utf-8")
        text_inputs.append(captions)
    output = folder / "webm-text-roles.webm"
    subprocess.run([args.cli, "webm-text", output, opus, *text_inputs], check=True, timeout=10)

    data = output.read_bytes()
    entries = ebml_child_elements(data, matroska_children(data), 0x1654AE6B)
    observed = []
    for element, start, end in entries:
        if element == 0xAE:
            fields = {kind: data[begin:finish] for kind, begin, finish in ebml_elements(data, start, end)}
            observed.append((fields[0x86], int.from_bytes(fields[0x83], "big")))
    expected = [(b"A_OPUS", 2), (b"D_WEBVTT/CAPTIONS", 0x11),
                (b"D_WEBVTT/DESCRIPTIONS", 0x21), (b"D_WEBVTT/METADATA", 0x21)]
    assert observed == expected, observed

    report = probe_tracks(args.ffprobe, output)
    assert [stream["codec_name"] for stream in report["streams"]] == ["opus", "webvtt", "webvtt", "webvtt"]
    for index, source in enumerate((opus, *text_inputs)):
        expected_hashes = packet_hashes(probe_tracks(args.ffprobe, source), 0)
        assert expected_hashes and packet_hashes(report, index) == expected_hashes, source


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", required=True)
    parser.add_argument("--ffmpeg", required=True)
    parser.add_argument("--ffprobe", required=True)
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
        for mode, status in (("gate", 0), ("cancel", 4), ("fail", 12), ("overwrite", 0),
                             ("collision", 6), ("cancel-overwrite", 4)):
            run_case(args.cli, folder, files, mode, status)
        check_cover_art(args, folder, files[0])
        check_track_metadata(args, folder)
        check_generic_attachments(args, folder, files[0])
        check_presentation_containers(args, folder)
        check_webm_text_roles(args, folder)
        check_input_group_formats(args, folder, files[0])
        check_output_naming(args, folder, files[0])
        check_prepared_cenc_key(args, folder)
        check_ready_defaults(args, folder)
        invalid = folder / "invalid-plan.mkv"
        subprocess.run([args.cli, invalid, "invalid-plan"], check=True, timeout=10)
        assert not invalid.exists() and not list(folder.glob(invalid.name + ".part.*"))
        subprocess.run(
            [args.ffmpeg, "-hide_banner", "-loglevel", "error", "-xerror", "-i",
             folder / "new-output" / "nested" / "gate.mkv",
             "-map", "0:v:0", "-f", "null", "-"],
            check=True, timeout=20,
        )
        metadata = json.loads(subprocess.run(
            [args.ffprobe, "-v", "error", "-show_format", "-show_chapters", "-of", "json",
             folder / "new-output" / "nested" / "gate.mkv"],
            check=True, capture_output=True, text=True, timeout=20,
        ).stdout)
        assert metadata["format"]["tags"]["title"] == "Probe title", metadata
        chapter, = metadata["chapters"]
        assert (chapter["id"], chapter["start_time"], chapter["end_time"], chapter["tags"]["title"]) == (
            1, "0.200000", "0.800000", "Probe chapter"
        ), metadata
        attached = json.loads(subprocess.run(
            [args.ffprobe, "-v", "error", "-select_streams", "t", "-show_streams", "-of", "json",
             str(folder / "overwrite.mkv")],
            check=True, capture_output=True, text=True, timeout=20,
        ).stdout)["streams"]
        assert [stream["tags"]["filename"] for stream in attached] == ["probe.bin"], attached


if __name__ == "__main__":
    main()
