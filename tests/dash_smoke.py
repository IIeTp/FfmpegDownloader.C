"""Verify generated, unencrypted DASH over localhost against an FFmpeg remux."""

import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
import re
import struct
import tempfile
import threading

from smoke import compare_remux, run


def boxes(data):
    offset = 0
    while offset < len(data):
        size, kind = struct.unpack_from(">I4s", data, offset)
        if size < 8 or offset + size > len(data):
            raise AssertionError("Unexpected box size in generated MP4 fixture")
        yield kind, offset, offset + size
        offset += size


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
        "-movflags", "+empty_moov+default_base_moof", audio,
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
        </AdaptationSet>
        <AdaptationSet mimeType="audio/mp4">
          <Representation id="ranged" bandwidth="64000">
            <BaseURL>a.m4a</BaseURL>
            <SegmentList>
              <Initialization range="0-{audio_boundaries[0] - 1}"/>
              {audio_rows}
            </SegmentList>
          </Representation>
        </AdaptationSet>
      </Period>
    </MPD>"""
    routes = {
        "/asset/static.mpd": static.encode(),
        "/asset/live.mpd": static.replace('type="static"', 'type="dynamic"').encode(),
        "/asset/protected.mpd": static.replace(
            '<Representation id="templated" bandwidth="10000">',
            '<Representation id="templated" bandwidth="10000">'
            '<ContentProtection schemeIdUri="urn:mpeg:dash:mp4protection:2011" value="cenc"/>',
        ).encode(),
        "/asset/content/v/templated-init.mp4": video[:index_start],
        "/asset/content/v/indexed.mp4": video,
        "/asset/content/a.m4a": audio,
    }
    for ordinal, (start, end) in enumerate(zip(video_fragments, video_fragments[1:] + [len(video)])):
        fragment = video[start:end]
        routes[f"/asset/content/v/{7 + ordinal:03d}-{4 * ordinal}.m4s"] = fragment
        routes[f"/asset/content/v/{7 + ordinal:03d}.m4s"] = fragment
    return routes


def check_dash(options, folder):
    video, audio, reference = make_sources(options.ffmpeg, folder)
    routes = make_routes(video, audio)
    ranged_paths = {"/asset/content/v/indexed.mp4", "/asset/content/a.m4a"}
    requested_media = []

    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):
            body = routes.get(self.path)
            if body is None:
                self.send_error(404)
                return
            range_header = self.headers.get("Range")
            if not self.path.endswith(".mpd"):
                requested_media.append(self.path)
            if range_header is None:
                if self.path in ranged_paths:
                    self.send_error(416)
                    return
                self.send_response(200)
            else:
                match = re.fullmatch(r"bytes=(\d+)-(\d+)", range_header)
                if match is None:
                    self.send_error(416)
                    return
                first, last = map(int, match.groups())
                if not 0 <= first <= last < len(body):
                    self.send_error(416)
                    return
                self.send_response(206)
                self.send_header("Content-Range", f"bytes {first}-{last}/{len(body)}")
                body = body[first:last + 1]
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
            for video_id in ("templated", "numbered", "indexed"):
                output = folder / f"{video_id}.mkv"
                run(
                    options.cli, output, "--dash", f"{base_url}/static.mpd",
                    "--video-id", video_id, "--audio-id", "ranged", env=env,
                )
                compare_remux(options.ffprobe, output, reference)
            media_count = len(requested_media)
            for manifest in ("live", "protected"):
                output = folder / f"{manifest}.mkv"
                run(options.cli, output, "--dash", f"{base_url}/{manifest}.mpd", env=env, expect_success=False)
                if output.exists() or len(requested_media) != media_count:
                    raise AssertionError(f"Unsupported {manifest} manifest reached media download or output")
        finally:
            server.shutdown()
            thread.join()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True, help="Path to ffmpeg-downloader")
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
