"""Build Android shared libraries and test each FFmpeg ABI inside an app."""

import argparse
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import struct
import subprocess
import sys
import time
from zipfile import ZIP_DEFLATED, ZipFile

from unix_runtime_ci import FFMPEG_IMPORT, ROOT, VERSIONS, run, sha256

sys.path.insert(0, str(ROOT / "tests"))
from runtime_smoke import check_fixture, create_fixture


MIN_API = 26
TEST_API = 30
NDK_VERSION = "29.0.14206865"
BUILD_TOOLS = "35.0.0"
SOURCE = ROOT / "tests" / "android"
SMOKE_PACKAGE = "org.ffmpegdownloader.smoke"
DOWNLOADER = "libffmpeg_downloader.so"
FFMPEG_LIBRARIES = ("libavutil.so", "libswresample.so", "libavcodec.so", "libavformat.so")
TARGETS = {
    "arm64-v8a": ("aarch64", "aarch64-linux-android", 183),
    "armeabi-v7a": ("arm", "armv7a-linux-androideabi", 40),
    "x86_64": ("x86_64", "x86_64-linux-android", 62),
    "x86": ("i686", "i686-linux-android", 3),
}


def build_ffmpeg(work, toolchain, abi, version, checksum, jobs):
    name = f"ffmpeg-{version}"
    archive = work / f"{name}.tar.xz"
    source = work / name
    prefix = work / "sdk" / version
    log = work / "logs" / f"{name}.log"
    if not archive.exists():
        partial = archive.with_suffix(".partial")
        run("curl", "--fail", "--silent", "--show-error", "--location", "--retry", "3",
            "--output", partial, f"https://ffmpeg.org/releases/{archive.name}", log=log)
        partial.replace(archive)
    if sha256(archive) != checksum:
        raise ValueError(f"SHA-256 mismatch for {archive.name}")
    if not source.exists():
        run("tar", "-xf", archive, "-C", work, log=log)
    arch, triple, _ = TARGETS[abi]
    compiler = toolchain / f"{triple}{MIN_API}-clang"
    run(source / "configure", f"--prefix={prefix}", "--target-os=android", f"--arch={arch}",
        "--enable-cross-compile", f"--cc={compiler}", f"--ld={compiler}",
        f"--ar={toolchain / 'llvm-ar'}", f"--ranlib={toolchain / 'llvm-ranlib'}",
        f"--nm={toolchain / 'llvm-nm'}", f"--strip={toolchain / 'llvm-strip'}",
        "--extra-ldflags=-Wl,-z,max-page-size=16384",
        "--disable-autodetect", "--disable-everything", "--disable-asm", "--disable-network",
        "--disable-static", "--enable-shared", "--enable-pic", "--disable-debug", "--disable-doc",
        "--disable-programs", "--disable-avdevice", "--disable-avfilter", "--disable-swscale",
        "--enable-protocol=file", "--enable-demuxer=mpegts", "--enable-muxer=matroska",
        "--enable-decoder=mpeg2video,mp2", "--enable-parser=mpegvideo,mpegaudio",
        cwd=source, log=log)
    run("make", "--silent", "-j", jobs, cwd=source, log=log)
    run("make", "--silent", "install", cwd=source, log=log)
    for library in FFMPEG_LIBRARIES:
        if not (prefix / "lib" / library).is_file():
            raise ValueError(f"{name} did not install {library} for Android")
    return prefix


def inspect_binary(toolchain, binary, abi, log):
    data = binary.read_bytes()
    _, _, machine = TARGETS[abi]
    (actual_machine,) = struct.unpack_from("<H", data, 18)
    if data[:4] != b"\x7fELF" or actual_machine != machine:
        raise ValueError(f"{binary} is not an ELF binary for Android {abi}")
    output = subprocess.check_output([toolchain / "llvm-readelf", "-d", "-lW", binary], text=True)
    with log.open("a", encoding="utf-8") as file:
        print(f"SHA-256 {sha256(binary)} {binary}", output, file=file)
    alignments = re.findall(r"^\s*LOAD\s+.+\s+(0x[0-9a-f]+)$", output, re.MULTILINE | re.IGNORECASE)
    if not alignments or any(int(alignment, 16) < 16384 for alignment in alignments):
        raise ValueError(f"{binary} has ELF load segments incompatible with 16 KiB pages")
    return output


def build_downloader(work, ndk, toolchain, abi, sdk, jobs):
    build = work / "build"
    primary = sdk["9.0"]
    compatible = ";".join(str(path) for version, path in sdk.items() if version != "9.0")
    log = work / "logs" / "downloader-build.log"
    run("cmake", "-S", ROOT, "-B", build, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
        f"-DCMAKE_TOOLCHAIN_FILE={ndk / 'build/cmake/android.toolchain.cmake'}",
        f"-DANDROID_ABI={abi}", f"-DANDROID_PLATFORM=android-{MIN_API}", "-DANDROID_STL=none",
        "-DCMAKE_SHARED_LINKER_FLAGS=-Wl,-z,max-page-size=16384",
        "-DBUILD_TESTING=OFF", "-DFMD_BUILD_SHARED_LIBRARY=ON", "-DFMD_BUILD_CURL_TESTS=OFF",
        "-DFMD_BUILD_MANIFEST_ADAPTER=OFF",
        f"-DFMD_FFMPEG_ROOT={primary}", f"-DFMD_FFMPEG_COMPAT_ROOTS={compatible}", log=log)
    run("cmake", "--build", build, "--target", "ffmpeg_downloader_shared", "--parallel", jobs, log=log)
    library = build / DOWNLOADER
    elf_log = work / "logs" / "elf.txt"
    info = inspect_binary(toolchain, library, abi, elf_log)
    if FFMPEG_IMPORT.search(info) or "libcurl" in info:
        raise ValueError("The Android downloader links dynamically to FFmpeg or curl")
    for prefix in sdk.values():
        for component in FFMPEG_LIBRARIES:
            inspect_binary(toolchain, prefix / "lib" / component, abi, elf_log)
    return library


def build_fixture(work, sdk_root, toolchain, abi, library):
    build_tools = sdk_root / "build-tools" / BUILD_TOOLS
    android_jar = sdk_root / "platforms" / f"android-{TEST_API}" / "android.jar"
    fixture = work / "fixture"
    fixture.mkdir(exist_ok=True)
    classes = fixture / "classes"
    classes.mkdir(exist_ok=True)
    log = work / "logs" / "instrumentation-build.log"
    run("javac", "--release", "8", "-classpath", android_jar, "-d", classes, SOURCE / "RuntimeSmoke.java", log=log)
    run(build_tools / "d8", "--min-api", MIN_API, "--lib", android_jar, "--output", fixture,
        *sorted(classes.rglob("*.class")), log=log)
    run(build_tools / "aapt2", "link", "-I", android_jar, "--manifest", SOURCE / "AndroidManifest.xml",
        "-o", fixture / "base.apk", log=log)
    key = fixture / "test-signing.jks"
    if not key.exists():
        run("keytool", "-genkeypair", "-noprompt", "-alias", "androiddebugkey", "-keyalg", "RSA", "-keysize", "2048",
            "-validity", "30", "-storepass", "android", "-keypass", "android", "-keystore", key,
            "-dname", "CN=FfmpegDownloader.C instrumented test", log=log)
    _, triple, _ = TARGETS[abi]
    run(toolchain / f"{triple}{MIN_API}-clang", "-std=c23", "-fPIC", "-shared", "-O2",
        "-Wall", "-Wextra", "-Werror", "-pedantic-errors", "-I", ROOT / "include", "-I", ROOT / "tests",
        SOURCE / "runtime_jni.c", ROOT / "tests" / "mobile_runtime_contract.c", library, "-o", fixture / "libfmd_smoke.so",
        log=log)
    media = fixture / "runtime.ts"
    media.unlink(missing_ok=True)
    create_fixture("ffmpeg", media)
    return fixture


def apk_for_runtime(fixture, sdk_root, abi, library, prefix, log):
    build_tools = sdk_root / "build-tools" / BUILD_TOOLS
    unsigned = fixture / "unsigned.apk"
    aligned = fixture / "aligned.apk"
    package = fixture / "instrumentation.apk"
    shutil.copyfile(fixture / "base.apk", unsigned)
    with ZipFile(unsigned, "a", compression=ZIP_DEFLATED) as apk:
        apk.write(fixture / "classes.dex", "classes.dex")
        apk.write(fixture / "runtime.ts", "assets/runtime.ts")
        for binary in (library, fixture / "libfmd_smoke.so",
                       *(prefix / "lib" / name for name in FFMPEG_LIBRARIES)):
            apk.write(binary, f"lib/{abi}/{binary.name}")
    run(build_tools / "zipalign", "-f", "4", unsigned, aligned, log=log)
    run(build_tools / "apksigner", "sign", "--ks", fixture / "test-signing.jks", "--ks-pass", "pass:android",
        "--out", package, aligned, log=log)
    return package


def adb_output(adb, *arguments, timeout=30):
    return subprocess.check_output([adb, *arguments], stderr=subprocess.STDOUT, timeout=timeout)


def await_boot(adb, emulator):
    deadline = time.monotonic() + 180
    while time.monotonic() < deadline:
        if emulator.poll() is not None:
            raise RuntimeError(f"Android emulator exited with code {emulator.returncode}")
        try:
            if adb_output(adb, "shell", "getprop", "sys.boot_completed", timeout=5).strip() == b"1":
                return
        except (subprocess.CalledProcessError, subprocess.TimeoutExpired):
            pass
        time.sleep(2)
    raise TimeoutError("Android emulator did not boot")


def exercise_android(work, sdk_root, abi, sdk, library, fixture):
    adb = sdk_root / "platform-tools" / "adb"
    emulator_exe = sdk_root / "emulator" / "emulator"
    avdmanager = sdk_root / "cmdline-tools" / "latest" / "bin" / "avdmanager"
    image = f"system-images;android-{TEST_API};google_apis;x86_64"
    avd = "fmd-runtime"
    avd_home = work / "avd"
    avd_home.mkdir(exist_ok=True)
    environment = dict(os.environ, ANDROID_AVD_HOME=str(avd_home))
    result_log = work / "logs" / "instrumentation.log"
    emulator_log_path = work / "logs" / "emulator.log"
    command = [avdmanager, "create", "avd", "--force", "--name", avd, "--package", image,
               "--path", avd_home / f"{avd}.avd"]
    subprocess.run(command, env=environment, input="no\n", text=True, check=True)
    with emulator_log_path.open("w", encoding="utf-8") as emulator_log:
        emulator = subprocess.Popen([emulator_exe, "-avd", avd, "-no-window", "-no-audio",
                                     "-no-boot-anim", "-no-snapshot", "-gpu", "swiftshader_indirect", "-accel", "on"],
                                    env=environment, stdout=emulator_log, stderr=subprocess.STDOUT)
        try:
            try:
                await_boot(adb, emulator)
            except (RuntimeError, TimeoutError):
                last_lines = emulator_log_path.read_text(encoding="utf-8", errors="replace").splitlines()[-80:]
                print("\n".join(last_lines), flush=True)
                raise
            host_abi = adb_output(adb, "shell", "getprop", "ro.product.cpu.abi").decode().strip()
            abi_list = adb_output(adb, "shell", "getprop", "ro.product.cpu.abilist").decode().strip().split(",")
            api = adb_output(adb, "shell", "getprop", "ro.build.version.sdk").decode().strip()
            if host_abi != "x86_64" or api != str(TEST_API) or abi not in abi_list:
                raise ValueError(f"Emulator API {api} ({host_abi}) cannot execute Android ABI {abi}: {abi_list}")
            print(f"Android emulator API {api}: {host_abi} supports {', '.join(abi_list)}", flush=True)
            try:
                run(adb, "shell", "setprop", f"debug.ld.app.{SMOKE_PACKAGE}", "dlerror", log=result_log)
            except subprocess.CalledProcessError:
                print("Emulator does not permit the optional linker diagnostics property.", flush=True)
            for version, prefix in sdk.items():
                package = apk_for_runtime(fixture, sdk_root, abi, library, prefix, result_log)
                run(adb, "install", "-r", "--abi", abi, package, log=result_log)
                command = [adb, "shell", "am", "instrument", "-w", "-r", f"{SMOKE_PACKAGE}/.RuntimeSmoke"]
                result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=120)
                report = result.stdout.decode("utf-8", errors="replace")
                with result_log.open("a", encoding="utf-8") as log:
                    print(version, shlex.join(map(str, command)), report, file=log)
                print(f"Android {abi}, FFmpeg {version}:\n{report}", flush=True)
                result.check_returncode()
                if (f"INSTRUMENTATION_RESULT: nativeAbi={abi}" not in report.splitlines() or
                        "INSTRUMENTATION_RESULT: fmdResult=passed" not in report.splitlines() or
                        "INSTRUMENTATION_CODE: -1" not in report.splitlines()):
                    diagnostics = adb_output(adb, "logcat", "-d", "-t", "1000")
                    (work / "logs" / "logcat.txt").write_bytes(diagnostics)
                    for line in diagnostics.decode("utf-8", errors="replace").splitlines():
                        if "linker" in line and (SMOKE_PACKAGE in line or "libav" in line):
                            print(line, flush=True)
                    raise ValueError(f"Android native mux did not pass for {abi} and FFmpeg {version}")
                output = fixture / f"runtime-{version}.mkv"
                output.write_bytes(adb_output(adb, "exec-out", "run-as", SMOKE_PACKAGE, "cat", "files/runtime.mkv"))
                check_fixture("ffprobe", fixture / "runtime.ts", output)
            return "android-emulator-native-bridge" if abi.startswith("arm") else "android-emulator-native"
        finally:
            try:
                adb_output(adb, "emu", "kill", timeout=10)
            except (subprocess.CalledProcessError, subprocess.TimeoutExpired):
                emulator.terminate()
            try:
                emulator.wait(timeout=15)
            except subprocess.TimeoutExpired:
                emulator.kill()
                emulator.wait()


def stage_package(work, library, abi, execution_mode, sdk):
    package = work / "package"
    (package / "bin").mkdir(parents=True, exist_ok=True)
    (package / "include").mkdir(exist_ok=True)
    binary = package / "bin" / DOWNLOADER
    shutil.copyfile(library, binary)
    for header in "ffmpeg_downloader.h", "ffmpeg_downloader_preset.h":
        shutil.copyfile(ROOT / "include" / header, package / "include" / header)
    for document in "THIRD-PARTY-NOTICES.txt", "docs/runtime-compatibility.md":
        shutil.copyfile(ROOT / document, package / ("README.md" if "/" in document else document))
    revision = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT, text=True).strip()
    (package / "SOURCE_COMMIT").write_text(revision + "\n", encoding="ascii")
    metadata = {
        "source_commit": revision,
        "target": f"android-{abi}",
        "android_abi": abi,
        "sdk_api_minimum": MIN_API,
        "android_ndk": NDK_VERSION,
        "execution_mode": execution_mode,
        "downloader_sha256": sha256(binary),
        "ffmpeg_runtime_tests": list(sdk) if execution_mode != "build-only" else [],
    }
    if execution_mode != "build-only":
        metadata["test_android_api"] = TEST_API
        metadata["ffmpeg_test_libraries"] = {
            version: {component: sha256(prefix / "lib" / component) for component in FFMPEG_LIBRARIES}
            for version, prefix in sdk.items()
        }
    (package / "BUILD-INFO.json").write_text(json.dumps(metadata, indent=2) + "\n", encoding="utf-8")
    files = sorted(path for path in package.rglob("*") if path.is_file() and path.name != "SHA256SUMS")
    (package / "SHA256SUMS").write_text(
        "".join(f"{sha256(path)}  {path.relative_to(package).as_posix()}\n" for path in files), encoding="ascii")
    print(json.dumps(metadata, indent=2), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--abi", choices=TARGETS, required=True)
    parser.add_argument("--sdk", type=Path, required=True)
    parser.add_argument("--build-only", action="store_true", help="Do not mark as a runtime-tested package")
    options = parser.parse_args()
    work = options.work.resolve()
    sdk_root = options.sdk.resolve()
    (work / "logs").mkdir(parents=True, exist_ok=True)
    ndk = sdk_root / "ndk" / NDK_VERSION
    toolchain = ndk / "toolchains" / "llvm" / "prebuilt" / "linux-x86_64" / "bin"
    jobs = min(os.cpu_count() or 1, 8)
    sdk = {version: build_ffmpeg(work, toolchain, options.abi, version, checksum, jobs)
           for version, checksum in VERSIONS.items()}
    library = build_downloader(work, ndk, toolchain, options.abi, sdk, jobs)
    execution_mode = "build-only"
    if not options.build_only:
        fixture = build_fixture(work, sdk_root, toolchain, options.abi, library)
        execution_mode = exercise_android(work, sdk_root, options.abi, sdk, library, fixture)
    stage_package(work, library, options.abi, execution_mode, sdk)


if __name__ == "__main__":
    main()
