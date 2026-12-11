"""Load a DLL-only FFmpeg runtime through the public Windows API and remux a TS."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile


def runtime_dlls(source):
    dlls = sorted(path for path in source.iterdir() if path.is_file() and path.suffix.lower() == ".dll")
    names = []
    for library in ("avformat", "avcodec", "avutil"):
        matches = [path for path in dlls if re.fullmatch(rf"{library}-[0-9]+\.dll", path.name, re.IGNORECASE)]
        if len(matches) != 1:
            raise AssertionError(f"Expected one versioned {library} DLL in {source}, found {matches}")
        names.append(matches[0].name)
    return dlls, names


def link_or_copy(source, destination):
    try:
        os.link(source, destination)
    except OSError:
        shutil.copyfile(source, destination)


def stage_runtime(source, selected, alternate, incomplete):
    dlls, names = runtime_dlls(source)
    for directory in (selected, alternate, incomplete):
        directory.mkdir()
    for dll in dlls:
        staged = selected / dll.name
        shutil.copyfile(dll, staged)
        link_or_copy(staged, alternate / dll.name)
    shutil.copyfile(selected / names[-1], incomplete / names[-1])
    return names


def rejected_runtimes(options, folder, selected, modules):
    arguments = []
    if options.incompatible_runtime_dir is not None:
        dlls, names = runtime_dlls(options.incompatible_runtime_dir)
        directory = folder / "Несовместимый runtime"
        directory.mkdir()
        for dll in dlls:
            link_or_copy(dll, directory / dll.name)
        arguments.extend((directory, *names))
    if options.mixed_runtime_dir is not None:
        _, donor = runtime_dlls(options.mixed_runtime_dir)
        if donor[1].casefold() == modules[1].casefold():
            raise AssertionError("Mixed runtime fixture requires a different avcodec DLL major")
        directory = folder / "Смешанный runtime"
        directory.mkdir()
        for dll in selected.iterdir():
            if dll.name.casefold() != modules[1].casefold():
                link_or_copy(dll, directory / dll.name)
        link_or_copy(options.mixed_runtime_dir / donor[1], directory / donor[1])
        arguments.extend((directory, modules[0], donor[1], modules[2]))
    return arguments


def packet_hashes(ffprobe, path, stream):
    probe = subprocess.run(
        [ffprobe, "-v", "error", "-select_streams", stream, "-show_packets", "-show_data_hash", "sha256",
         "-of", "json", path], check=True, capture_output=True, timeout=20,
    )
    return [packet["data_hash"] for packet in json.loads(probe.stdout)["packets"]]


def exercise(options, folder):
    selected = folder / "Библиотеки FFmpeg"
    alternate = folder / "Другой runtime"
    incomplete = folder / "Неполный runtime"
    absent = folder / "Отсутствующий runtime"
    modules = stage_runtime(options.runtime_dir, selected, alternate, incomplete)
    rejected = rejected_runtimes(options, folder, selected, modules)

    runner_directory = folder / "Runner"
    runner_directory.mkdir()
    runner = runner_directory / "runtime-contract.exe"
    shutil.copyfile(options.cli, runner)
    if options.downloader_dll is not None:
        shutil.copyfile(options.downloader_dll, runner_directory / options.downloader_dll.name)
    media = folder / "Исходное видео.ts"
    output = folder / "Готовое видео.mkv"
    subprocess.run(
        [options.ffmpeg, "-v", "error", "-nostdin", "-f", "lavfi", "-i", "testsrc2=size=128x72:rate=25",
         "-f", "lavfi", "-i", "sine=frequency=600:sample_rate=48000", "-t", "0.48",
         "-c:v", "mpeg2video", "-g", "6", "-bf", "0", "-threads:v", "1", "-c:a", "mp2", "-f", "mpegts", media],
        check=True, timeout=20,
    )

    isolated_env = dict(os.environ)
    for name in ("FFMPEG_ROOT", "FFMPEG_RUNTIME_ROOT"):
        isolated_env.pop(name, None)
    isolated_env["PATH"] = str(options.sanitizer_dir) if options.sanitizer_dir is not None else ""
    subprocess.run([runner, selected, absent, incomplete, alternate, output, media, *modules, *rejected],
                   cwd=runner_directory, env=isolated_env, check=True, timeout=30)
    if not output.is_file() or list(folder.glob(output.name + ".part.*")):
        raise AssertionError("Runtime fixture did not publish a clean MKV output")
    for stream in ("v:0", "a:0"):
        original = packet_hashes(options.ffprobe, media, stream)
        if not original or packet_hashes(options.ffprobe, output, stream) != original:
            raise AssertionError(f"The runtime-selected remux changed packet bytes for {stream}")
    probe = subprocess.run(
        [options.ffprobe, "-v", "error", "-show_streams", "-show_chapters", "-of", "json", output],
        check=True, capture_output=True, timeout=20,
    )
    metadata = json.loads(probe.stdout)
    tracks = [(stream["codec_type"], stream["tags"]["title"]) for stream in metadata["streams"]]
    if tracks != [("video", "Runtime video"), ("audio", "Runtime audio")]:
        raise AssertionError(f"Unexpected stream order or titles: {tracks}")
    if [chapter["tags"]["title"] for chapter in metadata["chapters"]] != ["Runtime chapter"]:
        raise AssertionError("The runtime-selected mux lost the chapter")
    print(f"Contract executable SHA-256 {hashlib.sha256(runner.read_bytes()).hexdigest()} loaded {', '.join(modules)}")
    if options.downloader_dll is not None:
        print(f"Downloader DLL SHA-256 {hashlib.sha256(options.downloader_dll.read_bytes()).hexdigest()}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--runtime-dir", type=Path, required=True)
    parser.add_argument("--ffmpeg", type=Path, required=True)
    parser.add_argument("--ffprobe", type=Path, required=True)
    parser.add_argument("--downloader-dll", type=Path)
    parser.add_argument("--incompatible-runtime-dir", type=Path, help="Complete FFmpeg DLL set expected to be rejected")
    parser.add_argument("--mixed-runtime-dir", type=Path, help="FFmpeg DLL set with a different avcodec major for a mixed fixture")
    parser.add_argument("--sanitizer-dir", type=Path)
    options = parser.parse_args()
    if os.name != "nt":
        parser.error("The runtime loader contract requires Windows")
    for argument in ("cli", "runtime_dir", "ffmpeg", "ffprobe", "incompatible_runtime_dir", "mixed_runtime_dir"):
        value = getattr(options, argument)
        if value is not None:
            setattr(options, argument, value.resolve(strict=True))
    artifacts = Path(__file__).resolve().parents[1] / "_artifacts"
    artifacts.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="ffmpeg-runtime-", dir=artifacts) as temporary:
        exercise(options, Path(temporary))


if __name__ == "__main__":
    main()
