"""Verify CI payloads, stage the NuGet inputs, and check the published assets."""

import argparse
import hashlib
import json
from pathlib import Path, PurePosixPath
import plistlib
import re
import shutil
from xml.etree import ElementTree
from zipfile import ZIP_DEFLATED, ZipFile, ZipInfo

ROOT = Path(__file__).resolve().parents[1]
NAME = "FfmpegDownloader.C"
FRAMEWORK = "FfmpegDownloader.xcframework"
HEADERS = ("ffmpeg_downloader.h", "ffmpeg_downloader_preset.h")
VERSIONS = {"6.1.7", "7.0", "8.0.1", "9.0"}
WINDOWS = ("win-x64", "win-arm64", "win-x86")
PLATFORMS = {
    **{rid: (rid, "bin/ffmpeg_downloader.dll") for rid in WINDOWS},
    "linux-x64": ("linux-x64", "lib/libffmpeg_downloader.so"),
    "linux-arm64": ("linux-arm64", "lib/libffmpeg_downloader.so"),
    "macos-arm64": ("osx-arm64", "lib/libffmpeg_downloader.dylib"),
    "android-arm64-v8a": ("android-arm64", "bin/libffmpeg_downloader.so"),
    "android-armeabi-v7a": ("android-arm", "bin/libffmpeg_downloader.so"),
    "android-x86_64": ("android-x64", "bin/libffmpeg_downloader.so"),
    "android-x86": ("android-x86", "bin/libffmpeg_downloader.so"),
}
IOS = "ios-arm64"
IOS_PACKAGE_PREFIX = f"buildTransitive/native/{FRAMEWORK}/"


def check(condition, message):
    if not condition:
        raise ValueError(message)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def sums_bytes(files):
    return "".join(f"{digest(data)}  {name}\n" for name, data in sorted(files.items())).encode("ascii")


def verify_sums(data, files):
    checksums = {}
    for line in data.decode("ascii").splitlines():
        match = re.fullmatch(r"([0-9a-f]{64})  (.+)", line)
        check(match is not None, f"Malformed checksum row: {line}")
        checksum, name = match.groups()
        check(name not in checksums, f"Duplicate checksum: {name}")
        checksums[name] = checksum
    check(set(checksums) == set(files), "The checksums do not cover the exact file set")
    for name, payload in files.items():
        check(digest(payload) == checksums[name], f"SHA-256 mismatch: {name}")


def zip_files(path):
    with ZipFile(path) as archive:
        entries = [item for item in archive.infolist() if not item.is_dir()]
        names = {item.filename for item in entries}
        check(len(names) == len(entries), f"Duplicate ZIP entry: {path.name}")
        return {item.filename: archive.read(item) for item in entries}


def archive_name(platform):
    return f"{NAME}-{platform}.zip"


def verify_framework(files):
    info = plistlib.loads(files[f"{FRAMEWORK}/Info.plist"])
    libraries = info["AvailableLibraries"]
    expected = {"ios-arm64": None, "ios-arm64-simulator": "simulator"}
    check(len(libraries) == len(expected), "Wrong iOS XCFramework slice count")
    native_archives = set()
    for library in libraries:
        key = library["LibraryIdentifier"]
        check(key in expected and library.get("SupportedPlatformVariant") == expected[key],
              f"Unexpected XCFramework slice: {key}")
        check(library["SupportedPlatform"] == "ios" and library["SupportedArchitectures"] == ["arm64"],
              f"Wrong XCFramework architecture: {key}")
        check(library["LibraryPath"] == "libffmpeg_downloader.a", f"Wrong XCFramework library: {key}")
        path = f"{FRAMEWORK}/{key}"
        archive = f"{path}/libffmpeg_downloader.a"
        check(files[archive].startswith(b"!<arch>\n"), f"Invalid static library: {key}")
        native_archives.add(archive)
        for header in HEADERS:
            path_in_bundle = f"{path}/{library['HeadersPath']}/{header}"
            check(files[path_in_bundle] == (ROOT / "include" / header).read_bytes(), path_in_bundle)
    check(len(native_archives) == len(expected), "Duplicate XCFramework platform slices")
    return native_archives


def verify_platform(platform, files, commit):
    verify_sums(files["SHA256SUMS"], {name: data for name, data in files.items() if name != "SHA256SUMS"})
    for name in files:
        path = PurePosixPath(name)
        check(not path.is_absolute() and ".." not in path.parts and "\\" not in name, f"Unsafe file path: {name}")
    if platform not in WINDOWS:
        check(files["SOURCE_COMMIT"].decode("ascii").strip() == commit, f"Wrong source commit: {platform}")
    if platform in WINDOWS:
        info = json.loads(files["BUILD-INFO.json"])
        check(info["source_commit"] == commit, f"Wrong source commit: {platform}")
        versions = set(info["ffmpeg_runtime_tests"])
        required = {"6.1", "7.0", "7.1", "8.0.1", "8.1.4", "9.0", "9.1"} if platform == "win-x64" else VERSIONS
        check(versions == required, f"Wrong FFmpeg test matrix: {platform}")
    notices = files["THIRD-PARTY-NOTICES.txt"].decode("utf-8").replace("\r\n", "\n")
    check(notices == (ROOT / "THIRD-PARTY-NOTICES.txt").read_text(encoding="utf-8"), f"Notices differ: {platform}")
    if platform == IOS:
        native = verify_framework(files)
        info = json.loads(files["BUILD-INFO.json"])
        check(info["source_commit"] == commit, "Wrong iOS source commit")
        for slice_name, validation, identifier in (
            ("ios-arm64", "built and linked", "ios-arm64"),
            ("iossimulator-arm64", "app executed and packets verified", "ios-arm64-simulator"),
        ):
            slice_info = info[slice_name]
            binary = f"{FRAMEWORK}/{identifier}/libffmpeg_downloader.a"
            check(slice_info["validation"] == validation and slice_info["sha256"] == digest(files[binary]),
                  f"Invalid iOS CI evidence: {slice_name}")
        check(set(info["iossimulator-arm64"]["ffmpeg_runtime_tests"]) == VERSIONS, "Incomplete iOS Simulator matrix")
    else:
        for header in HEADERS:
            check(files[f"include/{header}"] == (ROOT / "include" / header).read_bytes(), f"Header differs: {platform}/{header}")
        _, binary = PLATFORMS[platform]
        native = {binary}
        if platform.startswith("android-"):
            info = json.loads(files["BUILD-INFO.json"])
            check(info["source_commit"] == commit and info["target"] == platform, f"Wrong Android build info: {platform}")
            check(info["execution_mode"] in {"android-emulator-native", "android-emulator-native-bridge"} and
                  set(info["ffmpeg_runtime_tests"]) == VERSIONS and info["downloader_sha256"] == digest(files[binary]),
                  f"Invalid Android CI evidence: {platform}")
    actual = {name for name in files if re.search(r"\.(?:dll|so|dylib|a)(?:\.\d+)*$", name)}
    expected = native | {name for name in files if platform in WINDOWS and name.endswith(".dll.a")}
    check(actual == expected, f"Wrong native payload: {platform}")


def read_ci(ci, platform):
    path = ci / platform
    if platform in WINDOWS:
        archive = path / archive_name(platform)
        expected = archive.with_suffix(".zip.sha256").read_text(encoding="ascii").split()[0]
        check(digest(archive.read_bytes()) == expected, f"CI archive checksum differs: {platform}")
        return zip_files(archive)
    return {entry.relative_to(path).as_posix(): entry.read_bytes() for entry in path.rglob("*") if entry.is_file()}


def stage(ci, release, native, commit):
    release.mkdir(parents=True, exist_ok=True)
    for platform in (*PLATFORMS, IOS):
        files = read_ci(ci, platform)
        verify_platform(platform, files, commit)
        archive = release / archive_name(platform)
        if platform in WINDOWS:
            shutil.copyfile(ci / platform / archive.name, archive)
        else:
            with ZipFile(archive, "w") as package:
                for name, data in sorted(files.items()):
                    entry = ZipInfo(name)
                    entry.create_system = 3
                    entry.external_attr = (0o100755 if name.endswith((".so", ".dylib")) else 0o100644) << 16
                    package.writestr(entry, data, compress_type=ZIP_DEFLATED)
        if platform == IOS:
            for name, data in files.items():
                if name.startswith(f"{FRAMEWORK}/"):
                    destination = native / "ios" / name
                    destination.parent.mkdir(parents=True, exist_ok=True)
                    destination.write_bytes(data)
        else:
            rid, binary = PLATFORMS[platform]
            destination = native / rid / PurePosixPath(binary).name
            destination.parent.mkdir(parents=True, exist_ok=True)
            destination.write_bytes(files[binary])
            print(f"{rid} {digest(files[binary])} {destination.name}")


def verify_release(release, version, commit, seal):
    source_files = {}
    for platform, (rid, binary) in PLATFORMS.items():
        files = zip_files(release / archive_name(platform))
        verify_platform(platform, files, commit)
        source_files[f"runtimes/{rid}/native/{PurePosixPath(binary).name}"] = files[binary]
    ios_files = zip_files(release / archive_name(IOS))
    verify_platform(IOS, ios_files, commit)
    for name, data in ios_files.items():
        if name.startswith(f"{FRAMEWORK}/"):
            source_files[f"buildTransitive/native/{name}"] = data
    for header in HEADERS:
        source_files[f"include/{header}"] = (ROOT / "include" / header).read_bytes()
    source_files["THIRD-PARTY-NOTICES.txt"] = (ROOT / "THIRD-PARTY-NOTICES.txt").read_bytes()
    source_files["README.md"] = (ROOT / "packaging" / "README.md").read_bytes()
    source_files[f"buildTransitive/{NAME}.targets"] = (ROOT / "packaging" / f"{NAME}.targets").read_bytes()
    nupkg = f"{NAME}.{version}.nupkg"
    files = zip_files(release / nupkg)
    for name, payload in source_files.items():
        check(files.get(name) == payload, f"NuGet asset differs from the release: {name}")
    native = {name for name in files if name.startswith(("runtimes/", IOS_PACKAGE_PREFIX))}
    check(native == {name for name in source_files if name.startswith(("runtimes/", IOS_PACKAGE_PREFIX))},
          "NuGet has unexpected native files")
    metadata = ElementTree.fromstring(files[f"{NAME}.nuspec"]).find("{*}metadata")
    check(metadata.findtext("{*}id") == NAME and metadata.findtext("{*}version") == version,
          "NuGet ID or version mismatch")
    check(metadata.find("{*}repository").attrib == {
        "type": "git", "url": f"https://github.com/IIeTp/{NAME}", "commit": commit,
    }, "NuGet source commit mismatch")
    assets = {name: (release / name).read_bytes() for name in [*(archive_name(p) for p in (*PLATFORMS, IOS)), nupkg]}
    sums = release / "SHA256SUMS"
    if seal:
        sums.write_bytes(sums_bytes(assets))
    else:
        verify_sums(sums.read_bytes(), assets)
    print(f"Verified {len(assets)} release assets and package {NAME} {version} from {commit}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    for name in ("stage", "verify"):
        command = commands.add_parser(name)
        command.add_argument("--release", required=True, type=Path)
        command.add_argument("--commit", required=True)
        if name == "stage":
            command.add_argument("--ci", required=True, type=Path)
            command.add_argument("--native", required=True, type=Path)
        else:
            command.add_argument("--version", required=True)
            command.add_argument("--seal", action="store_true")
    args = parser.parse_args()
    check(re.fullmatch(r"[a-f0-9]{40}", args.commit) is not None, "Expected the full Git SHA")
    if args.command == "stage":
        stage(args.ci, args.release, args.native, args.commit)
    else:
        verify_release(args.release, args.version, args.commit, args.seal)


if __name__ == "__main__":
    main()
