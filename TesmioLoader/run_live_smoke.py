#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""
run_live_smoke.py — Automated dual-window Host+Client smoke & soak runner for RepublicMP.

Launches Host and Client SOVIET64.exe instances via CreateProcessW on WinSta0\\Default,
waits for Host+Client Lockstep admission, verifies simulation Tick and MatchedTick advance
by at least --ticks without DESYNC / crash / VEH exceptions / invalid ACK / refused purchase,
optionally drives active smoke scenarios (--actions / --resync / --strict-actions),
monitors lockstep stalls, autosave progress, and 60s-warmed handle/RAM drift with CSV telemetry,
and closes both windows cleanly via WM_CLOSE on WinSta0\\Default.
"""

from __future__ import annotations

import argparse
import csv
import ctypes
from ctypes import wintypes
from dataclasses import dataclass, field
import hashlib
import os
import random
import re
import shutil
import statistics
import subprocess
import sys
import threading
import time
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, TextIO, Tuple


# ---------------------------------------------------------------------------
# Win32 Process, Handle, Memory & Window Helpers
# ---------------------------------------------------------------------------

kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
user32 = ctypes.WinDLL("user32", use_last_error=True)
psapi = ctypes.WinDLL("psapi", use_last_error=True)

STARTF_USESHOWWINDOW = 0x00000001
SW_SHOWNOACTIVATE = 4
CREATE_NEW_PROCESS_GROUP = 0x00000200
CREATE_UNICODE_ENVIRONMENT = 0x00000400
STILL_ACTIVE = 259
WM_CLOSE = 0x0010
WM_MOUSEMOVE = 0x0200
WM_MOUSEWHEEL = 0x020A
WM_KEYDOWN = 0x0100
WM_KEYUP = 0x0101
DESKTOP_WM_CLOSE_ACCESS = 0x00C1  # DESKTOP_READOBJECTS | DESKTOP_ENUMERATE | DESKTOP_WRITEOBJECTS
INPUT_MOUSE = 0
INPUT_KEYBOARD = 1
MOUSEEVENTF_MOVE = 0x0001
MOUSEEVENTF_WHEEL = 0x0800
KEYEVENTF_KEYUP = 0x0002
WNDENUMPROC = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)

user32.OpenDesktopW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
user32.OpenDesktopW.restype = wintypes.HANDLE
user32.SetThreadDesktop.argtypes = [wintypes.HANDLE]
user32.SetThreadDesktop.restype = wintypes.BOOL
user32.CloseDesktop.argtypes = [wintypes.HANDLE]
user32.CloseDesktop.restype = wintypes.BOOL
user32.EnumWindows.argtypes = [WNDENUMPROC, wintypes.LPARAM]
user32.EnumWindows.restype = wintypes.BOOL
user32.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
user32.GetWindowThreadProcessId.restype = wintypes.DWORD
user32.IsWindowVisible.argtypes = [wintypes.HWND]
user32.IsWindowVisible.restype = wintypes.BOOL
user32.IsIconic.argtypes = [wintypes.HWND]
user32.IsIconic.restype = wintypes.BOOL
user32.PostMessageW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]
user32.PostMessageW.restype = wintypes.BOOL
user32.SetForegroundWindow.argtypes = [wintypes.HWND]
user32.SetForegroundWindow.restype = wintypes.BOOL


class MOUSEINPUT(ctypes.Structure):
    _fields_ = [
        ("dx", wintypes.LONG),
        ("dy", wintypes.LONG),
        ("mouseData", wintypes.DWORD),
        ("dwFlags", wintypes.DWORD),
        ("time", wintypes.DWORD),
        ("dwExtraInfo", ctypes.POINTER(ctypes.c_ulong)),
    ]


class KEYBDINPUT(ctypes.Structure):
    _fields_ = [
        ("wVk", wintypes.WORD),
        ("wScan", wintypes.WORD),
        ("dwFlags", wintypes.DWORD),
        ("time", wintypes.DWORD),
        ("dwExtraInfo", ctypes.POINTER(ctypes.c_ulong)),
    ]


class _INPUT_UNION(ctypes.Union):
    _fields_ = [("mi", MOUSEINPUT), ("ki", KEYBDINPUT)]


class INPUT(ctypes.Structure):
    _anonymous_ = ("u",)
    _fields_ = [("type", wintypes.DWORD), ("u", _INPUT_UNION)]


user32.SendInput.argtypes = [wintypes.UINT, ctypes.POINTER(INPUT), ctypes.c_int]
user32.SendInput.restype = wintypes.UINT


class STARTUPINFOW(ctypes.Structure):
    _fields_ = [
        ("cb", wintypes.DWORD),
        ("lpReserved", wintypes.LPWSTR),
        ("lpDesktop", wintypes.LPWSTR),
        ("lpTitle", wintypes.LPWSTR),
        ("dwX", wintypes.DWORD),
        ("dwY", wintypes.DWORD),
        ("dwXSize", wintypes.DWORD),
        ("dwYSize", wintypes.DWORD),
        ("dwXCountChars", wintypes.DWORD),
        ("dwYCountChars", wintypes.DWORD),
        ("dwFillAttribute", wintypes.DWORD),
        ("dwFlags", wintypes.DWORD),
        ("wShowWindow", wintypes.WORD),
        ("cbReserved2", wintypes.WORD),
        ("lpReserved2", ctypes.POINTER(wintypes.BYTE)),
        ("hStdInput", wintypes.HANDLE),
        ("hStdOutput", wintypes.HANDLE),
        ("hStdError", wintypes.HANDLE),
    ]


class PROCESS_INFORMATION(ctypes.Structure):
    _fields_ = [
        ("hProcess", wintypes.HANDLE),
        ("hThread", wintypes.HANDLE),
        ("dwProcessId", wintypes.DWORD),
        ("dwThreadId", wintypes.DWORD),
    ]


class PROCESS_MEMORY_COUNTERS_EX(ctypes.Structure):
    _fields_ = [
        ("cb", wintypes.DWORD),
        ("PageFaultCount", wintypes.DWORD),
        ("PeakWorkingSetSize", ctypes.c_size_t),
        ("WorkingSetSize", ctypes.c_size_t),
        ("QuotaPeakPagedPoolUsage", ctypes.c_size_t),
        ("QuotaPagedPoolUsage", ctypes.c_size_t),
        ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t),
        ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
        ("PagefileUsage", ctypes.c_size_t),
        ("PeakPagefileUsage", ctypes.c_size_t),
        ("PrivateUsage", ctypes.c_size_t),
    ]


ProcessStats = Tuple[Optional[int], Optional[float], Optional[float]]


def check_no_existing_soviet64(wait_seconds: float = 0.0) -> Optional[str]:
    deadline = time.monotonic() + max(0.0, wait_seconds)
    while True:
        r = subprocess.run(
            ["tasklist", "/FI", "IMAGENAME eq SOVIET64.exe", "/NH"],
            capture_output=True, text=True, errors="replace"
        )
        found: Optional[str] = None
        for line in r.stdout.splitlines():
            if "SOVIET64.exe" in line:
                found = line.strip()
                break
        if found is None or time.monotonic() >= deadline:
            return found
        time.sleep(0.25)


def build_unicode_env_block(env_map: Dict[str, str]) -> ctypes.Array:
    items = sorted(env_map.items(), key=lambda kv: kv[0].upper())
    block = "\0".join(f"{k}={v}" for k, v in items) + "\0\0"
    return ctypes.create_unicode_buffer(block)


def launch_game_process(exe_path: Path, work_dir: Path, extra_env: Dict[str, str]) -> PROCESS_INFORMATION:
    si = STARTUPINFOW()
    si.cb = ctypes.sizeof(STARTUPINFOW)
    si.lpDesktop = "WinSta0\\Default"
    si.dwFlags = STARTF_USESHOWWINDOW
    si.wShowWindow = SW_SHOWNOACTIVATE

    pi = PROCESS_INFORMATION()
    env = dict(os.environ)
    env.update(extra_env)
    env_buf = build_unicode_env_block(env)

    flags = CREATE_NEW_PROCESS_GROUP | CREATE_UNICODE_ENVIRONMENT
    ok = kernel32.CreateProcessW(
        str(exe_path),
        f'"{exe_path}"',
        None,
        None,
        False,
        flags,
        ctypes.cast(env_buf, wintypes.LPVOID),
        str(work_dir),
        ctypes.byref(si),
        ctypes.byref(pi),
    )
    if not ok:
        err = ctypes.get_last_error()
        raise OSError(err, f"CreateProcessW failed for {exe_path} in {work_dir} (winerr={err})")
    kernel32.CloseHandle(pi.hThread)
    pi.hThread = None
    return pi


def get_process_exit_code(h_proc: wintypes.HANDLE) -> Optional[int]:
    code = wintypes.DWORD(0)
    if kernel32.GetExitCodeProcess(h_proc, ctypes.byref(code)):
        if code.value != STILL_ACTIVE:
            return int(code.value)
    return None


def sample_process_stats(h_proc: wintypes.HANDLE) -> ProcessStats:
    h_cnt = wintypes.DWORD(0)
    handles = int(h_cnt.value) if kernel32.GetProcessHandleCount(h_proc, ctypes.byref(h_cnt)) else None
    pmc = PROCESS_MEMORY_COUNTERS_EX()
    pmc.cb = ctypes.sizeof(PROCESS_MEMORY_COUNTERS_EX)
    ws_mb: Optional[float] = None
    private_mb: Optional[float] = None
    if psapi.GetProcessMemoryInfo(h_proc, ctypes.byref(pmc), pmc.cb):
        ws_mb = pmc.WorkingSetSize / (1024.0 * 1024.0)
        private_mb = pmc.PrivateUsage / (1024.0 * 1024.0)
    return handles, ws_mb, private_mb


def find_hwnds_for_pid(pid: int) -> List[int]:
    hwnds: List[int] = []

    def enum_on_current_desktop() -> None:
        def cb(hwnd: int, _lparam: int) -> bool:
            win_pid = wintypes.DWORD(0)
            user32.GetWindowThreadProcessId(hwnd, ctypes.byref(win_pid))
            if win_pid.value == pid and (user32.IsWindowVisible(hwnd) or user32.IsIconic(hwnd)):
                hwnds.append(hwnd)
            return True

        cb_ref = WNDENUMPROC(cb)
        user32.EnumWindows(cb_ref, 0)

    def worker() -> None:
        h_desk = user32.OpenDesktopW("Default", 0, False, DESKTOP_WM_CLOSE_ACCESS)
        if h_desk:
            try:
                user32.SetThreadDesktop(h_desk)
                enum_on_current_desktop()
            finally:
                user32.CloseDesktop(h_desk)
        else:
            enum_on_current_desktop()

    t = threading.Thread(target=worker, daemon=True)
    t.start()
    t.join(timeout=5.0)
    return hwnds


def post_wm_close_to_pid(pid: int) -> int:
    hwnds = find_hwnds_for_pid(pid)
    for hwnd in hwnds:
        user32.PostMessageW(hwnd, WM_CLOSE, 0, 0)
    return len(hwnds)


def _send_bg_input_pulse(hwnd: int, is_host: bool, rng: random.Random) -> None:
    x = rng.randint(240, 1400)
    y = rng.randint(180, 900)
    lparam_pos = (y << 16) | (x & 0xFFFF)
    user32.PostMessageW(hwnd, WM_MOUSEMOVE, 0, lparam_pos)
    wheel_delta = (120 if is_host else -120) & 0xFFFF
    user32.PostMessageW(hwnd, WM_MOUSEWHEEL, (wheel_delta << 16), lparam_pos)
    vk = rng.choice((0x57, 0x41, 0x53, 0x44))  # W, A, S, D camera nudge
    user32.PostMessageW(hwnd, WM_KEYDOWN, vk, 0x00000001)
    time.sleep(0.05)
    user32.PostMessageW(hwnd, WM_KEYUP, vk, 0xC0000001)


def _send_fg_input_pulse(hwnd: int, is_host: bool, rng: random.Random) -> None:
    user32.SetForegroundWindow(hwnd)
    time.sleep(0.05)
    inp = (INPUT * 2)()
    inp[0].type = INPUT_MOUSE
    inp[0].mi.dx = rng.randint(-60, 60)
    inp[0].mi.dy = rng.randint(-40, 40)
    inp[0].mi.dwFlags = MOUSEEVENTF_MOVE
    inp[1].type = INPUT_MOUSE
    inp[1].mi.mouseData = 120 if is_host else 0xFFFFFF88
    inp[1].mi.dwFlags = MOUSEEVENTF_WHEEL
    user32.SendInput(2, inp, ctypes.sizeof(INPUT))
    vk = rng.choice((0x57, 0x41, 0x53, 0x44))
    kbd = (INPUT * 2)()
    kbd[0].type = INPUT_KEYBOARD
    kbd[0].ki.wVk = vk
    kbd[1].type = INPUT_KEYBOARD
    kbd[1].ki.wVk = vk
    kbd[1].ki.dwFlags = KEYEVENTF_KEYUP
    user32.SendInput(2, kbd, ctypes.sizeof(INPUT))


class RealInputDriver:
    def __init__(self, state: "SmokeState", seed: int, foreground_ui: bool) -> None:
        self._state = state
        self._rng = random.Random(seed ^ 0x517CC1B727220A95)
        self._fg = foreground_ui
        self._lock = threading.Lock()
        self._pids: List[Optional[int]] = [None, None]
        self._stop = threading.Event()
        self._thread: Optional[threading.Thread] = None

    def set_pids(self, host_pid: Optional[int], client_pid: Optional[int]) -> None:
        with self._lock:
            self._pids[0] = host_pid
            self._pids[1] = client_pid

    def start(self) -> None:
        self._thread = threading.Thread(target=self._run, daemon=True)
        self._thread.start()

    def stop(self) -> None:
        self._stop.set()
        if self._thread is not None:
            self._thread.join(timeout=3.0)

    def _run(self) -> None:
        h_desk = user32.OpenDesktopW("Default", 0, False, DESKTOP_WM_CLOSE_ACCESS)
        if h_desk:
            user32.SetThreadDesktop(h_desk)
        try:
            while not self._stop.wait(5.5 if self._fg else 2.2):
                if (
                    not self._state.host_in_game
                    or not self._state.client_in_game
                    or self._state.resync_in_progress
                    or self._state.reconnect_in_progress
                ):
                    continue
                with self._lock:
                    pids = (self._pids[0], self._pids[1])
                for idx, pid in enumerate(pids):
                    if not pid:
                        continue
                    hwnds = find_hwnds_for_pid(pid)
                    if not hwnds:
                        continue
                    try:
                        if self._fg:
                            _send_fg_input_pulse(hwnds[0], idx == 0, self._rng)
                        else:
                            _send_bg_input_pulse(hwnds[0], idx == 0, self._rng)
                    except Exception:
                        pass
        finally:
            if h_desk:
                user32.CloseDesktop(h_desk)


# ---------------------------------------------------------------------------
# Deployment, Log Tail & Smoke Evaluation
# ---------------------------------------------------------------------------

def file_sha256(p: Path) -> str:
    h = hashlib.sha256()
    with p.open("rb") as f:
        while True:
            chunk = f.read(65536)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest().upper()


def sync_testbed_binaries(repo_root: Path, host_dir: Path, client_dir: Path) -> None:
    build_dir = repo_root / "TesmioLoader" / "build"
    pairs = [
        (build_dir / "plugins" / "RepublicMP.dll", Path("plugins") / "RepublicMP.dll"),
        (build_dir / "tesmioloader.dll", Path("tesmioloader.dll")),
        (build_dir / "dinput8.dll", Path("dinput8.dll")),
    ]
    for src, rel in pairs:
        if not src.is_file():
            raise FileNotFoundError(f"Built binary not found: {src}")
        src_hash = file_sha256(src)
        for dst_root in (host_dir, client_dir):
            dst = dst_root / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src, dst)
            if file_sha256(dst) != src_hash:
                raise RuntimeError(f"SHA256 verification failed after copy: {dst}")
    print("[SYNC] Synced & verified SHA256 for RepublicMP.dll, tesmioloader.dll, dinput8.dll -> host & client.", flush=True)


def _dir_size_bytes(d: Path) -> int:
    return sum(f.stat().st_size for f in d.rglob("*") if f.is_file())


def normalize_coop_save_bank(inst_dir: Path) -> None:
    ms = inst_dir / "media_soviet"
    save_dir = ms / "save"
    save_sp = ms / "save_sp"
    save_coop = ms / "save_coop"
    if save_sp.is_dir() and not save_coop.is_dir():
        if save_dir.is_dir():
            save_dir.rename(save_coop)
        save_sp.rename(save_dir)
    if save_coop.is_dir():
        for d in save_coop.iterdir():
            if d.is_dir() and (d.name == "_e2e_run_tmp" or d.name.startswith("mp_syncsave_")):
                shutil.rmtree(d, ignore_errors=True)
    if save_dir.is_dir():
        for d in save_dir.iterdir():
            if d.is_dir() and (d.name == "_e2e_run_tmp" or d.name.startswith("mp_syncsave_")):
                shutil.rmtree(d, ignore_errors=True)


def resolve_smoke_save(host_dir: Path, explicit: Optional[str], actions_enabled: bool = False) -> Tuple[str, Path]:
    save_coop = host_dir / "media_soviet" / "save_coop"
    save_sp = host_dir / "media_soviet" / "save"
    steam_save = Path(r"C:\Program Files (x86)\Steam\steamapps\common\SovietRepublic\media_soviet\save")
    steam_coop = Path(r"C:\Program Files (x86)\Steam\steamapps\common\SovietRepublic\media_soviet\save_coop")

    if explicit and explicit.lower() == "auto-heavy":
        best_dir: Optional[Path] = None
        best_sz = -1
        for search_root in (steam_save, save_sp, save_coop, steam_coop):
            if not search_root.is_dir():
                continue
            for d in search_root.iterdir():
                if not d.is_dir() or d.name == "_e2e_run_tmp":
                    continue
                if not (d / "header.bin").is_file() or (d / "workshop_mods.txt").is_file():
                    continue
                sz = _dir_size_bytes(d)
                if sz > best_sz:
                    best_sz = sz
                    best_dir = d
        if best_dir is None:
            raise FileNotFoundError("No compatible non-workshop heavy save found for --save auto-heavy")
        return best_dir.name, best_dir

    if explicit:
        ep = Path(explicit)
        if ep.is_dir():
            return ep.name, ep
        for search_root in (save_coop, save_sp, steam_save, steam_coop):
            cand = search_root / explicit
            if cand.is_dir():
                return cand.name, cand
        raise FileNotFoundError(f"Requested smoke save not found: {explicit}")

    preferred_order = (
        ("coop_e2e_master", "coop_2states_2026-10-30_11-37-44", "coop_smoke_test", "coop_autosave")
        if actions_enabled
        else ("coop_smoke_test", "coop_autosave")
    )
    for preferred in preferred_order:
        if (save_coop / preferred).is_dir():
            return preferred, save_coop / preferred
    dirs = [d for d in save_coop.iterdir() if d.is_dir() and d.name != "_e2e_run_tmp"] if save_coop.is_dir() else []
    if not dirs:
        raise FileNotFoundError(f"No co-op saves found in {save_coop}")
    dirs.sort(key=lambda d: d.stat().st_mtime, reverse=True)
    return dirs[0].name, dirs[0]


def prepare_ephemeral_save_copy(host_dir: Path, src_dir: Path, mode_override: Optional[int]) -> Path:
    save_coop = host_dir / "media_soviet" / "save_coop"
    dst_dir = save_coop / "_e2e_run_tmp"
    if dst_dir.exists():
        shutil.rmtree(dst_dir, ignore_errors=True)
    sz_mb = _dir_size_bytes(src_dir) / (1024.0 * 1024.0)
    if sz_mb >= 150.0:
        print(f"[INFO] Cloning save [{src_dir.name}] ({sz_mb:.1f} MB) -> {dst_dir.name} ...", flush=True)
    shutil.copytree(src_dir, dst_dir)
    if mode_override is not None:
        ini_path = dst_dir / "republicmp_coop.ini"
        if ini_path.is_file():
            text = ini_path.read_text(encoding="utf-8", errors="replace")
            if re.search(r"(?m)^coop_mode=", text):
                text = re.sub(r"(?m)^coop_mode=.*$", f"coop_mode={mode_override}", text)
            else:
                text = text.rstrip("\r\n") + f"\ncoop_mode={mode_override}\n"
            ini_path.write_text(text, encoding="utf-8")
        else:
            ini_path.write_text(f"[coop]\ncoop_mode={mode_override}\n", encoding="utf-8")
    return dst_dir


def read_appended_text(path: Path, offset: int) -> Tuple[str, int]:
    if not path.is_file():
        return "", offset
    sz = path.stat().st_size
    if sz < offset:
        offset = 0  # rotated / recreated log
    if sz == offset:
        return "", offset
    with path.open("rb") as f:
        f.seek(offset)
        raw = f.read(sz - offset)
    return raw.decode("utf-8", errors="replace"), sz


def print_diag_tail(path: Path, label: str, max_lines: int = 40) -> None:
    print(f"--- Last {max_lines} lines of {label} ({path}) ---", flush=True)
    if not path.is_file():
        print("  <missing>", flush=True)
        return
    try:
        lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
    except OSError as exc:
        print(f"  <read error: {exc}>", flush=True)
        return
    for line in lines[-max_lines:]:
        print(f"  {line}", flush=True)


LOCKSTEP_LINE_RE = re.compile(
    r"Lockstep:\s*Tick=(\d+)\s*\|\s*MatchedTick=(\d+)\s*\|\s*Paused=(\d+)\s*\|\s*Speed=(\d+).*?Desync='([^']*)'"
)
LOCKSTEP_PERF_RE = re.compile(r"Lockstep:.*?\bBehind=(\d+)\s*\|\s*Stalls=(\d+)s")
PERFRND_VQ_RE = re.compile(r"PerfRnd:.*?\bVQ=(\d+)\(([\d.]+)ms\s+max=([\d.]+)\)")
HELDFRAME_RE = re.compile(
    r"HeldFrame:.*?\bBeats=(\d+).*TickDebt=([\d.]+).*SubTickAlpha=([\d.]+).*Drawn=(\d+).*Fallbacks=(\d+)\s*\|\s*RestoreRefusals=(\d+)"
)
STATE_RE = re.compile(r"\bState=([A-Z0-9_]+)")
SMOKE_DISC_RE = re.compile(r"\[SMOKE_DISCOVERY\]\s*(.*)")
SMOKE_TICK_RE = re.compile(r"\[SMOKE_TICK\]\s*tick=(\d+)")
SMOKE_ACT_RE = re.compile(
    r"\[SMOKE_ACT\]\s*step=(\S+)\s+role=(\S+)\s+status=(SUBMITTED|VERIFIED|SKIPPED|FAILED)(?:\s+detail=(.*))?"
)
SMOKE_LATENCY_RE = re.compile(
    r"\[SMOKE_LATENCY\]\s*step=(\S+)\s+role=(\S+)\s+submit_ms=(\d+)\s+apply_ms=(\d+)\s+latency_ms=(\d+)"
)
SMOKE_PARITY_RE = re.compile(
    r"\[SMOKE_PARITY\]\s*tag=(\S+)\s+role=(\S+)\s+tick=(\d+)\s+all=([0-9A-Fa-f]+)\s+"
    r"bld=(-?\d+)\s+con=(-?\d+)\s+veh=(-?\d+)\s+cit=(-?\d+)\s+lines=(-?\d+)\s+loans=(-?\d+)\s+"
    r"net=([0-9A-Fa-f]+)\s+rub=(\S+)\s+usd=(\S+)"
)
FORBIDDEN_PATTERNS = [
    ("VEH_EX", re.compile(r"\bVEH_EX\b")),
    ("ACCESS_VIOLATION", re.compile(r"EXCEPTION_ACCESS_VIOLATION")),
    ("INVALID_ACK", re.compile(r"NETWORK:\s*invalid ACK")),
    ("PURCHASE_REFUSED", re.compile(r"PURCHASE:\s*refused")),
]


def scan_forbidden_lines(text: str, role: str) -> Optional[str]:
    for line in text.splitlines():
        if "Desync='" in line and "Desync=''" not in line:
            return f"[{role}] Non-empty desync reported: {line.strip()}"
        for label, rx in FORBIDDEN_PATTERNS:
            if rx.search(line):
                return f"[{role}] Forbidden {label} log line: {line.strip()}"
    return None


@dataclass
class RolePerfStats:
    max_vq_ms: float = 0.0
    max_vq_count: int = 0
    vq_samples: int = 0
    first_beats: Optional[int] = None
    last_beats: Optional[int] = None
    accum_beats: int = 0
    first_drawn: Optional[int] = None
    last_drawn: Optional[int] = None
    accum_drawn: int = 0
    held_samples: int = 0
    alpha_pinned_samples: int = 0
    max_fallbacks: int = 0
    max_restore_refusals: int = 0


@dataclass
class SmokeState:
    host_in_game: bool = False
    client_in_game: bool = False
    join_elapsed_s: Optional[float] = None
    in_game_t0: Optional[float] = None
    start_tick: Optional[int] = None
    max_host_tick: int = 0
    max_matched_tick: int = 0
    last_raw_host_tick: Optional[int] = None
    ticks_before_resync: int = 0
    post_resync_active: bool = False
    resync_in_progress: bool = False
    resync_saw_reset: bool = False
    resync_verified: bool = False
    resync_completed_count: int = 0
    reconnect_in_progress: bool = False
    reconnect_done: bool = False
    last_paused: int = 0
    last_speed: int = 2
    last_progress_time: float = field(default_factory=time.monotonic)
    base_stats_captured: bool = False
    warmed_captured: bool = False
    host_base: ProcessStats = (None, None, None)
    client_base: ProcessStats = (None, None, None)
    warmed_host: ProcessStats = (None, None, None)
    warmed_client: ProcessStats = (None, None, None)
    host_end: ProcessStats = (None, None, None)
    client_end: ProcessStats = (None, None, None)
    act_states: Dict[Tuple[str, str], str] = field(default_factory=dict)
    parity_samples: Dict[Tuple[str, str], Dict[str, str]] = field(default_factory=dict)
    parity_verified_tags: List[str] = field(default_factory=list)
    autosave_seen: bool = False
    autosave_cum_tick: int = 0
    autosave_verified: bool = False
    host_perf: RolePerfStats = field(default_factory=RolePerfStats)
    client_perf: RolePerfStats = field(default_factory=RolePerfStats)
    max_behind: int = 0
    first_stalls_s: Optional[int] = None
    max_stalls_s: int = 0
    client_action_latencies_ms: List[int] = field(default_factory=list)

    def current_phase_ticks(self) -> int:
        if self.start_tick is None or self.max_host_tick < self.start_tick:
            return 0
        return self.max_host_tick - self.start_tick

    def cumulative_ticks(self) -> int:
        return self.ticks_before_resync + self.current_phase_ticks()

    def post_resync_ticks(self) -> int:
        if not self.post_resync_active:
            return 0
        return self.current_phase_ticks()


def _handle_smoke_parity_event(state: SmokeState, m: re.Match[str]) -> Optional[str]:
    tag = m.group(1)
    role = m.group(2)
    sample = {
        "tick": m.group(3),
        "all": m.group(4).upper(),
        "bld": m.group(5),
        "con": m.group(6),
        "veh": m.group(7),
        "cit": m.group(8),
        "lines": m.group(9),
        "loans": m.group(10),
        "net": m.group(11).upper(),
        "rub": m.group(12),
        "usd": m.group(13),
    }
    state.parity_samples[(tag, role)] = sample
    other_role = "CLIENT" if role == "HOST" else "HOST"
    other = state.parity_samples.get((tag, other_role))
    if other is not None:
        diffs = [f"{k}(HOST={state.parity_samples[(tag, 'HOST')][k]} vs CLI={state.parity_samples[(tag, 'CLIENT')][k]})"
                 for k in ("tick", "all", "bld", "con", "veh", "cit", "lines", "loans", "net", "rub", "usd")
                 if state.parity_samples[(tag, "HOST")][k] != state.parity_samples[(tag, "CLIENT")][k]]
        if diffs:
            return f"[PARITY] HOST != CLIENT mismatch at tag={tag}: " + ", ".join(diffs)
        if tag not in state.parity_verified_tags:
            state.parity_verified_tags.append(tag)
        print(
            f"[PARITY] {tag} MATCHED tick={sample['tick']} all={sample['all']} "
            f"bld={sample['bld']} veh={sample['veh']} cit={sample['cit']} "
            f"loans={sample['loans']} rub={sample['rub']}",
            flush=True,
        )
    return None


def _handle_smoke_act_event(
    state: SmokeState,
    role: str,
    step: str,
    act_role: str,
    status: str,
    detail: str,
    strict_actions: bool,
) -> Optional[str]:
    state.act_states[(step, act_role)] = status
    detail_suffix = f" detail={detail}" if detail else ""
    print(f"[ACT] [{role}] step={step} role={act_role} status={status}{detail_suffix}", flush=True)

    if status == "FAILED":
        return f"[{role}] Smoke action FAILED: step={step} role={act_role}{detail_suffix}"
    if strict_actions and status == "SKIPPED":
        return f"[{role}] Smoke action SKIPPED (--strict-actions): step={step} role={act_role}{detail_suffix}"

    if step == "LIVE_RESYNC" and status == "SUBMITTED" and not state.resync_in_progress:
        state.ticks_before_resync += state.current_phase_ticks()
        state.resync_in_progress = True
        state.resync_saw_reset = False
        state.resync_verified = False
        state.post_resync_active = False
        state.start_tick = None
        state.max_host_tick = 0
        state.max_matched_tick = 0
        state.last_progress_time = time.monotonic()
    elif step == "LIVE_RESYNC" and status == "VERIFIED":
        state.resync_verified = True
        state.resync_completed_count += 1
    return None


def _handle_lockstep_match(state: SmokeState, m: re.Match[str]) -> Optional[str]:
    tk = int(m.group(1))
    mk = int(m.group(2))
    state.last_paused = int(m.group(3))
    state.last_speed = int(m.group(4))
    desync = m.group(5)
    if desync:
        return f"[HOST] Lockstep desync: {desync}"

    if state.resync_in_progress:
        if state.last_raw_host_tick is not None and tk < state.last_raw_host_tick:
            state.resync_saw_reset = True
            state.max_host_tick = tk
            state.max_matched_tick = mk
        elif state.resync_saw_reset:
            if tk > state.max_host_tick:
                state.max_host_tick = tk
            if mk > state.max_matched_tick:
                state.max_matched_tick = mk
        state.last_raw_host_tick = tk
        state.last_progress_time = time.monotonic()
        return None

    state.last_raw_host_tick = tk
    if tk > state.max_host_tick or mk > state.max_matched_tick:
        state.last_progress_time = time.monotonic()
    if tk > state.max_host_tick:
        state.max_host_tick = tk
    if mk > state.max_matched_tick:
        state.max_matched_tick = mk
    if state.start_tick is None and state.host_in_game and state.client_in_game:
        state.start_tick = tk

    cum_mk = state.ticks_before_resync + max(0, mk - (state.start_tick or 0))
    if state.autosave_seen and not state.autosave_verified and cum_mk > state.autosave_cum_tick:
        state.autosave_verified = True
        print(
            f"[AUTOSAVE] Verified MatchedTick advancement past autosave "
            f"(cumMatchedTick={cum_mk} > {state.autosave_cum_tick})",
            flush=True,
        )
    return None


def _maybe_complete_resync(state: SmokeState) -> None:
    if (
        state.resync_in_progress
        and state.host_in_game
        and state.client_in_game
        and (state.resync_saw_reset or state.resync_verified)
    ):
        state.resync_in_progress = False
        state.post_resync_active = True
        if state.start_tick is None:
            state.start_tick = state.max_host_tick
        state.last_progress_time = time.monotonic()
        print(
            f"[RESYNC] Host & Client resumed IN_GAME "
            f"(ticksBefore={state.ticks_before_resync}, postStartTick={state.start_tick}, "
            f"postMaxTick={state.max_host_tick})",
            flush=True,
        )
    if state.reconnect_in_progress and state.host_in_game and state.client_in_game:
        state.reconnect_in_progress = False
        state.reconnect_done = True
        state.last_progress_time = time.monotonic()
        print(
            f"[RECONNECT] Client rejoined & both IN_GAME at cumTick={state.cumulative_ticks()}",
            flush=True,
        )


def process_log_chunk(
    state: SmokeState,
    key: str,
    role: str,
    complete: str,
    strict_actions: bool,
) -> Optional[str]:
    bad = scan_forbidden_lines(complete, role)
    if bad:
        return bad
    if key not in ("HOST_DIAG", "CLI_DIAG", "HOST_LOAD"):
        return None

    for raw_line in complete.splitlines():
        line = raw_line.rstrip("\r\n")
        if key in ("HOST_DIAG", "HOST_LOAD") and "COOP_META: saved" in line and "coop_autosave" in line:
            cur_cum = state.cumulative_ticks()
            if cur_cum > 0 and (not state.autosave_seen or cur_cum != state.autosave_cum_tick):
                state.autosave_seen = True
                state.autosave_cum_tick = cur_cum
                state.autosave_verified = False
                print(f"[AUTOSAVE] Observed COOP_META: saved at cumTick={cur_cum}", flush=True)

        if key not in ("HOST_DIAG", "CLI_DIAG"):
            continue

        m_disc = SMOKE_DISC_RE.search(line)
        if m_disc:
            print(f"[DISC] [{role}] {m_disc.group(1).strip()}", flush=True)

        m_act = SMOKE_ACT_RE.search(line)
        if m_act:
            err = _handle_smoke_act_event(
                state,
                role,
                m_act.group(1),
                m_act.group(2),
                m_act.group(3),
                (m_act.group(4) or "").strip(),
                strict_actions,
            )
            if err:
                return err

        m_par = SMOKE_PARITY_RE.search(line)
        if m_par:
            err = _handle_smoke_parity_event(state, m_par)
            if err:
                return err

        m_state = STATE_RE.search(line)
        if m_state:
            st_name = m_state.group(1)
            if key == "HOST_DIAG":
                new_in_game = (st_name == "HOST_IN_GAME")
                if state.resync_in_progress and not new_in_game:
                    state.resync_saw_reset = True
                state.host_in_game = new_in_game
            else:
                new_in_game = (st_name == "CLIENT_IN_GAME")
                if state.resync_in_progress and not new_in_game:
                    state.resync_saw_reset = True
                state.client_in_game = new_in_game

        m_lat = SMOKE_LATENCY_RE.search(line)
        if m_lat:
            lat_step = m_lat.group(1)
            lat_role = m_lat.group(2)
            lat_ms = int(m_lat.group(5))
            if lat_role == "CLIENT":
                state.client_action_latencies_ms.append(lat_ms)
            print(f"[LATENCY] [{role}] step={lat_step} role={lat_role} latency={lat_ms}ms", flush=True)

        if key == "HOST_DIAG":
            m_stk = SMOKE_TICK_RE.search(line)
            if m_stk and not state.resync_in_progress:
                stk = int(m_stk.group(1))
                if stk > state.max_host_tick:
                    state.max_host_tick = stk
                    state.last_progress_time = time.monotonic()
            m_ls = LOCKSTEP_LINE_RE.search(line)
            if m_ls:
                err = _handle_lockstep_match(state, m_ls)
                if err:
                    return err
            elif "Lockstep:" in line:
                m_pause = re.search(r"\bPaused=(\d+)", line)
                if m_pause:
                    state.last_paused = int(m_pause.group(1))

        _record_steady_perf_line(state, key, line)
        _maybe_complete_resync(state)

    return None


def _is_steady_state(state: SmokeState) -> bool:
    return (
        state.host_in_game
        and state.client_in_game
        and not state.resync_in_progress
        and not state.reconnect_in_progress
        and state.last_paused == 0
    )


def _record_steady_perf_line(state: SmokeState, key: str, line: str) -> None:
    if not _is_steady_state(state):
        return
    if key == "HOST_DIAG":
        m_ls_perf = LOCKSTEP_PERF_RE.search(line)
        if m_ls_perf:
            behind = int(m_ls_perf.group(1))
            stalls_s = int(m_ls_perf.group(2))
            if behind > state.max_behind:
                state.max_behind = behind
            if state.first_stalls_s is None:
                state.first_stalls_s = stalls_s
            if stalls_s > state.max_stalls_s:
                state.max_stalls_s = stalls_s

    rp = state.host_perf if key == "HOST_DIAG" else state.client_perf
    m_vq = PERFRND_VQ_RE.search(line)
    if m_vq:
        vq_count = int(m_vq.group(1))
        vq_ms = float(m_vq.group(2))
        rp.vq_samples += 1
        if vq_count > rp.max_vq_count:
            rp.max_vq_count = vq_count
        if vq_ms > rp.max_vq_ms:
            rp.max_vq_ms = vq_ms

    m_hf = HELDFRAME_RE.search(line)
    if m_hf:
        beats = int(m_hf.group(1))
        alpha = float(m_hf.group(3))
        drawn = int(m_hf.group(4))
        fallbacks = int(m_hf.group(5))
        restore_refusals = int(m_hf.group(6))
        if rp.first_beats is None:
            rp.first_beats = beats
            rp.first_drawn = drawn
        elif rp.last_beats is not None and beats < rp.last_beats:
            rp.accum_beats += max(0, rp.last_beats - rp.first_beats)
            rp.accum_drawn += max(0, (rp.last_drawn or 0) - (rp.first_drawn or 0))
            rp.first_beats = beats
            rp.first_drawn = drawn
        rp.last_beats = beats
        rp.last_drawn = drawn
        rp.held_samples += 1
        if alpha >= 0.979:
            rp.alpha_pinned_samples += 1
        if fallbacks > rp.max_fallbacks:
            rp.max_fallbacks = fallbacks
        if restore_refusals > rp.max_restore_refusals:
            rp.max_restore_refusals = restore_refusals


def _role_held_deltas(rp: RolePerfStats) -> Tuple[float, int]:
    if (
        rp.held_samples < 4
        or rp.first_beats is None
        or rp.last_beats is None
        or rp.first_drawn is None
        or rp.last_drawn is None
    ):
        return 0.0, 0
    d_beats = rp.accum_beats + max(0, rp.last_beats - rp.first_beats)
    d_drawn = rp.accum_drawn + max(0, rp.last_drawn - rp.first_drawn)
    avg_fps = d_beats / (5.0 * max(1, rp.held_samples - 1))
    return avg_fps, d_drawn


def evaluate_perf_gates(state: SmokeState) -> Tuple[List[str], str]:
    failures: List[str] = []
    role_summaries: List[str] = []

    for rname, rp in (("HOST", state.host_perf), ("CLIENT", state.client_perf)):
        if rp.max_vq_ms > 150.0:
            failures.append(f"{rname} steady-state max_vq_ms={rp.max_vq_ms:.2f}ms > 150.0ms")
        if rp.max_vq_count > 50000:
            failures.append(f"{rname} steady-state max_vq_count={rp.max_vq_count} > 50000")
        if rp.max_fallbacks > 0:
            failures.append(f"{rname} HeldFrame max_fallbacks={rp.max_fallbacks} > 0")
        if rp.max_restore_refusals > 0:
            failures.append(f"{rname} HeldFrame max_restore_refusals={rp.max_restore_refusals} > 0")

        avg_fps, d_drawn = _role_held_deltas(rp)
        if rp.held_samples >= 4:
            if rname == "HOST" and (rp.alpha_pinned_samples / float(rp.held_samples)) > 0.50:
                failures.append(
                    f"HOST SubTickAlpha>=0.979 ratio={rp.alpha_pinned_samples}/{rp.held_samples} "
                    f"({rp.alpha_pinned_samples / float(rp.held_samples):.2f}) > 0.50"
                )
            if avg_fps > 35.0 and d_drawn == 0:
                failures.append(
                    f"{rname} HeldFrame avg_fps={avg_fps:.1f} > 35.0 with dDrawn=0 (samples={rp.held_samples})"
                )

        extra = f"Behind={state.max_behind},Stalls={state.first_stalls_s or 0}->{state.max_stalls_s}s," if rname == "HOST" else ""
        role_summaries.append(
            f"{rname}({extra}VQ={rp.max_vq_count}/{rp.max_vq_ms:.2f}ms[n={rp.vq_samples}],"
            f"Held[n={rp.held_samples},fps={avg_fps:.1f},dDrawn={d_drawn},"
            f"pin={rp.alpha_pinned_samples}/{rp.held_samples},fb={rp.max_fallbacks},rr={rp.max_restore_refusals}])"
        )

    if state.max_behind > 16:
        failures.append(f"HOST steady-state max_behind={state.max_behind} > 16")

    if state.client_action_latencies_ms:
        lats = sorted(state.client_action_latencies_ms)
        lat_min = lats[0]
        lat_med = float(statistics.median(lats))
        lat_max = lats[-1]
        if lat_med > 600.0:
            failures.append(
                f"CLIENT action latency median={lat_med:.0f}ms > 600ms (min={lat_min}, max={lat_max}, n={len(lats)})"
            )
        if lat_max > 1200:
            failures.append(
                f"CLIENT action latency max={lat_max}ms > 1200ms (min={lat_min}, med={lat_med:.0f}, n={len(lats)})"
            )
        lat_summary = f"Lat(n={len(lats)},min={lat_min}ms,med={lat_med:.0f}ms,max={lat_max}ms)"
    else:
        lat_summary = "Lat(n=0)"

    status = "PASS" if not failures else f"FAIL({len(failures)}: {'; '.join(failures)})"
    summary = " | ".join(role_summaries + [lat_summary, f"Status={status}"])
    return failures, summary


def _fmt_int(v: Optional[int]) -> str:
    return str(v) if v is not None else ""


def _fmt_float(v: Optional[float]) -> str:
    return f"{v:.1f}" if v is not None else ""


def _fmt_stat_int(v: Optional[int]) -> str:
    return str(v) if v is not None else "n/a"


def _fmt_stat_float(v: Optional[float]) -> str:
    return f"{v:.1f}" if v is not None else "n/a"


def write_csv_sample(
    writer: Any,
    csv_file: TextIO,
    elapsed_s: float,
    state: SmokeState,
    host_stats: ProcessStats,
    client_stats: ProcessStats,
) -> None:
    writer.writerow([
        f"{elapsed_s:.1f}",
        state.max_host_tick,
        state.max_matched_tick,
        _fmt_int(host_stats[0]),
        _fmt_int(client_stats[0]),
        _fmt_float(host_stats[1]),
        _fmt_float(client_stats[1]),
        _fmt_float(host_stats[2]),
        _fmt_float(client_stats[2]),
        state.last_speed,
        state.last_paused,
    ])
    csv_file.flush()


def _check_role_leak(
    role: str,
    cur: ProcessStats,
    warmed: ProcessStats,
    max_handle_drift: int,
    max_ram_drift_mb: float,
) -> Optional[str]:
    cur_h, _cur_ws, cur_priv = cur
    warm_h, _warm_ws, warm_priv = warmed
    if max_handle_drift > 0 and cur_h is not None and warm_h is not None:
        drift_h = cur_h - warm_h
        if drift_h > max_handle_drift:
            return f"[LEAK] {role} handle drift +{drift_h} ({warm_h}->{cur_h}) exceeds max={max_handle_drift}"
    if max_ram_drift_mb > 0.0 and cur_priv is not None and warm_priv is not None:
        drift_mb = cur_priv - warm_priv
        if drift_mb > max_ram_drift_mb:
            return (
                f"[LEAK] {role} PrivateUsage RAM drift +{drift_mb:.1f} MB "
                f"({warm_priv:.1f}->{cur_priv:.1f} MB) exceeds max={max_ram_drift_mb:.1f} MB"
            )
    return None


def check_all_leaks(
    state: SmokeState,
    host_cur: ProcessStats,
    client_cur: ProcessStats,
    max_handle_drift: int,
    max_ram_drift_mb: float,
) -> Optional[str]:
    if not state.warmed_captured:
        return None
    # SOVIET64.exe retains ~20-28 native handles per LoadWorld reload (worker pools/events);
    # keep strict max_handle_drift (64) for steady-state ticks while scaling for explicit reloads.
    host_reloads = state.resync_completed_count + (1 if state.reconnect_done else 0)
    client_reloads = 0 if state.reconnect_done else state.resync_completed_count
    host_max_h = (max_handle_drift + 32 * host_reloads) if max_handle_drift > 0 else 0
    client_max_h = (max_handle_drift + 32 * client_reloads) if max_handle_drift > 0 else 0
    return (
        _check_role_leak("HOST", host_cur, state.warmed_host, host_max_h, max_ram_drift_mb)
        or _check_role_leak("CLIENT", client_cur, state.warmed_client, client_max_h, max_ram_drift_mb)
    )


def required_steps_for_profile(
    profile: str,
    resync: bool,
    lan_discovery: bool = False,
    reconnect_enabled: bool = False,
) -> Tuple[Tuple[str, str], ...]:
    if profile == "soak":
        return ()
    if profile == "lifecycle":
        steps: List[Tuple[str, str]] = []
        if lan_discovery:
            steps.append(("LAN_DISCOVERY_JOIN", "CLIENT"))
        if reconnect_enabled:
            steps.append(("RESYNC_TIMER_RESET", "CLIENT"))
        return tuple(steps)
    if profile == "chaos":
        steps = [
            ("CHAOS_OPS", "HOST"),
            ("CHAOS_OPS", "CLIENT"),
        ]
        if resync:
            steps.extend([
                ("LIVE_RESYNC", "HOST"),
                ("RESYNC_TIMER_RESET", "HOST"),
                ("RESYNC_TIMER_RESET", "CLIENT"),
            ])
        return tuple(steps)

    common = [
        ("DIVERGENT_CAMERAS", "HOST"),
        ("DIVERGENT_CAMERAS", "CLIENT"),
        ("PLACE_DEPOT_HOST", "HOST"),
        ("PLACE_DEPOT_CLIENT", "CLIENT"),
        ("BUY_VEHICLE_HOST", "HOST"),
        ("BUY_VEHICLE_CLIENT", "CLIENT"),
        ("VEH_SELL_HOST", "HOST"),
        ("BLD_SETTING_WORKERS", "HOST"),
        ("INVITE_CITIZENS_HOST", "HOST"),
        ("INVITE_CITIZENS_CLIENT", "CLIENT"),
        ("CITY_RENAME", "HOST"),
        ("CITY_RENAME_RESTORE", "HOST"),
        ("DEMOLISH_TEST_BUILDINGS", "HOST"),
        ("SPEED_AND_PAUSE", "HOST"),
    ]
    if profile == "one_state":
        common.extend([
            ("ROAD_BUILD_HOST", "HOST"),
            ("FOOTPATH_JOIN_ROAD", "HOST"),
            ("ROAD_UPGRADE_HOST", "HOST"),
            ("ROAD_DEMOLISH_CLEANUP", "HOST"),
            ("ROAD_JOIN_HUB_HOST", "HOST"),
            ("ROAD_SIGN_PLACE_TOGGLE_HOST", "HOST"),
            ("CAPTURE_BLD_SWITCH", "HOST"),
            ("CAPTURE_VEH_SWITCH", "HOST"),
            ("CAPTURE_SETTING_DIFF", "HOST"),
        ])
    else:
        common.extend([
            ("PLACE_FOREIGN_REFUSED", "CLIENT"),
            ("STATE_TRANSFER_W2E", "HOST"),
            ("CONCURRENT_RESEARCH_HOST", "HOST"),
            ("CONCURRENT_RESEARCH_CLIENT", "CLIENT"),
        ])
    if profile == "full":
        common.extend([
            ("PLACE_BORDER_ZONE", "HOST"),
            ("PLACE_CONSTR_STOP_PAY", "HOST"),
            ("ROAD_BUILD_HOST", "HOST"),
            ("FOOTPATH_JOIN_ROAD", "HOST"),
            ("ROAD_UPGRADE_HOST", "HOST"),
            ("ROAD_DEMOLISH_CLEANUP", "HOST"),
            ("ROAD_JOIN_HUB_HOST", "HOST"),
            ("ROAD_SIGN_PLACE_TOGGLE_HOST", "HOST"),
            ("ROAD_JOIN_HUB_CLIENT", "CLIENT"),
            ("ROAD_SIGN_PLACE_TOGGLE_CLIENT", "CLIENT"),
            ("NET_POWER_BUILD_DEMOLISH", "HOST"),
            ("NET_PIPE_BUILD_DEMOLISH", "HOST"),
            ("NET_RAIL_BUILD_DEMOLISH", "HOST"),
            ("CAPTURE_BLD_SWITCH", "HOST"),
            ("CAPTURE_VEH_SWITCH", "HOST"),
            ("CAPTURE_SETTING_DIFF", "HOST"),
            ("CAPTURE_GAME_RULES_GUARD", "HOST"),
            ("VEH_ACTIONS_HOST", "HOST"),
            ("AUTO_REPLACE_SET_CLEAR", "HOST"),
            ("LINE_CREATE_DELETE", "HOST"),
            ("STATE_TRANSFER_BOTH", "HOST"),
            ("BANK_LOAN_HOST_RUB", "HOST"),
            ("BANK_LOAN_CLIENT_USD", "CLIENT"),
            ("TERRAIN_BRUSH_HOST", "HOST"),
            ("SAME_TICK_COLLISION_BURST", "HOST"),
            ("SAME_TICK_COLLISION_BURST", "CLIENT"),
        ])
    if resync:
        common.append(("LIVE_RESYNC", "HOST"))
        common.append(("RESYNC_TIMER_RESET", "HOST"))
        common.append(("RESYNC_TIMER_RESET", "CLIENT"))
    if lan_discovery:
        common.append(("LAN_DISCOVERY_JOIN", "CLIENT"))
    return tuple(common)


def required_parity_tags_for_profile(
    profile: str,
    resync: bool,
    resync_count: int = 1,
    reconnect_enabled: bool = False,
) -> Tuple[str, ...]:
    if profile == "soak":
        return ()
    if profile == "lifecycle":
        return ("BASELINE", "POST_RECONNECT") if reconnect_enabled else ("BASELINE",)
    if profile == "chaos":
        tags = ["BASELINE"]
        if resync:
            tags.append("POST_RESYNC")
            if resync_count >= 2:
                tags.append("POST_RESYNC_G2")
            if resync_count >= 3:
                tags.append("POST_RESYNC_G3")
        if reconnect_enabled:
            tags.append("POST_RECONNECT")
        return tuple(tags)
    tags = ["BASELINE", "AFTER_BLOCK1", "AFTER_BLOCK3", "AFTER_BLOCK4"]
    if profile in ("full", "one_state"):
        tags.append("AFTER_BLOCK2")
    if profile == "full":
        tags.append("AFTER_BURST")
    if resync:
        tags.extend(["PRE_RESYNC", "POST_RESYNC"])
        if profile == "full" and resync_count >= 2:
            tags.append("POST_RESYNC_G2")
    return tuple(tags)


def all_completion_criteria_met(state: SmokeState, args: argparse.Namespace, actions_enabled: bool) -> bool:
    if not state.base_stats_captured or state.start_tick is None or state.resync_in_progress or state.reconnect_in_progress:
        return False
    if state.cumulative_ticks() < args.ticks or state.max_matched_tick <= 0:
        return False
    reconnect_enabled = bool(args.reconnect_at > 0)
    if reconnect_enabled and not state.reconnect_done:
        return False
    if actions_enabled:
        if any(st == "SUBMITTED" for st in state.act_states.values()):
            return False
        if not any(st == "VERIFIED" for st in state.act_states.values()):
            return False
        if args.strict_actions:
            for key in required_steps_for_profile(args.profile, args.resync, args.lan_discovery, reconnect_enabled):
                if state.act_states.get(key) != "VERIFIED":
                    return False
            for tag in required_parity_tags_for_profile(args.profile, args.resync, args.resync_count, reconnect_enabled):
                if tag not in state.parity_verified_tags:
                    return False
    if args.resync:
        if state.resync_completed_count < args.resync_count:
            return False
        if state.act_states.get(("LIVE_RESYNC", "HOST")) != "VERIFIED":
            return False
        if state.post_resync_ticks() < 120:
            return False
    if args.expect_autosave:
        if not (state.autosave_seen and state.autosave_verified):
            return False
    return True


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description="Automated Dual-Window RepublicMP Live Smoke & Soak Runner")
    parser.add_argument("--ticks", type=int, default=360, help="Minimum simulated Lockstep ticks to verify (default: 360)")
    parser.add_argument("--save", default=None, help="Explicit save folder/path or 'auto-heavy' for largest compatible save")
    parser.add_argument("--timeout", type=int, default=240, help="Overall timeout in seconds (default: 240)")
    parser.add_argument("--speed", type=int, default=2, choices=(1, 2), help="Target Lockstep speed for Host auto-resume (default: 2)")
    parser.add_argument("--no-sync", action="store_true", help="Skip syncing DLLs from TesmioLoader/build before launch")
    parser.add_argument("--actions", action="store_true", help="Enable active smoke scenario (REPUBLICMP_SMOKE_ACTIONS=1)")
    parser.add_argument("--profile", default="quick", choices=("quick", "full", "one_state", "soak", "chaos", "lifecycle"),
                        help="Active smoke scenario profile (default: quick)")
    parser.add_argument("--mode", type=int, default=None, choices=(0, 1),
                        help="Override co-op mode in ephemeral save & REPUBLICMP_AUTO_MODE (0=OneState, 1=TwoStates)")
    parser.add_argument("--no-ephemeral-copy", action="store_true",
                        help="Mutate the selected save directly instead of cloning to _e2e_run_tmp")
    parser.add_argument("--resync", action="store_true", help="Enable live resync test (REPUBLICMP_SMOKE_RESYNC=1; implies --actions)")
    parser.add_argument("--resync-count", type=int, default=1, help="Number of consecutive live resyncs when --resync is active (default: 1)")
    parser.add_argument("--poison", action="store_true", help="Enable adversarial local-state divergence poisoner")
    parser.add_argument("--seed", type=int, default=20261130, help="Deterministic RNG seed (0 = random time seed; default: 20261130)")
    parser.add_argument("--reconnect-at", type=int, default=0, help="Drop and reconnect CLIENT at given cumTick (0 disables)")
    parser.add_argument("--lan-discovery", action="store_true", help="Connect CLIENT via real UDP LAN auto-discovery (REPUBLICMP_AUTO_JOIN=LAN)")
    parser.add_argument("--real-input", action="store_true", help="Send non-focus-stealing background Win32 PostMessageW input pulses")
    parser.add_argument("--foreground-ui", action="store_true", help="Opt-in: use SetForegroundWindow + SendInput (steals focus)")
    parser.add_argument("--strict-actions", action="store_true",
                        help="Fail on any SKIPPED step, missing required profile step, or missing [SMOKE_PARITY]")
    parser.add_argument("--strict-perf", action="store_true",
                        help="Enforce steady-state performance gates (VQ, Behind, HeldFrame, Client Action Latency)")
    parser.add_argument("--sample-interval", type=float, default=30.0, help="Soak telemetry & leak check interval in seconds (default: 30.0)")
    parser.add_argument("--report-csv", default=None, help="CSV output path for periodic soak telemetry")
    parser.add_argument("--max-handle-drift", type=int, default=64, help="Max handle drift above 60s warmed baseline; 0 disables (default: 64)")
    parser.add_argument("--max-ram-drift-mb", type=float, default=512.0, help="Max PrivateUsage MB drift above 60s warmed baseline; 0 disables (default: 512.0)")
    parser.add_argument("--stall-timeout", type=float, default=45.0, help="Abort on unpaused Lockstep stall in seconds; 0 disables (default: 45.0)")
    parser.add_argument("--expect-autosave", action="store_true", help="Require COOP_META: saved and subsequent MatchedTick advancement with Desync=''")
    return parser


def resolve_csv_path(repo_root: Path, report_csv: Optional[str], actions_enabled: bool, ticks: int) -> Optional[Path]:
    if report_csv is None:
        if actions_enabled or ticks >= 1000:
            return repo_root / "local" / "smoke_reports" / f"smoke_{time.strftime('%Y%m%d_%H%M%S')}.csv"
        return None
    if report_csv == "":
        return None
    return Path(report_csv)


def print_act_summary(act_states: Dict[Tuple[str, str], str]) -> None:
    if not act_states:
        print("[STAT] SMOKE_ACT: none", flush=True)
        return
    parts = [f"{step}({role})={status}" for (step, role), status in sorted(act_states.items())]
    print(f"[STAT] SMOKE_ACT ({len(parts)}): " + ", ".join(parts), flush=True)


def archive_failure_bundle(
    repo_root: Path,
    host_dir: Path,
    client_dir: Path,
    csv_path: Optional[Path],
    argv_list: Sequence[str],
    seed: int,
    failure_reason: str,
) -> Path:
    bundle_dir = repo_root / "local" / "smoke_reports" / f"fail_{time.strftime('%Y%m%d_%H%M%S')}_seed{seed}"
    bundle_dir.mkdir(parents=True, exist_ok=True)
    copy_pairs = [
        (host_dir / "RepublicMP_Diagnostics.log", "host_diag.log"),
        (host_dir / "tesmioloader.log", "host_loader.log"),
        (host_dir / "RepublicMP_LastCrash.log", "host_crash.log"),
        (client_dir / "RepublicMP_Diagnostics.log", "client_diag.log"),
        (client_dir / "tesmioloader.log", "client_loader.log"),
        (client_dir / "RepublicMP_LastCrash.log", "client_crash.log"),
    ]
    for src, dst_name in copy_pairs:
        if src.is_file():
            try:
                shutil.copy2(src, bundle_dir / dst_name)
            except OSError:
                pass
    if csv_path is not None and csv_path.is_file():
        try:
            shutil.copy2(csv_path, bundle_dir / csv_path.name)
        except OSError:
            pass
    repro_cmd = f"python {Path(__file__).name} " + " ".join(argv_list)
    if "--seed" not in argv_list:
        repro_cmd += f" --seed {seed}"
    (bundle_dir / "repro.txt").write_text(
        f"Reason: {failure_reason}\nSeed: {seed}\nRepro: {repro_cmd}\n",
        encoding="utf-8",
    )
    print(f"[BUNDLE] Failure diagnostics archived to: {bundle_dir}", flush=True)
    print(f"[REPRO]  {repro_cmd}", flush=True)
    return bundle_dir


def perform_client_reconnect(
    client_dir: Path,
    client_pi: PROCESS_INFORMATION,
    client_env: Dict[str, str],
    logs: Dict[str, Path],
    offsets: Dict[str, int],
    partials: Dict[str, str],
) -> Tuple[Optional[PROCESS_INFORMATION], Optional[str]]:
    print("[RECONNECT] Closing CLIENT cleanly via WM_CLOSE ...", flush=True)
    post_wm_close_to_pid(client_pi.dwProcessId)
    close_deadline = time.monotonic() + 15.0
    while time.monotonic() < close_deadline:
        if get_process_exit_code(client_pi.hProcess) is not None:
            kernel32.WaitForSingleObject(client_pi.hProcess, 5000)
            break
        time.sleep(0.25)
    else:
        kernel32.TerminateProcess(client_pi.hProcess, 1)
    kernel32.CloseHandle(client_pi.hProcess)

    if (client_dir / "RepublicMP_LastCrash.log").is_file():
        return None, "[CLIENT] RepublicMP_LastCrash.log created on clean disconnect before reconnect!"

    for key in ("CLI_DIAG", "CLI_LOAD"):
        p = logs[key]
        if p.is_file():
            try:
                p.replace(p.with_name(p.name + ".pre_reconnect"))
            except OSError:
                pass
        offsets[key] = 0
        partials[key] = ""

    time.sleep(4.0)
    reconn_env = dict(client_env)
    reconn_env["REPUBLICMP_SMOKE_RECONNECT_PHASE"] = "1"
    new_pi = launch_game_process(client_dir / "SOVIET64.exe", client_dir, reconn_env)
    print(f"[RECONNECT] Relaunched CLIENT pid={new_pi.dwProcessId} (awaiting rejoin)...", flush=True)
    return new_pi, None


def main(argv: Optional[List[str]] = None) -> int:
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass

    argv_list = list(sys.argv[1:] if argv is None else argv)
    args = build_parser().parse_args(argv_list)
    actions_enabled = bool(args.actions or args.resync or args.profile != "quick")
    effective_seed = args.seed if args.seed > 0 else (int(time.time()) & 0x7FFFFFFF)
    if args.resync_count > 1 and not args.resync:
        args.resync = True
        actions_enabled = True

    repo_root = Path(__file__).resolve().parent.parent
    host_dir = repo_root / "local" / "test-host"
    client_dir = repo_root / "local" / "test-client"

    existing = check_no_existing_soviet64(wait_seconds=5.0)
    if existing:
        print(f"[FAIL] SOVIET64.exe is already running: {existing}", flush=True)
        return 1

    normalize_coop_save_bank(host_dir)
    normalize_coop_save_bank(client_dir)

    if not args.no_sync:
        sync_testbed_binaries(repo_root, host_dir, client_dir)

    src_save_name, src_save_dir = resolve_smoke_save(host_dir, args.save, actions_enabled)
    ephemeral_dir: Optional[Path] = None
    launch_save_name = src_save_name
    if (actions_enabled or args.mode is not None or args.save) and not args.no_ephemeral_copy:
        ephemeral_dir = prepare_ephemeral_save_copy(host_dir, src_save_dir, args.mode)
        launch_save_name = ephemeral_dir.name
    csv_path = resolve_csv_path(repo_root, args.report_csv, actions_enabled, args.ticks)
    print(
        f"[INFO] Selected save: [{src_save_name}] (launch={launch_save_name}) | Profile={args.profile} | "
        f"Mode={args.mode if args.mode is not None else 'save'} | Seed={effective_seed} | "
        f"Poison={int(args.poison)} | RealInput={int(args.real_input)} | FgUI={int(args.foreground_ui)} | "
        f"LAN={int(args.lan_discovery)} | ReconnectAt={args.reconnect_at} | "
        f"Resync={int(args.resync)}x{args.resync_count if args.resync else 0} | Target=+{args.ticks} | Timeout={args.timeout}s",
        flush=True,
    )
    if csv_path is not None:
        print(f"[INFO] Soak CSV telemetry: {csv_path}", flush=True)

    for d in (host_dir, client_dir):
        crash_marker = d / "RepublicMP_LastCrash.log"
        if crash_marker.is_file():
            crash_marker.unlink()

    logs = {
        "HOST_DIAG": host_dir / "RepublicMP_Diagnostics.log",
        "HOST_LOAD": host_dir / "tesmioloader.log",
        "CLI_DIAG": client_dir / "RepublicMP_Diagnostics.log",
        "CLI_LOAD": client_dir / "tesmioloader.log",
    }
    for p in logs.values():
        if p.is_file():
            backup = p.with_name(p.name + ".pre_smoke")
            try:
                p.replace(backup)
            except OSError:
                pass
    offsets = {k: 0 for k in logs}
    partials = {k: "" for k in logs}

    csv_file: Optional[TextIO] = None
    csv_writer: Any = None
    if csv_path is not None:
        csv_path.parent.mkdir(parents=True, exist_ok=True)
        csv_file = csv_path.open("w", newline="", encoding="utf-8")
        csv_writer = csv.writer(csv_file)
        csv_writer.writerow([
            "elapsed_s", "host_tick", "matched_tick",
            "host_handles", "client_handles",
            "host_ws_mb", "client_ws_mb",
            "host_private_mb", "client_private_mb",
            "speed", "paused",
        ])
        csv_file.flush()

    host_env = {
        "REPUBLICMP_ROLE": "HOST",
        "REPUBLICMP_AUTO_HOST": "1",
        "REPUBLICMP_AUTO_SAVE": launch_save_name,
        "REPUBLICMP_AUTO_SPEED": str(args.speed),
        "REPUBLICMP_SMOKE_PROFILE": args.profile,
        "REPUBLICMP_SMOKE_SEED": str(effective_seed),
    }
    client_env = {
        "REPUBLICMP_ROLE": "CLIENT",
        "REPUBLICMP_AUTO_JOIN": "LAN" if args.lan_discovery else "1",
        "REPUBLICMP_SMOKE_PROFILE": args.profile,
        "REPUBLICMP_SMOKE_SEED": str(effective_seed),
    }
    if args.mode is not None:
        host_env["REPUBLICMP_AUTO_MODE"] = str(args.mode)
    if actions_enabled:
        host_env["REPUBLICMP_SMOKE_ACTIONS"] = "1"
        client_env["REPUBLICMP_SMOKE_ACTIONS"] = "1"
    if args.resync:
        host_env["REPUBLICMP_SMOKE_RESYNC"] = "1"
        client_env["REPUBLICMP_SMOKE_RESYNC"] = "1"
        host_env["REPUBLICMP_SMOKE_RESYNC_COUNT"] = str(args.resync_count)
        client_env["REPUBLICMP_SMOKE_RESYNC_COUNT"] = str(args.resync_count)
    if args.poison:
        host_env["REPUBLICMP_SMOKE_POISON"] = "1"
        client_env["REPUBLICMP_SMOKE_POISON"] = "1"

    t0 = time.monotonic()
    host_pi: Optional[PROCESS_INFORMATION] = None
    client_pi: Optional[PROCESS_INFORMATION] = None
    state = SmokeState(last_speed=args.speed, last_progress_time=t0)
    input_driver: Optional[RealInputDriver] = None
    if args.real_input or args.foreground_ui:
        input_driver = RealInputDriver(state, effective_seed, args.foreground_ui)
    last_sample_time = t0
    failure_reason: Optional[str] = None
    dump_diag_tails = False

    try:
        host_pi = launch_game_process(host_dir / "SOVIET64.exe", host_dir, host_env)
        time.sleep(1.5)
        client_pi = launch_game_process(client_dir / "SOVIET64.exe", client_dir, client_env)
        print(f"[PROC] Launched HOST pid={host_pi.dwProcessId} and CLIENT pid={client_pi.dwProcessId}", flush=True)
        if input_driver is not None:
            input_driver.set_pids(host_pi.dwProcessId, client_pi.dwProcessId)
            input_driver.start()
        deadline = t0 + float(args.timeout)
        while time.monotonic() < deadline:
            h_rc = get_process_exit_code(host_pi.hProcess)
            c_rc = get_process_exit_code(client_pi.hProcess) if client_pi is not None else None
            if h_rc is not None:
                failure_reason = f"HOST exited prematurely with code {h_rc}"
                break
            if c_rc is not None and not state.reconnect_in_progress:
                failure_reason = f"CLIENT exited prematurely with code {c_rc}"
                break

            for d, role in ((host_dir, "HOST"), (client_dir, "CLIENT")):
                if (d / "RepublicMP_LastCrash.log").is_file():
                    failure_reason = f"[{role}] RepublicMP_LastCrash.log appeared during smoke run!"
                    break
            if failure_reason:
                break

            for key, path in logs.items():
                chunk, offsets[key] = read_appended_text(path, offsets[key])
                if not chunk:
                    continue
                combined = partials[key] + chunk
                last_nl = combined.rfind("\n")
                if last_nl < 0:
                    partials[key] = combined
                    continue
                complete = combined[:last_nl + 1]
                partials[key] = combined[last_nl + 1:]

                role = "HOST" if key.startswith("HOST") else "CLIENT"
                err = process_log_chunk(state, key, role, complete, args.strict_actions)
                if err:
                    failure_reason = err
                    break
            if failure_reason:
                break

            now_mono = time.monotonic()
            if state.host_in_game and state.client_in_game and not state.base_stats_captured:
                state.base_stats_captured = True
                state.in_game_t0 = now_mono
                state.join_elapsed_s = now_mono - t0
                state.last_progress_time = now_mono
                last_sample_time = now_mono
                state.host_base = sample_process_stats(host_pi.hProcess)
                state.client_base = sample_process_stats(client_pi.hProcess)
                if state.start_tick is None:
                    state.start_tick = state.max_host_tick
                print(
                    f"[JOIN] Both Host & Client IN_GAME in {state.join_elapsed_s:.1f}s "
                    f"(startTick={state.start_tick}, hostHandles={_fmt_stat_int(state.host_base[0])}, "
                    f"cliHandles={_fmt_stat_int(state.client_base[0])})",
                    flush=True,
                )
                if csv_writer is not None and csv_file is not None:
                    write_csv_sample(csv_writer, csv_file, state.join_elapsed_s, state, state.host_base, state.client_base)

            if (
                args.reconnect_at > 0
                and state.base_stats_captured
                and not state.reconnect_done
                and not state.reconnect_in_progress
                and not state.resync_in_progress
                and state.cumulative_ticks() >= args.reconnect_at
                and client_pi is not None
            ):
                print(f"[RECONNECT] Dropping CLIENT at cumTick={state.cumulative_ticks()} ...", flush=True)
                state.reconnect_in_progress = True
                state.client_in_game = False
                if input_driver is not None:
                    input_driver.set_pids(host_pi.dwProcessId, None)
                new_cli_pi, reconn_err = perform_client_reconnect(client_dir, client_pi, client_env, logs, offsets, partials)
                client_pi = new_cli_pi
                if reconn_err or client_pi is None:
                    failure_reason = reconn_err or "Reconnect failed to relaunch CLIENT"
                    break
                if input_driver is not None:
                    input_driver.set_pids(host_pi.dwProcessId, client_pi.dwProcessId)
                state.last_progress_time = time.monotonic()

            if state.base_stats_captured and args.stall_timeout > 0.0:
                if state.resync_in_progress or state.reconnect_in_progress or state.last_paused != 0:
                    state.last_progress_time = now_mono
                else:
                    stalled_s = now_mono - state.last_progress_time
                    if stalled_s > args.stall_timeout:
                        failure_reason = (
                            f"Lockstep stall: no tick progress for {stalled_s:.1f}s "
                            f"(cumTicks={state.cumulative_ticks()}, hostTick={state.max_host_tick}, "
                            f"matchedTick={state.max_matched_tick}, paused={state.last_paused}, speed={state.last_speed})"
                        )
                        dump_diag_tails = True
                        break

            just_warmed = False
            if (
                state.base_stats_captured
                and not state.warmed_captured
                and state.host_in_game
                and state.client_in_game
                and not state.resync_in_progress
                and not state.reconnect_in_progress
                and client_pi is not None
                and state.in_game_t0 is not None
                and (now_mono - state.in_game_t0) >= 60.0
            ):
                state.warmed_host = sample_process_stats(host_pi.hProcess)
                state.warmed_client = sample_process_stats(client_pi.hProcess)
                state.warmed_captured = True
                just_warmed = True
                print(
                    f"[WARM] Warmed 60s baseline captured: "
                    f"HOST(h={_fmt_stat_int(state.warmed_host[0])}, ws={_fmt_stat_float(state.warmed_host[1])}MB, "
                    f"priv={_fmt_stat_float(state.warmed_host[2])}MB) | "
                    f"CLIENT(h={_fmt_stat_int(state.warmed_client[0])}, ws={_fmt_stat_float(state.warmed_client[1])}MB, "
                    f"priv={_fmt_stat_float(state.warmed_client[2])}MB)",
                    flush=True,
                )

            if (
                state.base_stats_captured
                and state.host_in_game
                and state.client_in_game
                and not state.resync_in_progress
                and not state.reconnect_in_progress
                and client_pi is not None
                and args.sample_interval > 0.0
                and (now_mono - last_sample_time) >= args.sample_interval
            ):
                last_sample_time = now_mono
                h_cur = state.warmed_host if just_warmed else sample_process_stats(host_pi.hProcess)
                c_cur = state.warmed_client if just_warmed else sample_process_stats(client_pi.hProcess)
                if csv_writer is not None and csv_file is not None:
                    write_csv_sample(csv_writer, csv_file, now_mono - t0, state, h_cur, c_cur)
                if state.warmed_captured and not just_warmed:
                    leak = check_all_leaks(state, h_cur, c_cur, args.max_handle_drift, args.max_ram_drift_mb)
                    if leak:
                        failure_reason = leak
                        break

            if all_completion_criteria_met(state, args, actions_enabled) and client_pi is not None:
                state.host_end = sample_process_stats(host_pi.hProcess)
                state.client_end = sample_process_stats(client_pi.hProcess)
                if csv_writer is not None and csv_file is not None:
                    write_csv_sample(csv_writer, csv_file, now_mono - t0, state, state.host_end, state.client_end)
                leak = check_all_leaks(state, state.host_end, state.client_end, args.max_handle_drift, args.max_ram_drift_mb)
                if leak:
                    failure_reason = leak
                    break
                perf_failures, _perf_summary = evaluate_perf_gates(state)
                if args.strict_perf and perf_failures:
                    failure_reason = "[PERF_GATES] " + "; ".join(perf_failures)
                    dump_diag_tails = True
                    break
                print(
                    f"[PASS] Smoke target reached: cumTicks={state.cumulative_ticks()} "
                    f"(phaseStart={state.start_tick} -> end={state.max_host_tick}, "
                    f"matchedTick={state.max_matched_tick}, postResyncTicks={state.post_resync_ticks()}, "
                    f"resyncs={state.resync_completed_count}, reconnected={int(state.reconnect_done)})",
                    flush=True,
                )
                break

            time.sleep(0.4)
        else:
            pending_acts = [f"{s}({r})" for (s, r), st in sorted(state.act_states.items()) if st == "SUBMITTED"]
            missing_acts = []
            missing_parity = []
            if actions_enabled and args.strict_actions:
                req_steps = required_steps_for_profile(args.profile, args.resync, args.lan_discovery, args.reconnect_at > 0)
                req_tags = required_parity_tags_for_profile(args.profile, args.resync, args.resync_count, args.reconnect_at > 0)
                missing_acts = [f"{s}({r})" for s, r in req_steps if state.act_states.get((s, r)) != "VERIFIED"]
                missing_parity = [t for t in req_tags if t not in state.parity_verified_tags]
            failure_reason = (
                f"Timed out after {args.timeout}s "
                f"(hostInGame={state.host_in_game}, clientInGame={state.client_in_game}, "
                f"cumTicks={state.cumulative_ticks()}, startTick={state.start_tick}, "
                f"maxHostTick={state.max_host_tick}, matchedTick={state.max_matched_tick}, "
                f"resyncs={state.resync_completed_count}/{args.resync_count if args.resync else 0}, "
                f"reconnDone={state.reconnect_done}, pendingActs={pending_acts}, "
                f"missingActs={missing_acts}, missingParity={missing_parity})"
            )
            dump_diag_tails = True
    finally:
        if input_driver is not None:
            input_driver.stop()
        if csv_file is not None:
            csv_file.close()
        if failure_reason:
            archive_failure_bundle(repo_root, host_dir, client_dir, csv_path, argv_list, effective_seed, failure_reason)
        if client_pi is not None:
            post_wm_close_to_pid(client_pi.dwProcessId)
        if host_pi is not None:
            post_wm_close_to_pid(host_pi.dwProcessId)
        close_deadline = time.monotonic() + 20.0
        for label, pi in (("CLIENT", client_pi), ("HOST", host_pi)):
            if pi is None:
                continue
            while time.monotonic() < close_deadline:
                rc = get_process_exit_code(pi.hProcess)
                if rc is not None:
                    kernel32.WaitForSingleObject(pi.hProcess, 5000)
                    print(f"[EXIT] {label} pid={pi.dwProcessId} closed cleanly (rc={rc})", flush=True)
                    break
                time.sleep(0.25)
            else:
                kernel32.TerminateProcess(pi.hProcess, 1)
                print(f"[WARN] {label} pid={pi.dwProcessId} did not exit cleanly within 20s after WM_CLOSE; terminated", flush=True)
            kernel32.CloseHandle(pi.hProcess)
        if ephemeral_dir is not None and ephemeral_dir.exists():
            shutil.rmtree(ephemeral_dir, ignore_errors=True)

    if dump_diag_tails:
        print_diag_tail(logs["HOST_DIAG"], "HOST_DIAG", 40)
        print_diag_tail(logs["CLI_DIAG"], "CLI_DIAG", 40)

    _, perf_summary = evaluate_perf_gates(state)

    if failure_reason:
        print(f"[FAIL] Live smoke test failed: {failure_reason}", flush=True)
        print_act_summary(state.act_states)
        print(f"[PERF_GATES] {perf_summary}", flush=True)
        return 1

    print(
        f"[STAT] HOST   handles={_fmt_stat_int(state.host_base[0])}->{_fmt_stat_int(state.host_end[0])} | "
        f"WS={_fmt_stat_float(state.host_base[1])}->{_fmt_stat_float(state.host_end[1])} MB | "
        f"Private={_fmt_stat_float(state.host_base[2])}->{_fmt_stat_float(state.host_end[2])} MB",
        flush=True,
    )
    print(
        f"[STAT] CLIENT handles={_fmt_stat_int(state.client_base[0])}->{_fmt_stat_int(state.client_end[0])} | "
        f"WS={_fmt_stat_float(state.client_base[1])}->{_fmt_stat_float(state.client_end[1])} MB | "
        f"Private={_fmt_stat_float(state.client_base[2])}->{_fmt_stat_float(state.client_end[2])} MB",
        flush=True,
    )
    if csv_path is not None:
        print(f"[STAT] CSV={csv_path}", flush=True)
    print_act_summary(state.act_states)
    print(f"[PERF_GATES] {perf_summary}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
