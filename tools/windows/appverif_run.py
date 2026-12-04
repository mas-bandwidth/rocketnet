#!/usr/bin/env python3
"""Run one Windows executable under the Application Verifier Basics layers, unelevated.

Application Verifier keeps its settings per image name in HKLM Image File
Execution Options, which only an administrator may write; the fleet's Windows
runners run as NETWORK SERVICE. So the settings are made once, as
administrator, by the fleet (nova-tools: `nova-fleet windows-runners` with
nova_windows_appverif_images, PROVISIONING_PLAY) for fixed image names that
only this script runs: rocketnet_<stem>_appverif.exe for each of
VERIFIED_STEMS (verified_image_path), with the
Handles, Heaps, Leak, Locks, Memory, Threadpool and TLS layers and the
machine-wide LogToFile on. The executable under its own name stays unverified.

A run proves the name's settings are there (provisioned_problems: every Basics
layer enabled, LogToFile on; else APPVERIF-UNPROVISIONED and no run), copies
the executable beside itself under that name, and runs the copy with
USERPROFILE set to a folder of the run's own: the verifier writes each
process's log to %USERPROFILE%\\AppVerifierLogs, so the logs are the run's
alone even with another run of the same image on the host. A stop is logged and
ends the process with STATUS_VERIFIER_STOP (no debugger is attached). The run
exports the log of every process it started with that image name (the suite
runners start one child per case) to XML with the same USERPROFILE, and exits
non-zero when the executable fails, when no log is exported, or when any log
holds a verifier stop, printing one line per stop with its layer, stop code,
message and top frames. Nothing here writes the registry or needs elevation.
--xml FILE keeps the most recent log at FILE and the Nth log before it at FILE's
stem plus .N.

--report FILE appends the run's own lines (the PASS or FAIL line, each STOP,
the export count) to FILE instead of stdout and stderr, so the executable's
output reaches stdout alone: a whole functional-suite run under
tools/run_functional.sh is held to its skips and registry by that output.

--check STEM... proves the settings of each stem's image name and runs nothing:
APPVERIF-OK, or APPVERIF-UNPROVISIONED naming what is missing and the fleet
play that sets it (the legs' first step).

usage: python tools/windows/appverif_run.py [--xml FILE] [--report FILE] [--timeout SECONDS] -- EXE [ARGS...]
       python tools/windows/appverif_run.py --check STEM [STEM...]

appverif.exe ships with the Windows SDK (Application Verifier for x64).
"""
import argparse
import ctypes
import getpass
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import xml.etree.ElementTree as ET
from pathlib import Path

BASICS_LAYERS = ("Handles", "Heaps", "Leak", "Locks", "Memory", "Threadpool", "TLS")

# The process exit status of a verifier stop with no debugger attached.
STATUS_VERIFIER_STOP = 0xC0000421

AVRF_NS = "{Application Verifier}"
FRAMES_SHOWN = 8

# The export of one process's verifier log per process the run starts; more
# than this many logs is a runaway, not a suite.
MAX_EXPORTED_LOGS = 4096

# Where appverif -logtofile keeps its one machine-wide setting (LogToFile).
GLOBAL_SETTINGS_KEY = (
    r"SOFTWARE\Microsoft\Windows NT\CurrentVersion\Image File Execution Options"
    r"\{ApplicationVerifierGlobalSettings}"
)

# The executables the nightly legs verify; the fleet sets their image names.
VERIFIED_STEMS = ("functional", "test", "test_iocp", "test_lifecycle")

# What sets the image names' settings, named in every refusal.
PROVISIONING_PLAY = (
    "as fleet admin: nova-fleet windows-runners -- -l <this machine> -e "
    + "'{\"nova_windows_appverif_images\":["
    + ",".join(f'"rocketnet_{stem}_appverif.exe"' for stem in VERIFIED_STEMS)
    + "]}'"
)

# appverif -query's line for an enabled layer.
ENABLED_LAYER = re.compile(r"^\s*Test \[([A-Za-z]+)\] enabled\.\s*$")

# Frames from these modules are the verifier itself or the system call path
# that raised the stop; the frames shown start at the system API the caller
# entered.
SYSTEM_MODULES = {"vfbasics", "vrfcore", "verifier", "ntdll", "kernelbase", "kernel32"}


def frame_module(frame: str) -> str:
    return frame.split("!", 1)[0].strip().lower()


def top_frames(frames: list) -> list:
    first_caller = next(
        (index for index, frame in enumerate(frames) if frame_module(frame) not in SYSTEM_MODULES),
        None,
    )
    if first_caller is None:
        return frames[:FRAMES_SHOWN]
    start = first_caller
    while start > 0 and frame_module(frames[start - 1]) in {"vfbasics", "vrfcore", "verifier"}:
        start -= 1
    api = [frames[start - 1]] if start > 0 else []
    callers = [frame for frame in frames[first_caller:] if frame_module(frame) not in SYSTEM_MODULES]
    return (api + callers)[:FRAMES_SHOWN]


def verified_image_name(stem: str) -> str:
    """The fixed image name the fleet verifies for an executable stem."""
    if not re.fullmatch(r"[A-Za-z0-9_]+", stem):
        raise ValueError(f"not an executable stem: {stem!r}")
    return f"rocketnet_{stem}_appverif.exe"


def verified_image_path(exe_path: Path) -> Path:
    """The copy of exe_path a run verifies: beside it (the same PDB and sibling
    executables), under the fixed name whose settings the fleet made."""
    return exe_path.with_name(verified_image_name(exe_path.stem))


def find_appverif() -> str:
    found = os.environ.get("APPVERIF") or shutil.which("appverif.exe") or shutil.which("appverif")
    if found:
        return found
    candidate = Path(os.environ.get("SystemRoot", r"C:\Windows")) / "System32" / "appverif.exe"
    if candidate.is_file():
        return str(candidate)
    raise FileNotFoundError(
        "appverif.exe not found: install Application Verifier for x64 from the Windows SDK"
    )


def suppress_crash_dialogs() -> None:
    if sys.platform == "win32":
        sem_failcriticalerrors = 0x0001
        sem_nogpfaulterrorbox = 0x0002
        sem_noopenfileerrorbox = 0x8000
        ctypes.windll.kernel32.SetErrorMode(
            sem_failcriticalerrors | sem_nogpfaulterrorbox | sem_noopenfileerrorbox
        )


def appverif_call(appverif: str, args: list, env=None) -> subprocess.CompletedProcess:
    return subprocess.run(
        [appverif, *args], capture_output=True, text=True, encoding="utf-8", errors="replace", env=env
    )


def enabled_layers_of(query_output: str) -> list:
    """The layers appverif -query reports enabled, in its order."""
    return [m.group(1) for m in map(ENABLED_LAYER.match, query_output.splitlines()) if m]


def logtofile_enabled():
    """Whether appverif -logtofile is on machine-wide, else None if unreadable."""
    if sys.platform != "win32":
        return None
    import winreg

    try:
        with winreg.OpenKey(
            winreg.HKEY_LOCAL_MACHINE,
            GLOBAL_SETTINGS_KEY,
            0,
            winreg.KEY_READ | winreg.KEY_WOW64_64KEY,
        ) as key:
            value, _ = winreg.QueryValueEx(key, "LogToFile")
    except FileNotFoundError:
        return False
    except OSError:
        return None
    if isinstance(value, str):
        return value.strip() not in ("", "0")
    return bool(value)


def provisioned_problems(enabled: list, logtofile) -> list:
    """What an image name lacks for a run: every Basics layer and LogToFile on."""
    problems = []
    missing = [layer for layer in BASICS_LAYERS if layer not in enabled]
    if missing:
        problems.append(f"layers not enabled: {','.join(missing)}")
    if logtofile is not True:
        problems.append("LogToFile is " + ("unreadable" if logtofile is None else "off"))
    return problems


def check_image(appverif: str, image_name: str) -> list:
    proc = appverif_call(appverif, ["-query", "*", "-for", image_name])
    return provisioned_problems(enabled_layers_of(proc.stdout), logtofile_enabled())


def who() -> str:
    try:
        return getpass.getuser()
    except Exception:  # noqa: BLE001 - only a name for a message
        return "<unknown account>"


def unprovisioned_line(image_name: str, problems: list) -> str:
    return (
        f"APPVERIF-UNPROVISIONED on {os.environ.get('RUNNER_NAME', os.environ.get('COMPUTERNAME', '?'))} as {who()}: "
        f"{image_name}: {'; '.join(problems)}; set it {PROVISIONING_PLAY}"
    )


def describe_exit(code) -> str:
    if code is None:
        return "none"
    unsigned = code & 0xFFFFFFFF
    if unsigned == STATUS_VERIFIER_STOP:
        return f"0x{unsigned:08X} STATUS_VERIFIER_STOP"
    if unsigned >= 0xC0000000:
        return f"0x{unsigned:08X}"
    return str(code)


def private_profile_env(profile: Path) -> dict:
    """The run's environment: the verifier logs to %USERPROFILE%\\AppVerifierLogs,
    so a USERPROFILE of the run's own keeps its logs apart from every other run."""
    env = dict(os.environ)
    env["USERPROFILE"] = str(profile)
    return env


def parse_stops(xml_path: Path) -> list:
    if not xml_path.is_file() or xml_path.stat().st_size == 0:
        return []
    root = ET.parse(xml_path).getroot()
    stops = []
    for entry in root.iter(f"{AVRF_NS}logEntry"):
        frames = [
            trace.text.strip()
            for trace in entry.iter(f"{AVRF_NS}trace")
            if trace.text and trace.text.strip()
        ]
        stops.append(
            {
                "layer": entry.attrib.get("LayerName", "Unknown"),
                "stop_code": entry.attrib.get("StopCode", "Unknown"),
                "severity": entry.attrib.get("Severity", "Unknown"),
                "message": " ".join((entry.findtext(f"{AVRF_NS}message") or "").split()),
                "frames": top_frames(frames),
            }
        )
    return stops


def log_path_for(xml_path: Path, offset: int) -> Path:
    if offset == 0:
        return xml_path
    return xml_path.with_name(f"{xml_path.stem}.{-offset}{xml_path.suffix}")


def export_logs(appverif: str, image_name: str, exe_path: Path, xml_path: Path, env: dict) -> list:
    """Export every verifier log of the image in the run's profile, the most recent first.

    appverif keeps one log per process, and `-export log` exports only the most
    recent one; Log=-N names the Nth log before it and fails once no log is
    left. The profile is the run's own, so every log exported belongs to it.
    More than MAX_EXPORTED_LOGS logs raise rather than loop on.
    """
    paths = []
    for index in range(MAX_EXPORTED_LOGS + 1):
        offset = -index
        path = log_path_for(xml_path, offset)
        if path.exists():
            path.unlink()
        proc = appverif_call(
            appverif,
            [
                "-export", "log", "-for", image_name,
                "-with", f"To={path}", f"Symbols={exe_path.parent}", f"Log={offset}",
            ],
            env=env,
        )
        if proc.returncode != 0 or not path.is_file():
            return paths
        if len(paths) == MAX_EXPORTED_LOGS:
            path.unlink()
            raise RuntimeError(
                f"more than {MAX_EXPORTED_LOGS} verifier logs for {image_name}; refusing an unbounded export"
            )
        paths.append(path)
    raise RuntimeError(f"verifier log export limit reached for {image_name}")


# Where the run's own lines go: stdout (stderr for the failures) by default,
# or a file of their own (--report) when the executable's output must stay
# exactly its own, as a whole functional-suite log held to its skips and its
# registry (tools/run_functional.sh) must.
REPORT_PATH = None


def report(line: str, error: bool = False) -> None:
    if REPORT_PATH is not None:
        with open(REPORT_PATH, "a", encoding="utf-8") as report_file:
            report_file.write(line + "\n")
        return
    print(line, file=sys.stderr if error else sys.stdout)


def check_main(stems: list) -> int:
    try:
        appverif = find_appverif()
    except FileNotFoundError as error:
        print(f"APPVERIF-MISSING {error}")
        return 1
    failed = 0
    for stem in stems:
        image_name = verified_image_name(stem)
        problems = check_image(appverif, image_name)
        if problems:
            print(unprovisioned_line(image_name, problems))
            failed = 1
        else:
            print(f"APPVERIF-OK {image_name}: {','.join(BASICS_LAYERS)} enabled, LogToFile on, as {who()}")
    return failed


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Run an executable under Application Verifier Basics and fail on any stop."
    )
    parser.add_argument("--xml", help="write the exported verifier log to this file and keep it")
    parser.add_argument("--timeout", type=float, default=None, help="kill the run after this many seconds")
    parser.add_argument("--report", help="append this run's own lines to this file instead of stdout and stderr")
    parser.add_argument("--check", nargs="+", metavar="STEM", help="prove these stems' image settings and run nothing")
    parser.add_argument("command", nargs=argparse.REMAINDER, help="-- EXE [ARGS...]")
    args = parser.parse_args()
    if args.check:
        return check_main(args.check)
    global REPORT_PATH
    REPORT_PATH = args.report
    command = list(args.command)
    if command and command[0] == "--":
        command = command[1:]
    if not command:
        parser.error("missing executable to verify")

    exe_path = Path(command[0]).resolve()
    if not exe_path.is_file():
        report(f"appverif_run: executable not found: {exe_path}", error=True)
        return 2
    try:
        appverif = find_appverif()
    except FileNotFoundError as error:
        report(f"appverif_run: {error}", error=True)
        return 2
    suppress_crash_dialogs()

    verified_path = verified_image_path(exe_path)
    image_name = verified_path.name
    problems = check_image(appverif, image_name)
    if problems:
        report(f"appverif_run: {unprovisioned_line(image_name, problems)}", error=True)
        return 2
    try:
        shutil.copy2(exe_path, verified_path)
    except OSError as error:
        report(f"appverif_run: could not copy {exe_path} to {verified_path}: {error}", error=True)
        return 2

    work_dir = tempfile.mkdtemp(prefix="appverif_run_", dir=os.environ.get("RUNNER_TEMP") or None)
    profile = Path(work_dir) / "profile"
    profile.mkdir()
    env = private_profile_env(profile)
    xml_path = Path(args.xml).resolve() if args.xml else Path(work_dir) / f"{image_name}.xml"

    stops = []
    exit_code = None
    elapsed = 0.0
    timed_out = False
    try:
        start = time.monotonic()
        try:
            exit_code = subprocess.run(
                [str(verified_path), *command[1:]], cwd=os.getcwd(), env=env, timeout=args.timeout
            ).returncode
        except subprocess.TimeoutExpired:
            timed_out = True
        elapsed = time.monotonic() - start

        log_paths = export_logs(appverif, image_name, exe_path, xml_path, env)
        if not log_paths:
            log_dir = profile / "AppVerifierLogs"
            logs = sorted(p.name for p in log_dir.glob("*")) if log_dir.is_dir() else []
            raise RuntimeError(
                f"no verifier log for {image_name} was exported to {xml_path} "
                f"(the run's log folder {log_dir} holds: {', '.join(logs) or 'nothing'})"
            )
        for log_path in log_paths:
            stops.extend(parse_stops(log_path))
        report(f"appverif_run: {image_name} exported {len(log_paths)} verifier logs, one per process, to {xml_path.parent}")
    except RuntimeError as error:
        report(f"appverif_run: {error}", error=True)
        exit_code = exit_code if exit_code not in (None, 0) else 2
    finally:
        shutil.rmtree(work_dir, ignore_errors=True)
        try:
            verified_path.unlink()
        except OSError as error:
            report(f"appverif_run: could not remove {verified_path}: {error}", error=True)

    for stop in stops:
        frames = " <- ".join(stop["frames"]) if stop["frames"] else "<no frames>"
        report(
            f"appverif_run: STOP layer={stop['layer']} code={stop['stop_code']} "
            f"severity={stop['severity']} message={stop['message']!r} frames=[{frames}]",
            error=True,
        )

    summary = f"{image_name} ({elapsed:.2f}s, {len(stops)} verifier stops"
    if timed_out:
        report(f"appverif_run: FAIL {summary}, timed out after {args.timeout}s)", error=True)
        return 1
    if stops:
        report(f"appverif_run: FAIL {summary}, exit {describe_exit(exit_code)})", error=True)
        return 1
    if exit_code != 0:
        report(f"appverif_run: FAIL {summary}, exit {describe_exit(exit_code)})", error=True)
        return exit_code if isinstance(exit_code, int) and 0 < exit_code < 256 else 1
    report(f"appverif_run: PASS {summary})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
