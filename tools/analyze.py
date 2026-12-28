"""Run native analyzers on the actual C23 compilation database."""

import argparse
import ctypes
import json
import os
from pathlib import Path
import re
import shlex
import subprocess


CHECKERS = (
    "core.DivideZero,core.VLASize,core.uninitialized.ArraySubscript,"
    "security.ArrayBound,unix.Malloc,unix.MallocSizeof"
)


def command_arguments(entry):
    if "arguments" in entry:
        return entry["arguments"]
    if os.name != "nt":
        return shlex.split(entry["command"])
    get_arguments = ctypes.windll.shell32.CommandLineToArgvW
    get_arguments.argtypes = [ctypes.c_wchar_p, ctypes.POINTER(ctypes.c_int)]
    get_arguments.restype = ctypes.POINTER(ctypes.c_wchar_p)
    free = ctypes.windll.kernel32.LocalFree
    free.argtypes = [ctypes.c_void_p]
    free.restype = ctypes.c_void_p
    count = ctypes.c_int()
    values = get_arguments(entry["command"], ctypes.byref(count))
    if not values:
        raise OSError("Could not parse compile command")
    try:
        return values[:count.value]
    finally:
        free(values)


def analysis_arguments(command):
    arguments = iter(command[1:])
    for argument in arguments:
        if argument in ("-o", "-MF", "-MT", "-MQ"):
            next(arguments)
        elif argument not in ("-c", "-MD", "-MMD"):
            yield argument


def run(command, cwd):
    return subprocess.run(command, cwd=cwd, capture_output=True, text=True, errors="replace", timeout=120)


def cmake_option(cache, key):
    setting = re.search(rf"^{key}:BOOL=(.*)$", cache, re.MULTILINE)
    if setting is None:
        raise SystemExit(f"The build cache lacks {key}")
    flag = setting[1].strip().upper()
    return flag not in ("", "0", "OFF", "NO", "FALSE", "N", "IGNORE", "NOTFOUND") and not flag.endswith("-NOTFOUND")


def analyze_sources(entries, options):
    failed = False
    tidied = set()
    for entry in entries:
        command = command_arguments(entry)
        analyzer = [
            options.clang or command[0], "--analyze", "-Xclang", "-analyzer-checker=" + CHECKERS,
            "-Xclang", "-analyzer-output=text", *analysis_arguments(command),
        ]
        checks = [("Clang Static Analyzer", analyzer)]
        source = (Path(entry["directory"]) / entry["file"]).resolve()
        if source not in tidied:
            # clang-tidy visits every compile command for this source in the database.
            checks.append(("clang-tidy", [options.clang_tidy, "-p", str(options.build_dir), entry["file"]]))
            tidied.add(source)
        for label, args in checks:
            result = run(args, entry["directory"])
            print(f"{label}: {Path(entry['file']).name}", flush=True)
            print(result.stdout + result.stderr, end="")
            failed |= result.returncode != 0 or bool(re.search(r"\b(?:warning|error):", result.stdout + result.stderr))
    return failed


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", required=True, type=lambda value: Path(value).resolve())
    parser.add_argument("--clang")
    parser.add_argument("--clang-tidy", default="clang-tidy")
    parser.add_argument("--cppcheck", default="cppcheck")
    parser.add_argument("--skip-cppcheck", action="store_true", help="Run the Clang checks alone")
    options = parser.parse_args()
    database = options.build_dir / "compile_commands.json"
    entries = json.loads(database.read_text(encoding="utf-8"))
    root = Path(__file__).resolve().parents[1]
    main_source = root / "src" / "main.c"
    expected = set((root / "src").glob("*.c")) - {main_source}
    expected.remove(root / "src" / "ffmpeg_loader_android.c")
    if os.name == "nt":
        expected.remove(root / "src" / "ffmpeg_loader_posix.c")
        expected.remove(root / "src" / "ffmpeg_loader_posix_path.c")
    else:
        expected.remove(root / "src" / "ffmpeg_loader_win.c")
    cache = (options.build_dir / "CMakeCache.txt").read_text(encoding="utf-8")
    if not cmake_option(cache, "FMD_PROFILE"):
        expected.remove(root / "src" / "profile.c")
    testing = cmake_option(cache, "BUILD_TESTING")
    curl_tests = cmake_option(cache, "FMD_BUILD_CURL_TESTS")
    curl_adapter = cmake_option(cache, "FMD_BUILD_CURL_ADAPTER") or curl_tests
    manifest_adapter = cmake_option(cache, "FMD_BUILD_MANIFEST_ADAPTER") or curl_adapter
    if testing:
        if cmake_option(cache, "FMD_PROFILE"):
            expected.add(root / "tests" / "profile_contract.c")
        expected.update(root / "tests" / name for name in (
            "core_contract.c", "scheduler_contract.c", "retry_contract.c", "naming_contract.c", "preset_contract.c",
        ))
        expected.add(root / "tests" / "ffmpeg_runtime_contract.c")
    if manifest_adapter:
        expected.update((root / "adapters" / "manifest").glob("*.c"))
        if testing:
            expected.add(root / "tests" / "manifest_contract.c")
            if os.name != "nt":
                expected.add(root / "tests" / "manifest_memory.c")
    if curl_adapter:
        expected.update((root / "adapters" / "curl").glob("*.c"))
    if curl_tests:
        expected.add(main_source)
    observed = {(Path(entry["directory"]) / entry["file"]).resolve() for entry in entries}
    if not expected or expected != observed:
        raise SystemExit(f"Unexpected compilation database. Missing: {expected - observed}, extra: {observed - expected}")

    failed = analyze_sources(entries, options)
    if not options.skip_cppcheck:
        result = run([
            options.cppcheck, f"--project={database}", "--std=c23",
            "--enable=warning,style,performance,portability",
            "--inline-suppr", "--error-exitcode=1", "--xml", "--xml-version=2", f"--relative-paths={root}",
        ], root)
        (options.build_dir / "cppcheck.xml").write_text(result.stderr, encoding="utf-8")
        print(result.stdout + result.stderr, end="")
        failed |= result.returncode != 0
    return int(failed)


if __name__ == "__main__":
    raise SystemExit(main())
