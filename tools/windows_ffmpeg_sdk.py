"""Cross-build the unmodified FFmpeg SDKs used by Windows runtime tests."""

import argparse
import json
import os
from pathlib import Path
import subprocess
import tarfile

from unix_runtime_ci import FIXTURE_COMPONENTS, VERSIONS, run, sha256


TOOLCHAIN = "llvm-mingw-20260922-ucrt-ubuntu-22.04-x86_64"
TOOLCHAIN_URL = f"https://github.com/mstorsjo/llvm-mingw/releases/download/20260922/{TOOLCHAIN}.tar.xz"
TOOLCHAIN_SHA256 = "bb7bb7654b33d5aa8712acb837c963b2e0c56352560c76105270a3268c665c21"
TARGETS = {"arm64": ("aarch64", "aarch64"), "x86": ("i686", "x86_32"), "x64": ("x86_64", "x86_64")}
# Only 8.1.4 lacks a permanent x64 release archive. Pin the upstream tarball
# using the checksum published in Homebrew's ffmpeg@8 formula.
X64_VERSIONS = {"8.1.4": "8155bdaf6640bfcec206d543a152832d1737a225eb64edf7d9e4f912f0f04bac"}


def sdk_versions(architecture):
    return X64_VERSIONS if architecture == "x64" else VERSIONS


def unpack(work, name, url, expected, log):
    archive = work / f"{name}.tar.xz"
    if not archive.exists():
        partial = archive.with_suffix(".partial")
        run("curl", "--fail", "--silent", "--show-error", "--location", "--retry", "3",
            "--output", partial, url, log=log)
        partial.replace(archive)
    if sha256(archive) != expected:
        raise ValueError(f"SHA-256 mismatch for {archive.name}")
    source = work / name
    if not source.exists():
        with tarfile.open(archive) as files:
            files.extractall(work, filter="data")
    return source


def build_sdk(work, version, checksum, prefix, arch, jobs):
    log = work / "logs" / f"ffmpeg-{version}.log"
    name = f"ffmpeg-{version}"
    source = unpack(work, name, f"https://ffmpeg.org/releases/{name}.tar.xz", checksum, log)
    sdk = work / "sdk" / version
    build = work / "build" / version
    build.mkdir(parents=True, exist_ok=True)
    run(source / "configure", "--enable-cross-compile", "--target-os=mingw32", f"--arch={arch}",
        f"--cross-prefix={prefix}", f"--cc={prefix}clang", f"--ld={prefix}clang", f"--prefix={sdk}",
        "--pkg-config=false", "--disable-autodetect", "--disable-everything", "--disable-asm",
        "--disable-network", "--disable-static", "--enable-shared", "--disable-debug", "--disable-doc",
        "--disable-ffplay", *FIXTURE_COMPONENTS, "--enable-encoder=webvtt", "--enable-decoder=webvtt",
        "--enable-muxer=webvtt", "--enable-demuxer=webvtt", cwd=build, log=log)
    run("make", "--silent", "-j", jobs, cwd=build, log=log)
    run("make", "--silent", "install", cwd=build, log=log)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--architecture", choices=TARGETS, required=True)
    parser.add_argument("--work", type=Path, required=True)
    args = parser.parse_args()
    work = args.work.resolve()
    (work / "logs").mkdir(parents=True, exist_ok=True)
    toolchain = unpack(work, TOOLCHAIN, TOOLCHAIN_URL, TOOLCHAIN_SHA256, work / "logs" / "toolchain.log")
    triple, arch = TARGETS[args.architecture]
    prefix = toolchain / "bin" / f"{triple}-w64-mingw32-"
    jobs = min(os.cpu_count() or 1, 8)
    versions = sdk_versions(args.architecture)
    for version, checksum in versions.items():
        build_sdk(work, version, checksum, prefix, arch, jobs)
    revision = subprocess.check_output(["git", "rev-parse", "HEAD"], text=True).strip()
    info = {"source_commit": revision, "architecture": args.architecture,
            "toolchain_sha256": TOOLCHAIN_SHA256, "ffmpeg": versions}
    sdk = work / "sdk"
    (sdk / "SOURCE.json").write_text(json.dumps(info, indent=2) + "\n", encoding="ascii")
    files = sorted(path for path in sdk.rglob("*") if path.is_file() and path.name != "SHA256SUMS")
    (sdk / "SHA256SUMS").write_text(
        "".join(f"{sha256(path)}  {path.relative_to(sdk).as_posix()}\n" for path in files), encoding="ascii")


if __name__ == "__main__":
    main()
