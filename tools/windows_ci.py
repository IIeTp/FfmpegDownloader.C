"""Build and verify a Windows release with matching FFmpeg runtimes."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
from urllib.request import urlopen
from zipfile import ZipFile, ZipInfo

from unix_runtime_ci import VERSIONS
from windows_ffmpeg_sdk import TOOLCHAIN_SHA256


ROOT = Path(__file__).resolve().parents[1]
GITHUB = "https://github.com"
GYAN = f"{GITHUB}/GyanD/codexffmpeg/releases/download"
GYAN_RELEASES = {
    # 6.1, 7.0 and 7.1 use the SHA-256 from the WinGet Gyan.FFmpeg.Shared manifests.
    "6.1": "96853af6526ff3366b03f0e4e60b14fa35ad11feb28c84c918d33dabc597917b",
    "7.0": "944fb604a062dc5439fa4b8aa6369947378b3254239c79c38e361420cae14298",
    "7.1": "fedf38dbdd00fa189da06afb0abba69a19312412e05fa2e8e89b3c06aafebcdc",
    "8.0.1": "e4a40b46e3a3f3e5f2ed28352bd1fd6c733ae3808a8743682ef7f0d4e20c7d51",
    "9.0": "18c9aa44ae38749eb59596ff5a0474144cafe20726001123956cd7e6f5c6af35",
    "9.1": "d010a19b78d5eae62dca8d4c7f195acd56dae8ed6fb85f72821edd9437da2898",
}
ARCHIVES = {
    "llvm": (f"{GITHUB}/mstorsjo/llvm-mingw/releases/download/20260922/llvm-mingw-20260922-ucrt-x86_64.zip",
             "e3ad77d117a4bea19a7a3b333341824d79a5a371004a10e25b8504e7b3047666"),
    "cmake": (f"{GITHUB}/Kitware/CMake/releases/download/v4.4.3/cmake-4.4.3-windows-x86_64.zip",
              "4d52ebab7193a698651639ed80d8d04fd903358843572cf44c7fd234cb7c26ab"),
    "ninja": (f"{GITHUB}/ninja-build/ninja/releases/download/v1.13.2/ninja-win.zip",
              "07fc8261b42b20e71d1720b39068c2e14ffcee6396b76fb7a795fb460b78dc65"),
    "curl": ("https://curl.se/windows/dl-8.24.0_1/curl-8.24.0_1-win64-mingw.zip",
             "12ebcfb9d525207a0857bebbaa06e7d5864cce0c862ea8b26aaa58ee70698d4a"),
    "8.1.4": (f"{GITHUB}/FFmpeg-Builds/FFmpeg-Builds/releases/download/autobuild-2026-12-03-12-48/"
              "ffmpeg-n8.1.4-win64-lgpl-shared-8.1.zip",
              "9b5b520180e6b356a4b8d56ec350fb48d6bb648caaedc5a156dfdbba8a0b5f1f"),
    **{version: (f"{GYAN}/{version}/ffmpeg-{version}-full_build-shared.zip", checksum)
       for version, checksum in GYAN_RELEASES.items()},
}
MPD_REVISION = "66e203f41c2c76d57342cfe36c842a6cb5f87368"
COMPAT_SDKS = ("6.1", "7.0", "8.0.1")
RUNTIMES = ("6.1", "7.0", "7.1", "8.0.1", "8.1.4", "9.0", "9.1")
WINDOWS_TARGETS = {
    "x64": ("x86_64", 0x8664),
    "arm64": ("aarch64", 0xaa64),
    "x86": ("i686", 0x014c),
}
ARM64_LLVM = (f"{GITHUB}/mstorsjo/llvm-mingw/releases/download/20260922/llvm-mingw-20260922-ucrt-aarch64.zip",
              "a317514a7a63badd692032c0c2b8e165f630bbaebbe7a3254348051f43a64949")


def sha256(path):
    with path.open("rb") as file:
        return hashlib.file_digest(file, "sha256").hexdigest()


def fetch_sdk(work, name, url, expected):
    archive = work / "downloads" / url.rsplit("/", 1)[-1]
    if not archive.exists():
        partial = archive.with_suffix(".partial")
        with urlopen(url, timeout=60) as response, partial.open("wb") as file:
            shutil.copyfileobj(response, file, 1024 * 1024)
        partial.replace(archive)
    if sha256(archive) != expected:
        raise ValueError(f"SHA-256 mismatch for {archive.name}")
    destination = work / "sdk" / name
    with ZipFile(archive) as package:
        package.extractall(destination)
    print(f"Verified {archive.name}", flush=True)
    return destination if name == "ninja" else destination / archive.stem


def run(*arguments, capture=False, cwd=ROOT):
    command = [str(argument) for argument in arguments]
    print(subprocess.list2cmdline(command), flush=True)
    return subprocess.run(command, cwd=cwd, check=True, text=True, capture_output=capture).stdout


def require_pe_machine(path, architecture):
    with path.open("rb") as binary:
        header = binary.read(64)
        if len(header) != 64 or not header.startswith(b"MZ"):
            raise ValueError(f"Not a PE binary: {path}")
        binary.seek(struct.unpack_from("<I", header, 60)[0])
        signature, machine = struct.unpack("<4sH", binary.read(6))
        if signature != b"PE\0\0" or machine != WINDOWS_TARGETS[architecture][1]:
            raise ValueError(f"Unexpected PE machine for {path}: {machine:#06x} (expected {architecture})")


def package_release(work, cmake, build, llvm_bin, architecture, info):
    stage = work / "package"
    dist = work / "dist"
    dist.mkdir(exist_ok=True)
    run(cmake, "--install", build, "--prefix", stage)
    dll = stage / "bin/ffmpeg_downloader.dll"
    require_pe_machine(dll, architecture)
    imports = run(llvm_bin / "llvm-readobj.exe", "--coff-imports", dll, capture=True)
    (work / "dll-imports.txt").write_text(imports, encoding="utf-8")
    if re.search(r"^\s*Name: (?:avcodec|avformat|avutil|swresample|libcurl|mpdparser)", imports, re.M | re.I):
        raise ValueError("The distributed DLL has a direct dependency on FFmpeg, curl or MPDParser.C")

    gnu_lib = stage / "lib/libffmpeg_downloader_import.dll.a"
    msvc_lib = stage / "lib/ffmpeg_downloader.lib"
    definition = work / "import.def"
    exports = (ROOT / "src/ffmpeg_downloader.def").read_text(encoding="utf-8")
    definition.write_text(f"LIBRARY {dll.name}\n{exports}", encoding="utf-8", newline="\n")
    run(llvm_bin / "llvm-lib.exe", f"/def:{definition}", f"/machine:{architecture}", f"/out:{msvc_lib}")
    docs = {"README.md": "docs/runtime-compatibility.md",
            "docs/matroska-mux-options.md": "docs/matroska-mux-options.md"}
    files = {
        "bin/ffmpeg_downloader.dll": dll.read_bytes(),
        "lib/libffmpeg_downloader_import.dll.a": gnu_lib.read_bytes(),
        "lib/ffmpeg_downloader.lib": msvc_lib.read_bytes(),
        "THIRD-PARTY-NOTICES.txt": (stage / "THIRD-PARTY-NOTICES.txt").read_bytes(),
        **{f"include/{name}": (stage / "include" / name).read_bytes()
           for name in ("ffmpeg_downloader.h", "ffmpeg_downloader_preset.h")},
        **{name: (ROOT / source).read_text(encoding="utf-8").encode() for name, source in docs.items()},
        "BUILD-INFO.json": (json.dumps({
            "source_commit": run("git", "rev-parse", "HEAD", capture=True).strip(),
            "architecture": architecture,
            **info,
        }, indent=2, sort_keys=True) + "\n").encode(),
    }
    files["SHA256SUMS"] = "".join(f"{hashlib.sha256(data).hexdigest()}  {name}\n"
                                 for name, data in sorted(files.items())).encode()
    archive = dist / f"FfmpegDownloader.C-win-{architecture}.zip"
    with ZipFile(archive, "w") as package:
        for name, data in sorted(files.items()):
            package.writestr(ZipInfo(name), data)
    (dist / (archive.name + ".sha256")).write_text(f"{sha256(archive)}  {archive.name}\n", encoding="ascii", newline="\n")
    return archive


def verify_package(work, archive, compiler, sdk, versions, architecture):
    installed = work / "installed"
    with ZipFile(archive) as package:
        package.extractall(installed)
    for entry in (installed / "SHA256SUMS").read_text().splitlines():
        expected, name = entry.split("  ", 1)
        if sha256(installed / name) != expected:
            raise ValueError(f"Invalid packaged SHA-256 for {name}")
    consumer = installed / "runtime-consumer.exe"
    run(compiler, "-std=c23", "-O2", "-Wall", "-Wextra", "-Werror", "-pedantic-errors", "-municode",
        "-I", installed / "include", ROOT / "tests/ffmpeg_runtime_contract.c",
        installed / "lib/ffmpeg_downloader.lib", "-o", consumer)
    require_pe_machine(consumer, architecture)
    for version in versions:
        runtime = sdk[version] / "bin"
        print(f"Testing packaged consumer with stock FFmpeg {version}", flush=True)
        run(sys.executable, "-B", ROOT / "tests/runtime_smoke.py", "--cli", consumer,
            "--downloader-dll", installed / "bin/ffmpeg_downloader.dll", "--runtime-dir", runtime,
            "--ffmpeg", runtime / "ffmpeg.exe", "--ffprobe", runtime / "ffprobe.exe")


def describe_archives(archives):
    return {name: {"url": url, "sha256": checksum} for name, (url, checksum) in archives.items()}


def verify_ffmpeg_sdk(root, architecture):
    sums = root / "SHA256SUMS"
    checksums = {name: expected for expected, name in
                 (line.split("  ", 1) for line in sums.read_text(encoding="ascii").splitlines())}
    files = {path.relative_to(root).as_posix(): path for path in root.rglob("*") if path.is_file() and path != sums}
    if files.keys() != checksums.keys() or any(sha256(path) != checksums[name] for name, path in files.items()):
        raise ValueError(f"Invalid FFmpeg SDK checksums in {root}")
    source = json.loads((root / "SOURCE.json").read_text(encoding="ascii"))
    revision = run("git", "rev-parse", "HEAD", capture=True).strip()
    if source != {"source_commit": revision, "architecture": architecture,
                  "toolchain_sha256": TOOLCHAIN_SHA256, "ffmpeg": VERSIONS}:
        raise ValueError(f"Unexpected source or architecture in {root}")
    sdk = {version: root / version for version in VERSIONS}
    for version, prefix in sdk.items():
        runtime = prefix / "bin"
        for binary in (runtime / "ffmpeg.exe", runtime / "ffprobe.exe", *runtime.glob("*.dll")):
            require_pe_machine(binary, architecture)
        if not (prefix / "include/libavformat/avformat.h").is_file():
            raise ValueError(f"Missing FFmpeg {version} headers")
    return sdk, source


def build_alt_release(work, ffmpeg_sdk_root, architecture):
    sdk, source = verify_ffmpeg_sdk(ffmpeg_sdk_root, architecture)
    versions = tuple(VERSIONS)
    archives = {name: ARCHIVES[name] for name in ("llvm", "cmake", "ninja")}
    if architecture == "arm64":
        archives["llvm"] = ARM64_LLVM
    (work / "downloads").mkdir(parents=True, exist_ok=True)
    with ThreadPoolExecutor(max_workers=3) as pool:
        futures = {name: pool.submit(fetch_sdk, work, name, *archive) for name, archive in archives.items()}
        tools = {name: task.result() for name, task in futures.items()}
    llvm_bin = tools["llvm"] / "bin"
    cmake = tools["cmake"] / "bin/cmake.exe"
    ctest = tools["cmake"] / "bin/ctest.exe"
    compiler = llvm_bin / f"{WINDOWS_TARGETS[architecture][0]}-w64-mingw32-clang.exe"
    build = work / "build"
    primary = sdk["9.0"]
    compatible = ";".join(sdk[version].as_posix() for version in versions if version != "9.0")
    run(cmake, "-S", ROOT, "-B", build, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
        f"-DCMAKE_MAKE_PROGRAM={tools['ninja'] / 'ninja.exe'}", f"-DCMAKE_C_COMPILER={compiler}",
        "-DCMAKE_SHARED_LINKER_FLAGS=-Wl,--no-insert-timestamp", "-DBUILD_TESTING=ON",
        "-DFMD_BUILD_SHARED_LIBRARY=ON", "-DFMD_BUILD_MANIFEST_ADAPTER=ON", "-DFMD_BUILD_CURL_TESTS=OFF",
        f"-DPython3_EXECUTABLE={sys.executable}", f"-DFMD_FFMPEG_ROOT={primary}",
        f"-DFMD_FFMPEG_COMPAT_ROOTS={compatible}",
        f"-DFFMPEG_EXECUTABLE={primary / 'bin/ffmpeg.exe'}", f"-DFFPROBE_EXECUTABLE={primary / 'bin/ffprobe.exe'}")
    run(cmake, "--build", build)
    # These SDKs contain the runtime fixture codecs. The larger core fixture
    # also needs external MP3 encoding and runs in the x64 job.
    run(ctest, "--test-dir", build, "--output-on-failure", "--no-tests=error", "-R",
        "^(scheduler|retry|naming|preset|manifest)-contract$")
    archive = package_release(work, cmake, build, llvm_bin, architecture, {
        "ffmpeg_baselines": versions, "ffmpeg_runtime_tests": versions,
        "archives": describe_archives(archives), "ffmpeg_sdk": source,
    })
    verify_package(work, archive, compiler, sdk, versions, architecture)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work", type=Path, default=ROOT / "_artifacts/ci-windows")
    parser.add_argument("--architecture", choices=WINDOWS_TARGETS, default="x64")
    parser.add_argument("--ffmpeg-sdk-root", type=Path, help="Cross-built FFmpeg SDKs from this revision")
    args = parser.parse_args()
    if sys.platform != "win32":
        parser.error("Windows verification requires a Windows runner")
    work = args.work.resolve()
    if args.architecture != "x64":
        if args.ffmpeg_sdk_root is None:
            parser.error("--ffmpeg-sdk-root is required for x86 and ARM64")
        build_alt_release(work, args.ffmpeg_sdk_root.resolve(), args.architecture)
        return
    if args.ffmpeg_sdk_root is not None:
        parser.error("The x64 job uses its pinned FFmpeg SDK archives")
    mpd_source = work / "mpd-source"
    revision = run("git", "rev-parse", "HEAD", cwd=mpd_source, capture=True).strip()
    if revision != MPD_REVISION:
        raise ValueError(f"Check out MPDParser.C at {MPD_REVISION} in {mpd_source}")
    (work / "downloads").mkdir(parents=True, exist_ok=True)
    with ThreadPoolExecutor(max_workers=4) as pool:
        futures = {name: pool.submit(fetch_sdk, work, name, *source) for name, source in ARCHIVES.items()}
        sdk = {name: task.result() for name, task in futures.items()}

    llvm_bin = sdk["llvm"] / "bin"
    cmake = sdk["cmake"] / "bin/cmake.exe"
    ctest = sdk["cmake"] / "bin/ctest.exe"
    compiler = llvm_bin / "x86_64-w64-mingw32-clang.exe"
    mpd_headers = mpd_source / "native/MPDParser.C"
    mpd_bin = work / "mpd-bin"
    # This LLVM-MinGW archive ships the LLD driver under its GNU linker name.
    if not (llvm_bin / "lld-link.exe").exists():
        shutil.copyfile(llvm_bin / "ld.lld.exe", llvm_bin / "lld-link.exe")
    run("pwsh", "-NoProfile", "-File", mpd_headers / "Build-Native.ps1",
        "-LlvmBin", llvm_bin, "-OutputDirectory", mpd_bin)
    build = work / "build"
    primary = sdk["9.0"]
    compatible = ";".join(sdk[version].as_posix() for version in COMPAT_SDKS)
    run(cmake, "-S", ROOT, "-B", build, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
        f"-DCMAKE_MAKE_PROGRAM={sdk['ninja'] / 'ninja.exe'}", f"-DCMAKE_C_COMPILER={compiler}",
        "-DCMAKE_SHARED_LINKER_FLAGS=-Wl,--no-insert-timestamp", "-DBUILD_TESTING=ON",
        "-DFMD_BUILD_SHARED_LIBRARY=ON", "-DFMD_BUILD_MANIFEST_ADAPTER=ON", "-DFMD_BUILD_CURL_TESTS=ON",
        f"-DPython3_EXECUTABLE={sys.executable}", f"-DFMD_FFMPEG_ROOT={primary}",
        f"-DFMD_FFMPEG_COMPAT_ROOTS={compatible}",
        f"-DFFMPEG_EXECUTABLE={primary / 'bin/ffmpeg.exe'}", f"-DFFPROBE_EXECUTABLE={primary / 'bin/ffprobe.exe'}",
        f"-DFMD_CURL_ROOT={sdk['curl']}", f"-DFMD_CURL_LIBRARY={sdk['curl'] / 'lib/libcurl.dll.a'}",
        f"-DFMD_MPD_INCLUDE={mpd_headers}", f"-DFMD_MPD_LIBRARY={mpd_bin / 'mpdparser.lib'}",
        f"-DFMD_MPD_RUNTIME_DIR={mpd_bin}")
    run(cmake, "--build", build)
    run(ctest, "--test-dir", build, "--output-on-failure", "--no-tests=error")
    archive = package_release(work, cmake, build, llvm_bin, "x64", {
        "ffmpeg_baselines": [*COMPAT_SDKS, "9.0"], "ffmpeg_runtime_tests": RUNTIMES,
        "mpd_parser_test_commit": MPD_REVISION, "archives": describe_archives(ARCHIVES),
    })
    verify_package(work, archive, compiler, sdk, RUNTIMES, "x64")


if __name__ == "__main__":
    main()
