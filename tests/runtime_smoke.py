"""Select an isolated FFmpeg runtime through the public API and remux a TS."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile


def library_pattern(library):
    if os.name == "nt":
        return rf"{library}-[0-9]+\.dll"
    if sys.platform == "darwin":
        return rf"lib{library}\.[0-9]+\.dylib"
    return rf"lib{library}\.so\.[0-9]+"


def runtime_libraries(source):
    required = ("avformat", "avcodec", "avutil")
    if os.name == "nt":
        libraries = sorted(path for path in source.iterdir() if path.is_file() and path.suffix.lower() == ".dll")
    else:
        optional = ("avdevice", "avfilter", "postproc", "swresample", "swscale")
        pattern = re.compile("|".join(library_pattern(library) for library in (*required, *optional)))
        libraries = sorted(path for path in source.iterdir() if path.is_file() and pattern.fullmatch(path.name))
    names = []
    for library in required:
        matches = [path for path in libraries if re.fullmatch(library_pattern(library), path.name, re.IGNORECASE)]
        if len(matches) != 1:
            raise AssertionError(f"Expected one major-versioned {library} library in {source}, found {matches}")
        names.append(matches[0].name)
    return libraries, names


def link_or_copy(source, destination):
    try:
        os.link(source, destination)
    except OSError:
        shutil.copyfile(source, destination)


def stage_runtime(source, selected, alternate, incomplete, copy_runtime):
    libraries, names = runtime_libraries(source)
    stage_selected = os.name == "nt" or copy_runtime
    if stage_selected:
        selected.mkdir()
    else:
        selected.symlink_to(source, target_is_directory=True)
    alternate.mkdir()
    incomplete.mkdir()
    for library in libraries:
        staged = selected / library.name
        if stage_selected:
            shutil.copyfile(library, staged)
        if os.name == "nt":
            link_or_copy(staged, alternate / library.name)
        else:
            shutil.copyfile(staged, alternate / library.name)
    shutil.copyfile(selected / names[-1], incomplete / names[-1])
    return names


def rejected_runtimes(options, folder, selected, modules):
    arguments = []
    if options.incompatible_runtime_dir is not None:
        libraries, names = runtime_libraries(options.incompatible_runtime_dir)
        directory = folder / "Несовместимый runtime"
        directory.mkdir()
        for library in libraries:
            link_or_copy(library, directory / library.name)
        arguments.extend((directory, *names))
    if options.mixed_runtime_dir is not None:
        _, donor = runtime_libraries(options.mixed_runtime_dir)
        if donor[1].casefold() == modules[1].casefold():
            raise AssertionError("Mixed runtime fixture requires a different avcodec major")
        directory = folder / "Смешанный runtime"
        directory.mkdir()
        for library in selected.iterdir():
            if library.name.casefold() != modules[1].casefold():
                link_or_copy(library, directory / library.name)
        link_or_copy(options.mixed_runtime_dir / donor[1], directory / donor[1])
        arguments.extend((directory, modules[0], donor[1], modules[2]))
    return arguments


def packet_hashes(ffprobe, path, stream):
    probe = subprocess.run(
        [ffprobe, "-v", "error", "-select_streams", stream, "-show_packets", "-show_data_hash", "sha256",
         "-of", "json", path], check=True, capture_output=True, timeout=20,
    )
    return [packet["data_hash"] for packet in json.loads(probe.stdout)["packets"]]


def create_fixture(ffmpeg, input_path):
    subprocess.run(
        [ffmpeg, "-v", "error", "-nostdin", "-f", "lavfi", "-i", "testsrc2=size=128x72:rate=25",
         "-f", "lavfi", "-i", "sine=frequency=600:sample_rate=48000", "-t", "0.48",
         "-c:v", "mpeg2video", "-g", "6", "-bf", "0", "-threads:v", "1", "-c:a", "mp2", "-f", "mpegts", input_path],
        check=True, timeout=20,
    )


def check_fixture(ffprobe, input_path, output_path):
    if not output_path.is_file() or list(output_path.parent.glob(output_path.name + ".part.*")):
        raise AssertionError("Runtime fixture did not publish a clean MKV output")
    for stream in ("v:0", "a:0"):
        original = packet_hashes(ffprobe, input_path, stream)
        if not original or packet_hashes(ffprobe, output_path, stream) != original:
            raise AssertionError(f"The runtime-selected remux changed packet bytes for {stream}")
    probe = subprocess.run(
        [ffprobe, "-v", "error", "-show_streams", "-show_chapters", "-of", "json", output_path],
        check=True, capture_output=True, timeout=20,
    )
    metadata = json.loads(probe.stdout)
    tracks = [(stream["codec_type"], stream["tags"]["title"]) for stream in metadata["streams"]]
    if tracks != [("video", "Runtime video"), ("audio", "Runtime audio")]:
        raise AssertionError(f"Unexpected stream order or titles: {tracks}")
    if [chapter["tags"]["title"] for chapter in metadata["chapters"]] != ["Runtime chapter"]:
        raise AssertionError("The runtime-selected mux lost the chapter")


def exercise(options, folder):
    selected = folder / "Библиотеки FFmpeg"
    alternate = folder / "Другой runtime"
    incomplete = folder / "Неполный runtime"
    absent = folder / "Отсутствующий runtime"
    modules = stage_runtime(options.runtime_dir, selected, alternate, incomplete, options.stage_runtime)
    rejected = rejected_runtimes(options, folder, selected, modules)

    runner_directory = folder / "Runner"
    runner_directory.mkdir()
    runner = runner_directory / options.cli.name
    shutil.copy2(options.cli, runner)
    if options.downloader_library is not None:
        shutil.copyfile(options.downloader_library, runner_directory / options.downloader_library.name)
    media = folder / "Исходное видео.ts"
    output = folder / "Готовое видео.mkv"
    create_fixture(options.ffmpeg, media)

    isolated_env = dict(os.environ)
    for name in ("FFMPEG_ROOT", "FFMPEG_RUNTIME_ROOT", "FMD_TEST_FFMPEG_DIR", "LD_LIBRARY_PATH", "LD_PRELOAD",
                 "LD_AUDIT", "DYLD_LIBRARY_PATH", "DYLD_FALLBACK_LIBRARY_PATH", "DYLD_INSERT_LIBRARIES"):
        isolated_env.pop(name, None)
    isolated_env["PATH"] = str(options.sanitizer_dir) if options.sanitizer_dir is not None else ""
    subprocess.run([runner, selected, absent, incomplete, alternate, output, media, *modules, *rejected],
                   cwd=runner_directory, env=isolated_env, check=True, timeout=30)
    check_fixture(options.ffprobe, media, output)
    print(f"Contract executable SHA-256 {hashlib.sha256(runner.read_bytes()).hexdigest()} loaded {', '.join(modules)}")
    if options.downloader_library is not None:
        print(f"Downloader library SHA-256 {hashlib.sha256(options.downloader_library.read_bytes()).hexdigest()}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--runtime-dir", type=Path, required=True)
    parser.add_argument("--ffmpeg", type=Path, required=True)
    parser.add_argument("--ffprobe", type=Path, required=True)
    parser.add_argument("--downloader-library", "--downloader-dll", type=Path)
    parser.add_argument("--incompatible-runtime-dir", type=Path, help="FFmpeg library set expected to be rejected")
    parser.add_argument("--mixed-runtime-dir", type=Path, help="FFmpeg library set with a different avcodec major")
    parser.add_argument("--sanitizer-dir", type=Path)
    parser.add_argument("--stage-runtime", action="store_true", help="Copy a relocatable Unix runtime into the fixture")
    options = parser.parse_args()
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
