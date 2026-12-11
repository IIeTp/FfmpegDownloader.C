"""Verify one downloader binary against four stock FFmpeg ABIs on Unix."""

import argparse
from collections import deque
import hashlib
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
from xml.etree import ElementTree


ROOT = Path(__file__).resolve().parents[1]
# The upstream release signatures were verified with the FFmpeg release key
# FCF986EA15E6E293A5644F10B4322F04D67658D8 before pinning these tarballs.
VERSIONS = {
    "6.1.7": "bda602e66efa78163a8c6d3280b984f75e680d6fe4d521761fa8d72c816e2e08",
    "7.0": "4426a94dd2c814945456600c8adfc402bee65ec14a70e8c531ec9a2cd651da7b",
    "8.0.1": "05ee0b03119b45c0bdb4df654b96802e909e0a752f72e4fe3794f487229e5a41",
    "9.0": "7f607a00dd0d28a729d5a4811205812eef01cf6ef6155025febb6f36a9062d52",
}
FIXTURE_COMPONENTS = (
    "--enable-protocol=file", "--enable-indev=lavfi",
    "--enable-filter=testsrc2,sine,format,aformat,aresample,anull,null,scale",
    "--enable-demuxer=mpegts,matroska", "--enable-muxer=mpegts,matroska",
    "--enable-decoder=mpeg2video,mp2,rawvideo,pcm_s16le,wrapped_avframe",
    "--enable-encoder=mpeg2video,mp2,wrapped_avframe",
    "--enable-parser=mpegvideo,mpegaudio",
)
FFMPEG_IMPORT = re.compile(r"lib(?:av(?:codec|device|filter|format|util)|sw(?:resample|scale)|postproc)\.")


def sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run(*arguments, cwd=ROOT, log=None):
    command = [str(argument) for argument in arguments]
    print(shlex.join(command), flush=True)
    if log is None:
        subprocess.run(command, cwd=cwd, check=True)
        return
    with log.open("a", encoding="utf-8") as output:
        print(shlex.join(command), file=output, flush=True)
        result = subprocess.run(command, cwd=cwd, stdout=output, stderr=subprocess.STDOUT)
    if result.returncode:
        with log.open(encoding="utf-8", errors="replace") as output:
            print("".join(deque(output, maxlen=100)), end="", flush=True)
        result.check_returncode()


def relocatable_linker(work, compiler, host):
    # Pass a literal $ORIGIN to the linker without shell or Make substitutions.
    rpath = ("-Wl,-rpath,@loader_path,-rpath,@loader_path/../lib" if host == "darwin"
             else "-Wl,-rpath,$ORIGIN:$ORIGIN/../lib")
    wrapper = work / "ffmpeg-link"
    wrapper.write_text(f'#!/bin/sh\nexec {shlex.quote(compiler)} "$@" {shlex.quote(rpath)}\n', encoding="utf-8")
    wrapper.chmod(0o755)
    return wrapper


def build_ffmpeg(work, version, expected, compiler, linker, jobs, host):
    name = f"ffmpeg-{version}"
    archive = work / f"{name}.tar.xz"
    source = work / name
    prefix = work / "sdk" / version
    log = work / "logs" / f"ffmpeg-{version}.log"
    if not archive.exists():
        partial = archive.with_suffix(".partial")
        run("curl", "--fail", "--silent", "--show-error", "--location", "--retry", "3",
            "--output", partial, f"https://ffmpeg.org/releases/{archive.name}", log=log)
        partial.replace(archive)
    if sha256(archive) != expected:
        raise ValueError(f"SHA-256 mismatch for {archive.name}")
    if not source.exists():
        run("tar", "-xf", archive, "-C", work, log=log)
    darwin = ("--install-name-dir=@rpath",) if host == "darwin" else ()
    run(source / "configure", f"--prefix={prefix}", f"--cc={compiler}", f"--ld={linker}",
        "--disable-autodetect", "--disable-everything", "--disable-asm", "--disable-network",
        "--disable-static", "--enable-shared", "--disable-debug", "--disable-doc", "--disable-ffplay",
        *FIXTURE_COMPONENTS, *darwin, cwd=source, log=log)
    run("make", "--silent", "-j", jobs, cwd=source, log=log)
    run("make", "--silent", "install", cwd=source, log=log)
    run(prefix / "bin/ffmpeg", "-version", log=log)
    run(prefix / "bin/ffprobe", "-version", log=log)
    return prefix


def verify_imports(work, build, host):
    if host == "darwin":
        inspector, flag, extension = "otool", "-L", "dylib"
    else:
        inspector, flag, extension = "readelf", "-d", "so"
    binaries = (build / "ffmpeg-runtime-contract", build / f"libffmpeg_downloader.{extension}")
    log = work / "logs" / "downloader-imports.txt"
    with log.open("w", encoding="utf-8") as output:
        for binary in binaries:
            print(f"SHA-256 {sha256(binary)} {binary.name}", file=output, flush=True)
            subprocess.run([inspector, flag, str(binary)], stdout=output, check=True, text=True)
    if FFMPEG_IMPORT.search(log.read_text(encoding="utf-8")):
        raise ValueError("The runtime consumer or public downloader library links FFmpeg directly")
    return binaries[1]


def stage_package(work, build, tested_library):
    package = work / "package"
    run("cmake", "--install", build, "--prefix", package, log=work / "logs" / "downloader-build.log")
    if sha256(package / "lib" / tested_library.name) != sha256(tested_library):
        raise ValueError("The installed downloader library differs from the tested library")
    for header in ("ffmpeg_downloader.h", "ffmpeg_downloader_preset.h"):
        if not (package / "include" / header).is_file():
            raise ValueError(f"The installed package is missing {header}")
    revision = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT, text=True).strip()
    (package / "SOURCE_COMMIT").write_text(revision + "\n", encoding="ascii")
    shutil.copyfile(ROOT / "docs/runtime-compatibility.md", package / "README.md")
    files = sorted(path for path in package.rglob("*") if path.is_file() and path.name != "SHA256SUMS")
    if any(FFMPEG_IMPORT.search(path.name) for path in files):
        raise ValueError("The installed package includes an FFmpeg library")
    (package / "SHA256SUMS").write_text(
        "".join(f"{sha256(path)}  {path.relative_to(package).as_posix()}\n" for path in files), encoding="ascii")


def verify_runtime_selection(work, sdk, compiler, jobs, host):
    build = work / "build"
    primary = sdk["9.0"]
    compatible = ";".join(str(sdk[version]) for version in ("6.1.7", "7.0", "8.0.1"))
    run("cmake", "-S", ROOT, "-B", build, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
        f"-DCMAKE_C_COMPILER={compiler}", "-DBUILD_TESTING=ON",
        "-DFMD_BUILD_CURL_TESTS=OFF", "-DFMD_BUILD_MANIFEST_ADAPTER=OFF",
        f"-DFMD_FFMPEG_ROOT={primary}", f"-DFMD_FFMPEG_COMPAT_ROOTS={compatible}",
        f"-DFMD_FFMPEG_TEST_LIBRARY_DIR={primary / 'lib'}", f"-DFMD_FFMPEG_TEST_RUNTIME_DIRS={compatible}",
        "-DFMD_FFMPEG_TEST_STAGE_RUNTIME=ON",
        f"-DFFMPEG_EXECUTABLE={primary / 'bin/ffmpeg'}", f"-DFFPROBE_EXECUTABLE={primary / 'bin/ffprobe'}",
        log=work / "logs" / "downloader-build.log")
    run("cmake", "--build", build, "--target", "ffmpeg-runtime-contract", "--parallel", jobs,
        log=work / "logs" / "downloader-build.log")
    tested_library = verify_imports(work, build, host)
    junit = work / "logs" / "runtime-selection.xml"
    ctest_log = work / "logs" / "runtime-selection.log"
    run("ctest", "--test-dir", build, "--verbose", "--no-tests=error", "--output-junit", junit,
        "-R", "^ffmpeg-runtime-(contract|compat-[0-9]+)$", log=ctest_log)
    cases = ElementTree.parse(junit).findall(".//testcase")
    if len(cases) != len(sdk) or any(case.get("status") != "run" for case in cases):
        raise ValueError(f"Expected a completed runtime contract for each of {', '.join(sdk)}")
    consumer_hash = sha256(build / "ffmpeg-runtime-contract")
    library_hash = sha256(tested_library)
    for case in cases:
        output = case.findtext("system-out", default="")
        if (f"Contract executable SHA-256 {consumer_hash} loaded" not in output or
                f"Downloader library SHA-256 {library_hash}" not in output):
            raise ValueError(f"{case.get('name')} did not verify the build's consumer and downloader")
    print(ctest_log.read_text(encoding="utf-8"), end="", flush=True)
    stage_package(work, build, tested_library)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--cc", required=True)
    args = parser.parse_args()
    if sys.platform not in ("linux", "darwin"):
        parser.error("The Unix compatibility run requires Linux or macOS")
    compiler = shutil.which(args.cc)
    if compiler is None:
        parser.error(f"Could not find compiler {args.cc}")
    work = args.work.resolve()
    (work / "logs").mkdir(parents=True, exist_ok=True)
    jobs = min(os.cpu_count() or 1, 8)
    linker = relocatable_linker(work, compiler, sys.platform)
    sdk = {version: build_ffmpeg(work, version, checksum, compiler, linker, jobs, sys.platform)
           for version, checksum in VERSIONS.items()}
    verify_runtime_selection(work, sdk, compiler, jobs, sys.platform)


if __name__ == "__main__":
    main()
