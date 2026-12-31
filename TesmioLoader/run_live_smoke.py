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
import contextlib
import csv
import ctypes
from ctypes import wintypes
from dataclasses import dataclass, field
import hashlib
import io
import os
import random
import re
import shutil
import stat
import statistics
import struct
import subprocess
import sys
import tempfile
import threading
import time
import _winapi
import winreg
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
SW_SHOWMINNOACTIVE = 7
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
user32.ShowWindowAsync.argtypes = [wintypes.HWND, ctypes.c_int]
user32.ShowWindowAsync.restype = wintypes.BOOL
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


def window_show_command(minimize: bool) -> int:
    return SW_SHOWMINNOACTIVE if minimize else SW_SHOWNOACTIVATE


def launch_game_process(
    exe_path: Path,
    work_dir: Path,
    extra_env: Dict[str, str],
    show_cmd: int = SW_SHOWNOACTIVATE,
    extra_cli_args: Sequence[str] = (),
) -> PROCESS_INFORMATION:
    si = STARTUPINFOW()
    si.cb = ctypes.sizeof(STARTUPINFOW)
    si.lpDesktop = "WinSta0\\Default"
    si.dwFlags = STARTF_USESHOWWINDOW
    si.wShowWindow = show_cmd

    pi = PROCESS_INFORMATION()
    env = dict(os.environ)
    env.update(extra_env)
    env_buf = build_unicode_env_block(env)

    cmd_line = f'"{exe_path}"' if not extra_cli_args else (f'"{exe_path}" ' + " ".join(extra_cli_args))
    flags = CREATE_NEW_PROCESS_GROUP | CREATE_UNICODE_ENVIRONMENT
    ok = kernel32.CreateProcessW(
        str(exe_path),
        cmd_line,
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


def minimize_process_windows(pid: int) -> int:
    minimized = 0
    for hwnd in find_hwnds_for_pid(pid):
        if user32.IsWindowVisible(hwnd) and not user32.IsIconic(hwnd):
            if user32.ShowWindowAsync(hwnd, SW_SHOWMINNOACTIVE):
                minimized += 1
    return minimized


class MinimizedWindowWatcher:
    def __init__(self, poll_interval_s: float = 0.2) -> None:
        self._poll_s = poll_interval_s
        self._lock = threading.Lock()
        self._pids: List[Optional[int]] = [None, None]
        self._stop = threading.Event()
        self._thread: Optional[threading.Thread] = None

    def set_pids(self, host_pid: Optional[int], *client_pids: Optional[int]) -> None:
        with self._lock:
            self._pids = [host_pid, *client_pids] if client_pids else [host_pid, None]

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
            while not self._stop.wait(self._poll_s):
                with self._lock:
                    pids = tuple(self._pids)
                for pid in pids:
                    if pid:
                        minimize_process_windows(pid)
        finally:
            if h_desk:
                user32.CloseDesktop(h_desk)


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

    def set_pids(self, host_pid: Optional[int], *client_pids: Optional[int]) -> None:
        with self._lock:
            self._pids = [host_pid, *client_pids] if client_pids else [host_pid, None]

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
                    pids = tuple(self._pids)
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


_ISOLATED_CLIENT_MEDIA_SUBDIRS = frozenset({
    "save",
    "save_coop",
    "save_sp",
    "saved_last",
    "save_cloud",
    "save_terraineditor",
    "workshop_subscribed",
    "workshop_wip",
    "screenshots",
})

_SKIP_EXTRA_CLIENT_ROOT_FILES = frozenset({
    "dinput8.dll",
    "tesmioloader.dll",
    "tesmiolauncher.exe",
    "tesmioloader.ini",
    "tesmioloader.log",
    "tesmioloader.prev.log",
    "republicmp_diagnostics.log",
    "republicmp_diagnostics.prev.log",
    "republicmp_lastcrash.log",
    "republicmp_prevcrashsent.marker",
    "republicmp_crash_sent.dat",
})


def _resolve_updater_ini_source(repo_root: Path, base_client_dir: Path) -> Optional[Path]:
    for cand in (
        repo_root / "TesmioLoader" / "build" / "plugins" / "republicmp_updater.ini",
        repo_root / "steam_workshop" / "content" / "TesmioLoader" / "build" / "plugins" / "republicmp_updater.ini",
        base_client_dir / "TesmioLoader" / "build" / "plugins" / "republicmp_updater.ini",
        base_client_dir / "plugins" / "republicmp_updater.ini",
    ):
        if cand.is_file():
            return cand
    return None


def provision_extra_client_testbed(
    repo_root: Path,
    base_client_dir: Path,
    target_client_dir: Path,
    client_idx: int = 2,
) -> None:
    if not base_client_dir.is_dir():
        raise FileNotFoundError(f"Base client testbed directory not found: {base_client_dir}")
    target_client_dir.mkdir(parents=True, exist_ok=True)

    # 1. Copy top-level engine executables/DLLs (SOVIET64.exe, C3DDLL64.dll, steam_api64.dll, etc.)
    for entry in base_client_dir.iterdir():
        if not entry.is_file():
            continue
        low = entry.name.lower()
        if (
            low in _SKIP_EXTRA_CLIENT_ROOT_FILES
            or low.endswith((".log", ".pre_smoke", ".pre_reconnect", ".marker", ".dat"))
        ):
            continue
        dst_file = target_client_dir / entry.name
        if not dst_file.is_file() or dst_file.stat().st_size != entry.stat().st_size:
            shutil.copy2(entry, dst_file)

    # 2. Isolated loader & plugin folders (root + TesmioLoader/build/plugins) so .mp_session_ini never races
    nested_build = target_client_dir / "TesmioLoader" / "build"
    nested_plugins = nested_build / "plugins"
    flat_plugins = target_client_dir / "plugins"
    nested_plugins.mkdir(parents=True, exist_ok=True)
    flat_plugins.mkdir(parents=True, exist_ok=True)

    build_src = repo_root / "TesmioLoader" / "build"
    rmp_src = build_src / "plugins" / "RepublicMP.dll"
    tl_src = build_src / "tesmioloader.dll"
    di_src = build_src / "dinput8.dll"
    if not rmp_src.is_file():
        rmp_src = base_client_dir / "plugins" / "RepublicMP.dll"
    if not tl_src.is_file():
        tl_src = base_client_dir / "tesmioloader.dll"
    if not di_src.is_file():
        di_src = base_client_dir / "dinput8.dll"

    for src, dst in (
        (di_src, target_client_dir / "dinput8.dll"),
        (tl_src, target_client_dir / "tesmioloader.dll"),
        (tl_src, nested_build / "tesmioloader.dll"),
        (rmp_src, flat_plugins / "RepublicMP.dll"),
        (rmp_src, nested_plugins / "RepublicMP.dll"),
    ):
        if src.is_file():
            shutil.copy2(src, dst)

    upd_src = _resolve_updater_ini_source(repo_root, base_client_dir)
    for upd_dst in (nested_plugins / "republicmp_updater.ini", flat_plugins / "republicmp_updater.ini"):
        if upd_src is not None:
            shutil.copy2(upd_src, upd_dst)
        elif not upd_dst.is_file():
            upd_dst.write_text("[updater]\ncurrent_version=1.8.33\n", encoding="utf-8")

    loader_ini_text = (
        "[tesmioloader]\n"
        f"game_exe={target_client_dir / 'SOVIET64.exe'}\n"
        "plugins =1\n"
        "version_check =0\n"
        "menu_patch =1\n\n"
        "[plugins]\n"
        "RepublicMP =1\n"
    )
    for ini_dst in (target_client_dir / "tesmioloader.ini", nested_build / "tesmioloader.ini"):
        if not ini_dst.is_file():
            ini_dst.write_text(loader_ini_text, encoding="utf-8")

    # 3. media_soviet: junction read-only game asset directories; create real isolated save directories!
    ms_src = base_client_dir / "media_soviet"
    ms_dst = target_client_dir / "media_soviet"
    ms_dst.mkdir(parents=True, exist_ok=True)
    for req_iso in ("save", "save_coop", "workshop_subscribed", "workshop_wip"):
        iso_path = ms_dst / req_iso
        if _is_win32_reparse_dir(iso_path):
            os.rmdir(iso_path)
        iso_path.mkdir(parents=True, exist_ok=True)

    if ms_src.is_dir():
        for entry in ms_src.iterdir():
            dst_entry = ms_dst / entry.name
            if entry.name.lower() in _ISOLATED_CLIENT_MEDIA_SUBDIRS:
                if _is_win32_reparse_dir(dst_entry):
                    os.rmdir(dst_entry)
                dst_entry.mkdir(parents=True, exist_ok=True)
            elif entry.is_dir() or _is_win32_reparse_dir(entry):
                if not dst_entry.exists() and not _is_win32_reparse_dir(dst_entry):
                    real_target = Path(os.path.realpath(str(entry)))
                    _winapi.CreateJunction(str(real_target), str(dst_entry))
            elif entry.is_file():
                if not dst_entry.is_file():
                    shutil.copy2(entry, dst_entry)

    print(f"[PROVISION] Verified isolated Client #{client_idx} testbed at: {target_client_dir}", flush=True)


def sync_testbed_binaries(
    repo_root: Path,
    host_dir: Path,
    client_dir: Path,
    *extra_client_dirs: Path,
) -> None:
    build_dir = repo_root / "TesmioLoader" / "build"
    pairs = [
        (build_dir / "plugins" / "RepublicMP.dll", Path("plugins") / "RepublicMP.dll"),
        (build_dir / "tesmioloader.dll", Path("tesmioloader.dll")),
        (build_dir / "dinput8.dll", Path("dinput8.dll")),
    ]
    all_targets = (host_dir, client_dir, *extra_client_dirs)
    for src, rel in pairs:
        if not src.is_file():
            raise FileNotFoundError(f"Built binary not found: {src}")
        src_hash = file_sha256(src)
        for dst_root in all_targets:
            dst = dst_root / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src, dst)
            if file_sha256(dst) != src_hash:
                raise RuntimeError(f"SHA256 verification failed after copy: {dst}")
            nested_build = dst_root / "TesmioLoader" / "build"
            if nested_build.is_dir() and rel.name in ("RepublicMP.dll", "tesmioloader.dll"):
                nested_dst = nested_build / rel
                nested_dst.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(src, nested_dst)
                if file_sha256(nested_dst) != src_hash:
                    raise RuntimeError(f"SHA256 verification failed after copy: {nested_dst}")
    upd_src = _resolve_updater_ini_source(repo_root, client_dir)
    if upd_src is not None:
        for extra_root in extra_client_dirs:
            for upd_rel in (
                Path("TesmioLoader") / "build" / "plugins" / "republicmp_updater.ini",
                Path("plugins") / "republicmp_updater.ini",
            ):
                upd_dst = extra_root / upd_rel
                upd_dst.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(upd_src, upd_dst)
    target_desc = "host & client" if not extra_client_dirs else f"host & {1 + len(extra_client_dirs)} clients"
    print(f"[SYNC] Synced & verified SHA256 for RepublicMP.dll, tesmioloader.dll, dinput8.dll -> {target_desc}.", flush=True)


def _dir_size_bytes(d: Path) -> int:
    return sum(f.stat().st_size for f in d.rglob("*") if f.is_file())


def normalize_coop_save_bank(inst_dir: Path, clear_client_backup: bool = False) -> None:
    ms = inst_dir / "media_soviet"
    save_dir = ms / "save"
    save_sp = ms / "save_sp"
    save_coop = ms / "save_coop"
    if save_sp.is_dir() and not save_coop.is_dir():
        if save_dir.is_dir():
            save_dir.rename(save_coop)
        save_sp.rename(save_dir)
    for bank in (save_coop, save_dir):
        if not bank.is_dir():
            continue
        for d in bank.iterdir():
            if not d.is_dir():
                continue
            if (
                d.name == "_e2e_run_tmp"
                or d.name.startswith("mp_syncsave_")
                or (clear_client_backup and d.name == "coop_client_backup")
            ):
                shutil.rmtree(d, ignore_errors=True)


_HEADER_BIN_DATA_OFFSET = 0x260
_HEADER_BIN_RECORD_SIZE = 0x80
_HEADER_BIN_VEH_COUNT_OFFSET = 0x1DC
_HEADER_BIN_BLD_COUNT_OFFSET = 0x1E0
_HEADER_BIN_SCRIPT_COUNT_OFFSET = 0x204
_REPUBLICMP_SELF_IDS = frozenset((3823543010, 3834234182))


def _parse_workshop_id_from_type_name(type_name: str) -> int:
    p = type_name.strip()
    if not p:
        return 0
    low = p.lower()
    if low.startswith("mirrorz_"):
        p = p[8:]
        low = p.lower()
    if low.startswith(("media_soviet/", "media_soviet\\")):
        p = p[13:]
        low = p.lower()
    if low.startswith(("workshop_subscribed/", "workshop_subscribed\\")):
        p = p[20:]
    elif low.startswith(("workshop_wip/", "workshop_wip\\")):
        p = p[13:]
    elif low.startswith(("workshop/", "workshop\\")):
        p = p[9:]
    slash_idx = min((i for i in (p.find("/"), p.find("\\")) if i >= 0), default=-1)
    if slash_idx <= 0 or slash_idx > 20:
        return 0
    digits = p[:slash_idx]
    if not digits.isdigit():
        return 0
    return int(digits)


def _is_valid_external_workshop_id(ws_id: int) -> bool:
    if ws_id <= 0 or ws_id in _REPUBLICMP_SELF_IDS:
        return False
    return 100000000 <= ws_id <= 99999999999


def _header_bin_has_workshop_mods(header_path: Path) -> bool:
    if not header_path.is_file():
        return False
    try:
        data = header_path.read_bytes()
    except OSError:
        return False
    if len(data) < _HEADER_BIN_DATA_OFFSET:
        return False
    veh_count = struct.unpack_from("<I", data, _HEADER_BIN_VEH_COUNT_OFFSET)[0]
    bld_count = struct.unpack_from("<I", data, _HEADER_BIN_BLD_COUNT_OFFSET)[0]
    script_count = struct.unpack_from("<I", data, _HEADER_BIN_SCRIPT_COUNT_OFFSET)[0]
    has_structured = veh_count > 0 or bld_count > 0 or script_count > 0
    if has_structured and bld_count <= 100000 and veh_count <= 100000 and script_count <= 100000:
        ascii_recs = bld_count + veh_count
        avail_ascii = (len(data) - _HEADER_BIN_DATA_OFFSET) // _HEADER_BIN_RECORD_SIZE
        recs_to_read = min(ascii_recs, avail_ascii)
        for idx in range(recs_to_read):
            off = _HEADER_BIN_DATA_OFFSET + idx * _HEADER_BIN_RECORD_SIZE
            raw_name = data[off : off + 100].split(b"\x00", 1)[0].decode("ascii", errors="ignore")
            if _is_valid_external_workshop_id(_parse_workshop_id_from_type_name(raw_name)):
                return True
        scripts_off = _HEADER_BIN_DATA_OFFSET + ascii_recs * _HEADER_BIN_RECORD_SIZE
        if script_count > 0 and scripts_off < len(data):
            avail_scripts = (len(data) - scripts_off) // 8
            for idx in range(min(script_count, avail_scripts)):
                ws_id = struct.unpack_from("<Q", data, scripts_off + idx * 8)[0]
                if _is_valid_external_workshop_id(ws_id):
                    return True
        return False
    avail_legacy = (len(data) - _HEADER_BIN_DATA_OFFSET) // _HEADER_BIN_RECORD_SIZE
    for idx in range(min(avail_legacy, 100000)):
        off = _HEADER_BIN_DATA_OFFSET + idx * _HEADER_BIN_RECORD_SIZE
        raw_name = data[off : off + 100].split(b"\x00", 1)[0].decode("ascii", errors="ignore")
        if _is_valid_external_workshop_id(_parse_workshop_id_from_type_name(raw_name)):
            return True
    return False


def _save_has_workshop_mods(save_dir: Path) -> bool:
    if (save_dir / "workshop_mods.txt").is_file():
        return True
    return _header_bin_has_workshop_mods(save_dir / "header.bin") or _header_bin_has_workshop_mods(
        save_dir / "headerE.bin"
    )


def _select_heavy_save_from_roots(roots: Sequence[Path]) -> Tuple[str, Path]:
    best_dir: Optional[Path] = None
    best_sz = -1
    for search_root in roots:
        if not search_root.is_dir():
            continue
        for d in search_root.iterdir():
            if not d.is_dir() or d.name == "_e2e_run_tmp":
                continue
            if not (d / "header.bin").is_file() or _save_has_workshop_mods(d):
                continue
            sz = _dir_size_bytes(d)
            if sz > best_sz:
                best_sz = sz
                best_dir = d
    if best_dir is None:
        raise FileNotFoundError("No compatible non-workshop heavy save found for --save auto-heavy")
    return best_dir.name, best_dir


def resolve_smoke_save(host_dir: Path, explicit: Optional[str], actions_enabled: bool = False) -> Tuple[str, Path]:
    save_coop = host_dir / "media_soviet" / "save_coop"
    save_sp = host_dir / "media_soviet" / "save"
    steam_save = Path(r"C:\Program Files (x86)\Steam\steamapps\common\SovietRepublic\media_soviet\save")
    steam_coop = Path(r"C:\Program Files (x86)\Steam\steamapps\common\SovietRepublic\media_soviet\save_coop")

    if explicit and explicit.lower() == "auto-heavy":
        return _select_heavy_save_from_roots((steam_save, save_sp, save_coop, steam_coop))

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


def _upsert_coop_ini_kv(ini_path: Path, key: str, value: int) -> None:
    if ini_path.is_file():
        text = ini_path.read_text(encoding="utf-8", errors="replace")
        pattern = rf"(?m)^{re.escape(key)}="
        if re.search(pattern, text):
            text = re.sub(rf"(?m)^{re.escape(key)}=.*$", f"{key}={value}", text)
        else:
            text = text.rstrip("\r\n") + f"\n{key}={value}\n"
        ini_path.write_text(text, encoding="utf-8")
    else:
        ini_path.write_text(f"[coop]\n{key}={value}\n", encoding="utf-8")


def prepare_ephemeral_save_copy(
    host_dir: Path,
    src_dir: Path,
    mode_override: Optional[int],
    border_orient_override: Optional[int] = None,
) -> Path:
    save_coop = host_dir / "media_soviet" / "save_coop"
    dst_dir = save_coop / "_e2e_run_tmp"
    if dst_dir.exists():
        shutil.rmtree(dst_dir, ignore_errors=True)
    sz_mb = _dir_size_bytes(src_dir) / (1024.0 * 1024.0)
    if sz_mb >= 150.0:
        print(f"[INFO] Cloning save [{src_dir.name}] ({sz_mb:.1f} MB) -> {dst_dir.name} ...", flush=True)
    shutil.copytree(src_dir, dst_dir)
    ini_path = dst_dir / "republicmp_coop.ini"
    if mode_override is not None:
        _upsert_coop_ini_kv(ini_path, "coop_mode", mode_override)
    if border_orient_override is not None:
        _upsert_coop_ini_kv(ini_path, "border_orientation", border_orient_override)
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
    for line in _read_log_tail_lines(path, max_lines):
        print(f"  {line}", flush=True)


LOCKSTEP_LINE_RE = re.compile(
    r"Lockstep:\s*Tick=(\d+)\s*\|\s*MatchedTick=(\d+)\s*\|\s*Paused=(\d+)\s*\|\s*Speed=(\d+).*?Desync='([^']*)'"
)
LOCKSTEP_PERF_RE = re.compile(r"Lockstep:.*?\bBehind=(\d+)\s*\|\s*Stalls=(\d+)s")
PERFRND_VQ_RE = re.compile(r"PerfRnd:.*?\bVQ=(\d+)\(([\d.]+)ms\s+max=([\d.]+)\)")
HELDFRAME_RE = re.compile(
    r"HeldFrame:.*?\bBeats=(\d+).*TickDebt=([\d.]+).*SubTickAlpha=([\d.]+).*Drawn=(\d+).*Fallbacks=(\d+)\s*\|\s*RestoreRefusals=(\d+)"
)
SOFTSYNC_IMM_RE = re.compile(r"SoftSync:.*?\bImmSweeps=(\d+)")
CONFLICT_CLEAN_MARKER = "Plugin/DLL conflict check: clean (0 conflicts)"
STATE_RE = re.compile(r"\bState=([A-Z0-9_]+)")
SMOKE_DISC_RE = re.compile(r"\[SMOKE_DISCOVERY\]\s*(.*)")
SMOKE_DISC_MODE_RE = re.compile(r"\bmode=(\d+)\b")
SMOKE_TICK_RE = re.compile(r"\[SMOKE_TICK\]\s*tick=(\d+)")
SMOKE_ACT_RE = re.compile(
    r"\[SMOKE_ACT\]\s*step=(\S+)\s+role=(\S+)\s+status=(SUBMITTED|VERIFIED|SKIPPED|FAILED)"
    r"(?:\s+gen=(\d+)\s+tick=(\d+))?(?:\s+detail=(.*))?"
)
SMOKE_LATENCY_RE = re.compile(
    r"\[SMOKE_LATENCY\]\s*step=(\S+)\s+role=(\S+)\s+submit_ms=(\d+)\s+apply_ms=(\d+)\s+latency_ms=(\d+)"
)
PARITY_BASE_KEYS = ("tick", "all", "bld", "con", "veh", "cit", "lines", "loans", "net", "rub", "usd")
PARITY_SUBSYS_KEYS = ("clk", "bldh", "conh", "vehh", "pos", "cith", "linh", "loanh", "rsch", "spc")
SMOKE_PARITY_RE = re.compile(
    r"\[SMOKE_PARITY\]\s*tag=(\S+)\s+role=(\S+)\s+tick=(\d+)\s+all=([0-9A-Fa-f]+)\s+"
    r"bld=(-?\d+)\s+con=(-?\d+)\s+veh=(-?\d+)\s+cit=(-?\d+)\s+lines=(-?\d+)\s+loans=(-?\d+)\s+"
    r"net=([0-9A-Fa-f]+)\s+rub=(\S+)\s+usd=(\S+)"
    r"(?:\s+clk=([0-9A-Fa-f]+)\s+bldh=([0-9A-Fa-f]+)\s+conh=([0-9A-Fa-f]+)\s+"
    r"vehh=([0-9A-Fa-f]+)\s+pos=([0-9A-Fa-f]+)\s+cith=([0-9A-Fa-f]+)\s+"
    r"linh=([0-9A-Fa-f]+)\s+loanh=([0-9A-Fa-f]+)\s+rsch=([0-9A-Fa-f]+)\s+spc=([0-9A-Fa-f]+))?"
)
SAVE_DELTA_HOST_RE = re.compile(
    r"\[SAVE_DELTA\]\s*host:\s*used=(\d+)\s+raw=(\d+)\s+archive=(\d+)\s+reused=(\d+)\s+"
    r"files=(\d+)\s+\(skipped=(\d+)\s+patched=(\d+)\s+full=(\d+)\)"
    r"(?:\s+aborts80=(\d+)\s+blkStream=(\d+)\s+packMs=(\d+)\s+reason=(\S+))?"
)
SAVE_DELTA_CLI_RE = re.compile(
    r"\[SAVE_DELTA\]\s*client:\s*used=(\d+)\s+verified=(\d+)\s+raw=(\d+)\s+archive=(\d+)\s+reused=(\d+)\s+"
    r"files=(\d+)\s+\(skipped=(\d+)\s+patched=(\d+)\s+full=(\d+)\)"
    r"(?:\s+applyMs=(\d+)\s+err=(\S+)(?:\s+failFile=\[([^\]]*)\])?)?"
)
SAVE_DELTA_MANIFEST_RE = re.compile(
    r"\[SAVE_DELTA\]\s*(manifest_build|manifest_recv|client:\s*sent manifest|host:\s*received manifest)\b(.*)"
)
NET_BULK_RE = re.compile(r"\[NET_BULK\]\s*(.*)")
NET_BULK_SUMMARY_RE = re.compile(
    r"\[NET_BULK\]\s+dir=(SEND|RECV)\s+transport=(\S+)\s+bytes=(\d+)\s+ms=(\d+)\s+"
    r"mbps=([0-9.]+)\s+window=(\d+)\s+peakInFlight=(\d+)\s+winWaits=(\d+)\((\d+)ms\)\s+"
    r"acks=(\d+)\s+chunks=(\d+)\s+ok=(\d+)\s+err=(\S+)"
)
NET_ACK_PACED_RE = re.compile(r"NETWORK:\s*finished ACK-paced\s+(.*)")
LOCKSTEP_NET_RE = re.compile(
    r"\[LOCKSTEP_NET\]\s+(silence_warn|disconnect_diag)\s+role=(\S+)\s+(?:reason=(\S+)\s+)?silenceMs=(\d+)\s+limitMs=(\d+)\s+(.*)"
)
PREV_CRASH_REMLOG_RE = re.compile(
    r"(?:\[REMLOG\s*\].*?\breason='?(HOST_PREV_CRASH|PREV_CRASH)'?|\breason='(HOST_PREV_CRASH|PREV_CRASH)')"
)
UI_MIRROR_LINE_RE = re.compile(
    r"^(?:\[\d{4}-\d{2}-\d{2}\s+\d{2}:\d{2}:\d{2}\.\d{3}\]\s+\[TID:\d+\]\s+)?\[UI\s*\]\s"
)
FORBIDDEN_PATTERNS = [
    ("SAVE_LOAD_FAILED", re.compile(r"SAVE_LOAD:\s+WaitForLoadToFinish failed\b")),
    ("CRASH_CATEGORY", re.compile(r"\[CRASH\s*\]")),
    ("VEH_UEF_EXCEPTION", re.compile(r"\[(VEH|UEF)\]\s+EXCEPTION\s+0x[0-9A-Fa-f]+")),
    ("TERMINATE", re.compile(r"\[TERMINATE\]\s+std::terminate")),
    ("ACCESS_VIOLATION", re.compile(r"EXCEPTION_ACCESS_VIOLATION|Access Violation:")),
    ("SEH_FAULT", re.compile(r"SEH fault 0x[0-9A-Fa-f]+")),
    ("CARGO_OOM", re.compile(r"\[CARGO\]\s+link_oom\b")),
    ("DELTA_VERIFY_FAIL", re.compile(r"\[SAVE_DELTA\]\s+(verification FAILED|verify_fail\b)")),
    ("DELTA_MANIFEST_FAIL", re.compile(r"\[SAVE_DELTA\]\s+(host:\s*manifest parse failed|manifest_recv\b.*\bparseOk=0\b)")),
    ("DELTA_SKIP_MANIFEST", re.compile(r"\[SAVE_DELTA\]\s+client:\s*skipping delta manifest")),
    ("NET_BULK_FAIL", re.compile(r"\[NET_BULK\].*\bok=0\b")),
    ("INVALID_ACK", re.compile(r"NETWORK:\s*invalid ACK")),
    ("PURCHASE_REFUSED", re.compile(r"PURCHASE:\s*refused")),
    ("CONFLICT_DETECTED", re.compile(r"\[CONFLICT\]")),
    ("WORLD_B32_SPAM", re.compile(r"SWITCH: world setting .* from \+0xB3[23]\b")),
]


def scan_forbidden_lines(text: str, role: str, allow_conflict: bool = False) -> Optional[str]:
    for line in text.splitlines():
        if "Desync='" in line and "Desync=''" not in line:
            return f"[{role}] Non-empty desync reported: {line.strip()}"
        for label, rx in FORBIDDEN_PATTERNS:
            if allow_conflict and label == "CONFLICT_DETECTED":
                continue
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
    first_imm_sweeps: Optional[int] = None
    last_imm_sweeps: Optional[int] = None
    accum_imm_sweeps: int = 0


def client_roles_for_count(expected_clients: int) -> Tuple[str, ...]:
    if expected_clients <= 1:
        return ("CLIENT",)
    return tuple(f"CLI{idx}" for idx in range(1, expected_clients + 1))


def _is_client_diag_key(key: str) -> bool:
    return key == "CLI_DIAG" or (key.startswith("CLI") and key.endswith("_DIAG"))


def _role_for_log_key(key: str, expected_clients: int = 1) -> str:
    if key.startswith("HOST"):
        return "HOST"
    if expected_clients >= 2:
        m_idx = re.match(r"^(CLI\d+)_", key)
        if m_idx:
            return m_idx.group(1)
    return "CLIENT"


@dataclass
class SmokeState:
    host_in_game: bool = False
    client_in_game: bool = False
    host_conflict_clean_seen: bool = False
    client_conflict_clean_seen: bool = False
    expected_clients: int = 1
    clients_in_game: Dict[str, bool] = field(default_factory=dict)
    clients_conflict_clean_seen: Dict[str, bool] = field(default_factory=dict)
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
    clients_base: Dict[str, ProcessStats] = field(default_factory=dict)
    warmed_clients: Dict[str, ProcessStats] = field(default_factory=dict)
    clients_end: Dict[str, ProcessStats] = field(default_factory=dict)
    act_states: Dict[Tuple[str, str], str] = field(default_factory=dict)
    parity_samples: Dict[Tuple[str, str], Dict[str, str]] = field(default_factory=dict)
    parity_verified_tags: List[str] = field(default_factory=list)
    autosave_seen: bool = False
    autosave_cum_tick: int = 0
    autosave_verified: bool = False
    host_perf: RolePerfStats = field(default_factory=RolePerfStats)
    client_perf: RolePerfStats = field(default_factory=RolePerfStats)
    per_client_perf: Dict[str, RolePerfStats] = field(default_factory=dict)
    max_behind: int = 0
    first_stalls_s: Optional[int] = None
    max_stalls_s: int = 0
    runtime_mode: Optional[int] = None
    client_action_latencies: List[Tuple[str, int]] = field(default_factory=list)
    host_delta_events: List[Dict[str, Any]] = field(default_factory=list)
    client_delta_events: List[Dict[str, Any]] = field(default_factory=list)
    per_client_delta_events: Dict[str, List[Dict[str, Any]]] = field(default_factory=dict)
    host_bulk_events: List[Dict[str, Any]] = field(default_factory=list)
    client_bulk_events: List[Dict[str, Any]] = field(default_factory=list)
    per_client_bulk_events: Dict[str, List[Dict[str, Any]]] = field(default_factory=dict)
    lockstep_net_events: List[Dict[str, Any]] = field(default_factory=list)
    spurious_prev_crash_events: List[str] = field(default_factory=list)

    def all_clients_in_game(self) -> bool:
        if self.expected_clients <= 1:
            return bool(self.client_in_game or self.clients_in_game.get("CLIENT", False))
        return all(self.clients_in_game.get(r, False) for r in client_roles_for_count(self.expected_clients))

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


def _handle_smoke_parity_event(
    state: SmokeState,
    m: re.Match[str],
    log_role: Optional[str] = None,
) -> Optional[str]:
    tag = m.group(1)
    wire_role = m.group(2)
    if wire_role == "HOST" or log_role == "HOST":
        sample_role = "HOST"
    elif state.expected_clients <= 1:
        sample_role = "CLIENT"
    else:
        sample_role = log_role if (log_role and log_role != "HOST") else wire_role
    sample: Dict[str, str] = {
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
    if m.group(14) is not None:
        for idx, sub_key in enumerate(PARITY_SUBSYS_KEYS, 14):
            val = m.group(idx)
            if val is not None:
                sample[sub_key] = val.upper()
    state.parity_samples[(tag, sample_role)] = sample
    host_sample = state.parity_samples.get((tag, "HOST"))
    if host_sample is None:
        return None

    expected_cli_roles = client_roles_for_count(state.expected_clients)
    all_clients_present = True
    for cli_role in expected_cli_roles:
        cli_sample = state.parity_samples.get((tag, cli_role))
        if cli_sample is None:
            all_clients_present = False
            continue
        check_keys: List[str] = list(PARITY_BASE_KEYS)
        for sub_key in PARITY_SUBSYS_KEYS:
            if sub_key in host_sample and sub_key in cli_sample:
                check_keys.append(sub_key)
        diff_keys = [k for k in check_keys if host_sample[k] != cli_sample[k]]
        softsync_poked = any(
            step == "SOFTSYNC_ACTIVE_PATH_CATCHUP" for (step, _act_r) in state.act_states
        )
        allow_pos_residual = (
            softsync_poked
            and "clk" in host_sample
            and "clk" in cli_sample
            and tag not in ("BASELINE", "POST_RESYNC", "POST_RECONNECT")
            and not tag.startswith("POST_RESYNC_")
            and set(diff_keys).issubset({"all", "pos"})
        )
        if diff_keys and not allow_pos_residual:
            cli_short = "CLI" if cli_role == "CLIENT" else cli_role
            diffs = [f"{k}(HOST={host_sample[k]} vs {cli_short}={cli_sample[k]})" for k in diff_keys]
            return f"[PARITY] HOST != {cli_role} mismatch at tag={tag}: " + ", ".join(diffs)

    if all_clients_present:
        if tag not in state.parity_verified_tags:
            state.parity_verified_tags.append(tag)
        print(
            f"[PARITY] {tag} MATCHED tick={host_sample['tick']} all={host_sample['all']} "
            f"bld={host_sample['bld']} veh={host_sample['veh']} cit={host_sample['cit']} "
            f"loans={host_sample['loans']} rub={host_sample['rub']}",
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
    gen: Optional[str] = None,
    tick: Optional[str] = None,
) -> Optional[str]:
    state.act_states[(step, act_role)] = status
    meta_suffix = f" gen={gen} tick={tick}" if (gen is not None and tick is not None) else ""
    detail_suffix = f" detail={detail}" if detail else ""
    print(f"[ACT] [{role}] step={step} role={act_role} status={status}{meta_suffix}{detail_suffix}", flush=True)

    if status == "FAILED":
        return f"[{role}] Smoke action FAILED: step={step} role={act_role}{meta_suffix}{detail_suffix}"
    if strict_actions and status == "SKIPPED":
        return f"[{role}] Smoke action SKIPPED (--strict-actions): step={step} role={act_role}{meta_suffix}{detail_suffix}"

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
    allow_conflict: bool = False,
) -> Optional[str]:
    bad = scan_forbidden_lines(complete, role, allow_conflict=allow_conflict)
    if bad:
        return bad
    is_cli_diag = _is_client_diag_key(key)
    if key not in ("HOST_DIAG", "HOST_LOAD") and not is_cli_diag:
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

        if key != "HOST_DIAG" and not is_cli_diag:
            continue
        if CONFLICT_CLEAN_MARKER in line:
            if key == "HOST_DIAG":
                state.host_conflict_clean_seen = True
            else:
                state.clients_conflict_clean_seen[role] = True
                if state.expected_clients <= 1:
                    state.client_conflict_clean_seen = True
                else:
                    state.client_conflict_clean_seen = all(
                        state.clients_conflict_clean_seen.get(r, False)
                        for r in client_roles_for_count(state.expected_clients)
                    )
        if UI_MIRROR_LINE_RE.search(line):
            continue

        m_disc = SMOKE_DISC_RE.search(line)
        if m_disc:
            disc_body = m_disc.group(1).strip()
            m_mode = SMOKE_DISC_MODE_RE.search(disc_body)
            if m_mode and (key == "HOST_DIAG" or state.runtime_mode is None):
                state.runtime_mode = int(m_mode.group(1))
            print(f"[DISC] [{role}] {disc_body}", flush=True)

        m_act = SMOKE_ACT_RE.search(line)
        if m_act:
            err = _handle_smoke_act_event(
                state,
                role,
                m_act.group(1),
                m_act.group(2),
                m_act.group(3),
                (m_act.group(6) or "").strip(),
                strict_actions,
                gen=m_act.group(4),
                tick=m_act.group(5),
            )
            if err:
                return err

        m_par = SMOKE_PARITY_RE.search(line)
        if m_par:
            err = _handle_smoke_parity_event(state, m_par, log_role=role)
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
                state.clients_in_game[role] = new_in_game
                if state.expected_clients <= 1:
                    state.client_in_game = new_in_game
                else:
                    state.client_in_game = state.all_clients_in_game()

        m_lat = SMOKE_LATENCY_RE.search(line)
        if m_lat:
            lat_step = m_lat.group(1)
            lat_role = m_lat.group(2)
            lat_ms = int(m_lat.group(5))
            if lat_role == "CLIENT":
                state.client_action_latencies.append((lat_step, lat_ms))
            print(f"[LATENCY] [{role}] step={lat_step} role={lat_role} latency={lat_ms}ms", flush=True)

        m_dh = SAVE_DELTA_HOST_RE.search(line)
        if m_dh and key == "HOST_DIAG":
            rec: Dict[str, Any] = {
                "used": int(m_dh.group(1)),
                "raw": int(m_dh.group(2)),
                "archive": int(m_dh.group(3)),
                "reused": int(m_dh.group(4)),
                "files": int(m_dh.group(5)),
                "skipped": int(m_dh.group(6)),
                "patched": int(m_dh.group(7)),
                "full": int(m_dh.group(8)),
            }
            if m_dh.group(9) is not None:
                rec["aborts80"] = int(m_dh.group(9))
                rec["blkStream"] = int(m_dh.group(10))
                rec["packMs"] = int(m_dh.group(11))
                rec["reason"] = m_dh.group(12)
            state.host_delta_events.append(rec)
            pct = (100.0 * rec["archive"] / rec["raw"]) if rec["raw"] > 0 else 0.0
            reason_s = f" reason={rec['reason']}" if "reason" in rec else ""
            print(
                f"[SAVE_DELTA] [HOST] #{len(state.host_delta_events)} used={rec['used']} "
                f"archive={rec['archive']}/{rec['raw']} ({pct:.1f}%) "
                f"reused={rec['reused']} skipped={rec['skipped']} patched={rec['patched']} "
                f"full={rec['full']}{reason_s}",
                flush=True,
            )

        m_dc = SAVE_DELTA_CLI_RE.search(line)
        if m_dc and is_cli_diag:
            rec = {
                "used": int(m_dc.group(1)),
                "verified": int(m_dc.group(2)),
                "raw": int(m_dc.group(3)),
                "archive": int(m_dc.group(4)),
                "reused": int(m_dc.group(5)),
                "files": int(m_dc.group(6)),
                "skipped": int(m_dc.group(7)),
                "patched": int(m_dc.group(8)),
                "full": int(m_dc.group(9)),
            }
            if m_dc.group(10) is not None:
                rec["applyMs"] = int(m_dc.group(10))
                rec["err"] = m_dc.group(11)
                rec["failFile"] = m_dc.group(12) or ""
            state.client_delta_events.append(rec)
            role_ev = state.per_client_delta_events.setdefault(role, [])
            role_ev.append(rec)
            err_s = f" err={rec['err']}" if "err" in rec else ""
            print(
                f"[SAVE_DELTA] [{role}] #{len(role_ev)} used={rec['used']} "
                f"verified={rec['verified']} archive={rec['archive']} reused={rec['reused']}/{rec['raw']} "
                f"skipped={rec['skipped']} patched={rec['patched']}{err_s}",
                flush=True,
            )

        m_man = SAVE_DELTA_MANIFEST_RE.search(line)
        if m_man:
            print(f"[SAVE_DELTA] [{role}] {m_man.group(1)}{m_man.group(2)}", flush=True)

        m_bulk = NET_BULK_RE.search(line)
        if m_bulk:
            print(f"[NET_BULK] [{role}] {m_bulk.group(1).strip()}", flush=True)
            m_bs = NET_BULK_SUMMARY_RE.search(line)
            if m_bs:
                brec = {
                    "dir": m_bs.group(1),
                    "transport": m_bs.group(2),
                    "bytes": int(m_bs.group(3)),
                    "ms": int(m_bs.group(4)),
                    "mbps": float(m_bs.group(5)),
                    "window": int(m_bs.group(6)),
                    "peakInFlight": int(m_bs.group(7)),
                    "winWaits": int(m_bs.group(8)),
                    "winWaitMs": int(m_bs.group(9)),
                    "acks": int(m_bs.group(10)),
                    "chunks": int(m_bs.group(11)),
                    "ok": int(m_bs.group(12)),
                    "err": m_bs.group(13),
                }
                if key == "HOST_DIAG" and brec["dir"] == "SEND":
                    state.host_bulk_events.append(brec)
                elif is_cli_diag and brec["dir"] == "RECV":
                    state.client_bulk_events.append(brec)
                    state.per_client_bulk_events.setdefault(role, []).append(brec)
        else:
            m_ack = NET_ACK_PACED_RE.search(line)
            if m_ack:
                print(f"[NET_ACK] [{role}] {m_ack.group(1).strip()}", flush=True)

        m_lnet = LOCKSTEP_NET_RE.search(line)
        if m_lnet:
            detail = m_lnet.group(6).strip()
            m_lmode = re.search(r"\bmode=(\S+)", detail)
            lnet_rec: Dict[str, Any] = {
                "kind": m_lnet.group(1),
                "log_role": role,
                "role": m_lnet.group(2),
                "reason": m_lnet.group(3) or "",
                "silence_ms": int(m_lnet.group(4)),
                "limit_ms": int(m_lnet.group(5)),
                "mode": m_lmode.group(1) if m_lmode else "",
                "detail": detail,
            }
            state.lockstep_net_events.append(lnet_rec)
            reason_s = f" reason={lnet_rec['reason']}" if lnet_rec["reason"] else ""
            print(
                f"[LOCKSTEP_NET] [{role}] {lnet_rec['kind']} role={lnet_rec['role']}{reason_s} "
                f"silenceMs={lnet_rec['silence_ms']} limitMs={lnet_rec['limit_ms']} {detail}",
                flush=True,
            )

        m_prev = PREV_CRASH_REMLOG_RE.search(line)
        if m_prev:
            prev_reason = m_prev.group(1) or m_prev.group(2)
            state.spurious_prev_crash_events.append(f"{role}:{prev_reason}: {line.strip()}")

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

        _record_steady_perf_line(state, key, line, role=role)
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


def _record_steady_perf_line(state: SmokeState, key: str, line: str, role: str = "") -> None:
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

    if key == "HOST_DIAG":
        rp = state.host_perf
    elif state.expected_clients <= 1:
        rp = state.client_perf
    else:
        eff_role = role or _role_for_log_key(key, state.expected_clients)
        rp = state.per_client_perf.setdefault(eff_role, RolePerfStats())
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
        elif rp.last_beats is not None and beats < rp.last_beats:
            rp.accum_beats += max(0, rp.last_beats - rp.first_beats)
            rp.first_beats = beats
        if rp.first_drawn is None:
            rp.first_drawn = drawn
        elif rp.last_drawn is not None and drawn < rp.last_drawn:
            rp.accum_drawn += max(0, rp.last_drawn - rp.first_drawn)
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

    m_imm = SOFTSYNC_IMM_RE.search(line)
    if m_imm:
        imm = int(m_imm.group(1))
        if rp.first_imm_sweeps is None:
            rp.first_imm_sweeps = imm
        elif rp.last_imm_sweeps is not None and imm < rp.last_imm_sweeps:
            rp.accum_imm_sweeps += max(0, rp.last_imm_sweeps - rp.first_imm_sweeps)
            rp.first_imm_sweeps = imm
        rp.last_imm_sweeps = imm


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


def _role_imm_sweeps_delta(rp: RolePerfStats) -> int:
    if rp.first_imm_sweeps is None or rp.last_imm_sweeps is None:
        return 0
    return rp.accum_imm_sweeps + max(0, rp.last_imm_sweeps - rp.first_imm_sweeps)


def evaluate_conflict_clean_gate(state: SmokeState, allow_client_conflict: bool = False) -> Optional[str]:
    missing: List[str] = []
    if not state.host_conflict_clean_seen:
        missing.append("HOST")
    if not allow_client_conflict:
        if state.expected_clients <= 1:
            if not (state.client_conflict_clean_seen or state.clients_conflict_clean_seen.get("CLIENT", False)):
                missing.append("CLIENT")
        else:
            for c_role in client_roles_for_count(state.expected_clients):
                if not state.clients_conflict_clean_seen.get(c_role, False):
                    missing.append(c_role)
    if missing:
        return f"[CONFLICT_CHECK] Missing '{CONFLICT_CLEAN_MARKER}' in Diagnostics.log for: {', '.join(missing)}"
    return None


CONFLICT_PROBE_DUMMY_NAMES = ("multiplayer.dll", "RepublicMP_dup.dll")
TEST_PROBE_ARTIFACT_NAMES = (
    "coop_probe.dll",
    "coop_probe.ini",
    "coop_probe.dll.sig",
    "blackbox_probe.dll",
    "blackbox_probe.ini",
    "blackbox_probe.dll.sig",
)


def cleanup_stale_conflict_probe_dlls(*plugin_dirs: Path) -> None:
    for pdir in plugin_dirs:
        for name in CONFLICT_PROBE_DUMMY_NAMES:
            p = pdir / name
            if p.exists():
                p.unlink()


def _strip_test_probe_keys_from_loader_ini(ini_path: Path) -> None:
    if not ini_path.is_file():
        return
    raw = ini_path.read_text(encoding="utf-8", errors="replace")
    kept = [
        ln for ln in raw.splitlines()
        if not re.match(r"^\s*(?:coop_probe|blackbox_probe)\s*=", ln, re.IGNORECASE)
    ]
    updated = "\n".join(kept) + ("\n" if raw.endswith(("\n", "\r")) else "")
    if updated != raw:
        ini_path.write_text(updated, encoding="utf-8")


def _set_plugin_keys_in_loader_ini(raw_text: str, entries: Sequence[Tuple[str, int]]) -> str:
    lines = [
        ln for ln in raw_text.splitlines()
        if not re.match(r"^\s*(?:coop_probe|blackbox_probe)\s*=", ln, re.IGNORECASE)
    ]
    has_plugins_sec = any(re.match(r"^\s*\[plugins\]\s*$", ln, re.IGNORECASE) for ln in lines)
    if not has_plugins_sec:
        lines.append("")
        lines.append("[plugins]")
    for name, val in entries:
        lines.append(f"{name} ={val}")
    return "\n".join(lines) + "\n"


def cleanup_stale_test_probe_artifacts(*inst_dirs: Path) -> None:
    for inst in inst_dirs:
        pdir = inst / "plugins"
        for name in TEST_PROBE_ARTIFACT_NAMES:
            p = pdir / name
            if p.exists():
                p.unlink()
        sess_ini = pdir / ".mp_session_ini"
        if sess_ini.exists():
            shutil.rmtree(sess_ini, ignore_errors=True)
        _strip_test_probe_keys_from_loader_ini(inst / "tesmioloader.ini")


def ensure_test_probe_dlls_built(tesmio_dir: Path) -> Tuple[Path, Path]:
    out_dir = tesmio_dir / "build" / "test_plugins"
    coop_dll = out_dir / "coop_probe.dll"
    bb_dll = out_dir / "blackbox_probe.dll"
    coop_src = tesmio_dir / "plugins" / "test_probes" / "coop_probe.cpp"
    bb_src = tesmio_dir / "plugins" / "test_probes" / "blackbox_probe.cpp"
    abi_hdr = tesmio_dir / "plugins" / "test_probes" / "test_probes_abi.h"
    src_mtime = max(
        p.stat().st_mtime for p in (coop_src, bb_src, abi_hdr) if p.is_file()
    )
    if (
        coop_dll.is_file()
        and bb_dll.is_file()
        and coop_dll.stat().st_mtime >= src_mtime
        and bb_dll.stat().st_mtime >= src_mtime
    ):
        return coop_dll, bb_dll

    out_dir.mkdir(parents=True, exist_ok=True)
    vcvars = Path(r"C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat")
    if not vcvars.is_file():
        vswhere = Path(r"C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe")
        if vswhere.is_file():
            r = subprocess.run(
                [
                    str(vswhere), "-latest", "-products", "*",
                    "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
                    "-property", "installationPath",
                ],
                capture_output=True, text=True, check=True,
            )
            inst = r.stdout.strip()
            if inst:
                vcvars = Path(inst) / "VC" / "Auxiliary" / "Build" / "vcvars64.bat"
    cmd = (
        f'call "{vcvars}" >nul && cd /d "{tesmio_dir}" && '
        f'cl /nologo /O2 /MT /W3 /WX /EHsc /LD /D_CRT_SECURE_NO_WARNINGS '
        f'/Fo"build\\test_plugins\\\\" /Fd"build\\test_plugins\\\\" /Fe"build\\test_plugins\\coop_probe.dll" '
        f'plugins\\test_probes\\coop_probe.cpp /link kernel32.lib bcrypt.lib && '
        f'cl /nologo /O2 /MT /W3 /WX /EHsc /LD /D_CRT_SECURE_NO_WARNINGS '
        f'/Fo"build\\test_plugins\\\\" /Fd"build\\test_plugins\\\\" /Fe"build\\test_plugins\\blackbox_probe.dll" '
        f'plugins\\test_probes\\blackbox_probe.cpp /link kernel32.lib user32.lib advapi32.lib bcrypt.lib'
    )
    subprocess.run(["cmd.exe", "/c", cmd], check=True)
    return coop_dll, bb_dll


@contextlib.contextmanager
def stage_dll_plugin_sync_probe(
    tesmio_dir: Path,
    host_dir: Path,
    client_dir: Path,
    prebuilt_dlls: Optional[Tuple[Path, Path]] = None,
):
    coop_src_dll, bb_src_dll = prebuilt_dlls if prebuilt_dlls is not None else ensure_test_probe_dlls_built(tesmio_dir)
    host_plugins = host_dir / "plugins"
    cli_plugins = client_dir / "plugins"
    host_plugins.mkdir(parents=True, exist_ok=True)
    cli_plugins.mkdir(parents=True, exist_ok=True)

    host_loader_ini = host_dir / "tesmioloader.ini"
    cli_loader_ini = client_dir / "tesmioloader.ini"
    orig_host_ini_bytes = host_loader_ini.read_bytes() if host_loader_ini.is_file() else None
    orig_cli_ini_bytes = cli_loader_ini.read_bytes() if cli_loader_ini.is_file() else None

    staged_files = [
        host_plugins / "coop_probe.dll",
        host_plugins / "coop_probe.ini",
        cli_plugins / "coop_probe.dll",
        cli_plugins / "coop_probe.ini",
        cli_plugins / "blackbox_probe.dll",
        cli_plugins / "blackbox_probe.ini",
    ]
    try:
        shutil.copy2(coop_src_dll, host_plugins / "coop_probe.dll")
        (host_plugins / "coop_probe.ini").write_text(
            "[coop_probe]\nmultiplier = 77\nhook_engine = 1\n", encoding="ascii"
        )
        shutil.copy2(coop_src_dll, cli_plugins / "coop_probe.dll")
        (cli_plugins / "coop_probe.ini").write_text(
            "[coop_probe]\nmultiplier = 13\nhook_engine = 1\n", encoding="ascii"
        )
        shutil.copy2(bb_src_dll, cli_plugins / "blackbox_probe.dll")
        (cli_plugins / "blackbox_probe.ini").write_text(
            "[blackbox_probe]\npatch_byte = 144\nhook_engine = 1\n", encoding="ascii"
        )

        host_base_txt = orig_host_ini_bytes.decode("utf-8", errors="replace") if orig_host_ini_bytes else "[tesmioloader]\nplugins =1\n\n[plugins]\nRepublicMP =1\n"
        cli_base_txt = orig_cli_ini_bytes.decode("utf-8", errors="replace") if orig_cli_ini_bytes else "[tesmioloader]\nplugins =1\n\n[plugins]\nRepublicMP =1\n"
        host_loader_ini.write_text(
            _set_plugin_keys_in_loader_ini(host_base_txt, (("coop_probe", 1),)),
            encoding="utf-8",
        )
        cli_loader_ini.write_text(
            _set_plugin_keys_in_loader_ini(cli_base_txt, (("coop_probe", 1), ("blackbox_probe", 1))),
            encoding="utf-8",
        )
        yield (cli_plugins / "coop_probe.ini")
    finally:
        errors: List[str] = []
        for p in staged_files:
            try:
                if p.exists():
                    p.unlink()
                assert not p.exists(), f"Staged test probe file still exists: {p}"
            except Exception as exc:
                errors.append(f"{p}: {exc}")
        for inst in (host_dir, client_dir):
            sess_dir = inst / "plugins" / ".mp_session_ini"
            if sess_dir.exists():
                shutil.rmtree(sess_dir, ignore_errors=True)
        try:
            if orig_host_ini_bytes is not None:
                host_loader_ini.write_bytes(orig_host_ini_bytes)
            elif host_loader_ini.exists():
                host_loader_ini.unlink()
            if orig_cli_ini_bytes is not None:
                cli_loader_ini.write_bytes(orig_cli_ini_bytes)
            elif cli_loader_ini.exists():
                cli_loader_ini.unlink()
        except Exception as exc:
            errors.append(f"tesmioloader.ini restore: {exc}")
        if errors:
            raise RuntimeError("Failed to clean up staged DLL sync test probes: " + "; ".join(errors))


SMOKE_DLL_SYNC_RE = re.compile(
    r"\[SMOKE_DLL_SYNC\]\s+phase=(PRE_RESYNC|POST_RESYNC)\s+role=(HOST|CLIENT)\s+"
    r"sharedHooks=(\d+)\s+simHooks=(\d+)\s+bldHooks=(\d+)\s+"
    r"mult=(-?\d+)/(-?\d+)/(-?\d+)/(-?\d+)\s+cmds=(\d+)\s+loadCalls=(\d+)\s+saveCalls=(\d+)\s+"
    r"accum=0x([0-9A-Fa-f]+)\s+hash=0x([0-9A-Fa-f]+)\s+"
    r"bbRawRolledBack=(\d+)\s+bbHookDelta=(\d+)\s+ok=(\d+)"
)


def evaluate_dll_plugin_sync_probe_gate(
    host_diag: str,
    client_diag: str,
    host_tl: str,
    client_tl: str,
    client_disk_ini_text: str,
) -> List[str]:
    failures: List[str] = []
    det_err_re = re.compile(
        r"Слой детерминизма недоступен|Determinism layer unavailable|DETERMINISM:\s+activation refused",
        re.IGNORECASE,
    )
    for label, txt in (
        ("HOST Diagnostics.log", host_diag),
        ("CLIENT Diagnostics.log", client_diag),
        ("HOST tesmioloader.log", host_tl),
        ("CLIENT tesmioloader.log", client_tl),
    ):
        if det_err_re.search(txt):
            failures.append(f"{label} reported Determinism unavailable / activation refused")

    if not re.search(r"(?m)^\s*multiplier\s*=\s*13\s*$", client_disk_ini_text):
        failures.append(f"CLIENT disk plugins\\coop_probe.ini was overwritten or missing multiplier=13: {client_disk_ini_text!r}")

    if host_tl and not re.search(r"coop_probe\s+start\b.*\bsimHook=1\s+bldHook=1\s+mult=77\b", host_tl):
        failures.append("HOST tesmioloader.log missing coop_probe start with simHook=1 bldHook=1 mult=77")
    if client_tl and not re.search(r"coop_probe\s+start\b.*\bsimHook=1\s+bldHook=1\s+mult=13\b", client_tl):
        failures.append("CLIENT tesmioloader.log missing initial coop_probe start with mult=13")
    if client_tl and not re.search(r"blackbox_probe\s+start\b.*\binline=1\s+raw=1\b", client_tl):
        failures.append("CLIENT tesmioloader.log missing blackbox_probe start with inline=1 raw=1")

    parsed: Dict[Tuple[str, str], Dict[str, Any]] = {}
    for role, diag_txt in (("HOST", host_diag), ("CLIENT", client_diag)):
        for m in SMOKE_DLL_SYNC_RE.finditer(diag_txt):
            if m.group(2) != role:
                continue
            parsed[(m.group(1), role)] = {
                "shared_hooks": int(m.group(3)),
                "sim_hooks": int(m.group(4)),
                "bld_hooks": int(m.group(5)),
                "mults": (int(m.group(6)), int(m.group(7)), int(m.group(8)), int(m.group(9))),
                "cmds": int(m.group(10)),
                "load_calls": int(m.group(11)),
                "save_calls": int(m.group(12)),
                "accum": m.group(13).upper(),
                "hash": m.group(14).upper(),
                "bb_raw": int(m.group(15)),
                "bb_delta": int(m.group(16)),
                "ok": int(m.group(17)),
            }

    for phase, exp_cmds in (("PRE_RESYNC", 2), ("POST_RESYNC", 3)):
        for role in ("HOST", "CLIENT"):
            rec = parsed.get((phase, role))
            if rec is None:
                failures.append(f"{role} Diagnostics.log missing [SMOKE_DLL_SYNC] phase={phase}")
                continue
            if rec["ok"] != 1:
                failures.append(f"{role} [SMOKE_DLL_SYNC] phase={phase} reported ok={rec['ok']}")
            if rec["shared_hooks"] < 1000:
                failures.append(f"{role} phase={phase} sharedHooks={rec['shared_hooks']} < 1000")
            if rec["mults"] != (77, 77, 77, 77):
                failures.append(f"{role} phase={phase} virtual .ini mults={rec['mults']} != (77, 77, 77, 77)")
            if rec["cmds"] != exp_cmds:
                failures.append(f"{role} phase={phase} applied cmds={rec['cmds']} != {exp_cmds}")
            if role == "CLIENT" and (rec["bb_raw"] != 1 or rec["bb_delta"] != 0):
                failures.append(
                    f"CLIENT phase={phase} blackbox_probe not rolled back (bbRaw={rec['bb_raw']}, bbDelta={rec['bb_delta']})"
                )
            if phase == "POST_RESYNC":
                if rec["load_calls"] < 1:
                    failures.append(f"{role} POST_RESYNC loadCalls={rec['load_calls']} < 1 (tesmio_plugins_state.bin not loaded)")
                if role == "HOST" and rec["save_calls"] < 1:
                    failures.append(f"HOST POST_RESYNC saveCalls={rec['save_calls']} < 1")

        h_rec = parsed.get((phase, "HOST"))
        c_rec = parsed.get((phase, "CLIENT"))
        if h_rec is not None and c_rec is not None:
            if h_rec["accum"] != c_rec["accum"] or h_rec["hash"] != c_rec["hash"]:
                failures.append(
                    f"Plugin state/hash mismatch at {phase}: HOST=({h_rec['accum']},{h_rec['hash']}) "
                    f"vs CLIENT=({c_rec['accum']},{c_rec['hash']})"
                )

    return failures


SMOKE_FRONTLINE_RE = re.compile(
    r"\[SMOKE_FRONTLINE\]\s+phase=(CATALOG|PRE_RESYNC|POST_RESYNC)\s+role=(HOST|CLIENT)\s+"
    r"resDll=(\d+)\s+flDll=(\d+)\s+nRes=(\d+)\s+flRes=(\d+)\s+minFlIdx=(-?\d+)\s+"
    r"priced=(\d+)\s+defMenu=(\d+)\s+facMenu=(\d+)\s+flVehTypes=(\d+)\s+flVehAllowed=(\d+)\s+"
    r"liveFlBlds=(\d+)\s+liveFlVehs=(\d+)\s+iniPriceRep=(-?\d+)\s+ok=(\d+)"
)


def _resolve_steam_workshop_784150_dir() -> Optional[Path]:
    roots: List[Path] = []
    for hive, subkey, val_name in (
        (winreg.HKEY_CURRENT_USER, r"Software\Valve\Steam", "SteamPath"),
        (winreg.HKEY_LOCAL_MACHINE, r"SOFTWARE\WOW6432Node\Valve\Steam", "InstallPath"),
    ):
        try:
            with winreg.OpenKey(hive, subkey) as k:
                raw_val, _ = winreg.QueryValueEx(k, val_name)
                if isinstance(raw_val, str) and raw_val.strip():
                    p = Path(raw_val.strip())
                    if p.is_dir():
                        roots.append(p.resolve())
        except OSError:
            pass
    default_steam = Path(r"C:\Program Files (x86)\Steam")
    if default_steam.is_dir():
        rp = default_steam.resolve()
        if rp not in roots:
            roots.append(rp)
    all_libs: List[Path] = []
    for st_root in roots:
        if st_root not in all_libs:
            all_libs.append(st_root)
        vdf = st_root / "steamapps" / "libraryfolders.vdf"
        if vdf.is_file():
            try:
                txt = vdf.read_text(encoding="utf-8", errors="ignore")
                for m in re.finditer(r'"(?:path|\d+)"\s+"([^"]+)"', txt):
                    cand_lib = Path(m.group(1).replace("\\\\", "\\"))
                    if cand_lib.is_dir():
                        cp = cand_lib.resolve()
                        if cp not in all_libs:
                            all_libs.append(cp)
            except OSError:
                pass
    for lib in all_libs:
        ws = lib / "steamapps" / "workshop" / "content" / "784150"
        if ws.is_dir():
            return ws.resolve()
    return None


def _is_win32_reparse_dir(path: Path) -> bool:
    try:
        st = os.lstat(path)
        return bool(getattr(st, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT)
    except OSError:
        return False


@contextlib.contextmanager
def stage_dual_testbed_workshop_bridge(
    host_dir: Path,
    client_dir: Path,
    *extra_client_dirs: Path,
    real_ws_784150: Optional[Path] = None,
):
    """
    Temporarily bridges <testbed>/../../workshop/content/784150 -> Steam workshop/content/784150
    so that on a single PC where Host connects to ISteamUGC (enumerating subscribed Workshop mods)
    and Client(s) are extra SOVIET64.exe processes (ISteamUGC offline), each Client's disk fallback
    ModSync_FindLocalModFolder sees the exact same subscribed Workshop items.
    """
    target_ws = real_ws_784150.resolve() if real_ws_784150 is not None else _resolve_steam_workshop_784150_dir()
    created: List[Tuple[Path, Path, Path, Path]] = []
    seen_two_up: set[str] = set()
    try:
        if target_ws is not None and target_ws.is_dir():
            for gd in (host_dir, client_dir, *extra_client_dirs):
                gd_res = Path(os.path.abspath(str(gd)))
                if len(gd_res.parents) < 2:
                    continue
                two_up = gd_res.parents[1]
                key = str(two_up).lower()
                if key in seen_two_up:
                    continue
                seen_two_up.add(key)
                ws_container = two_up / "workshop"
                content_dir = ws_container / "content"
                junc_dir = content_dir / "784150"
                marker = ws_container / ".smoke-workshop-bridge"
                if os.path.abspath(str(junc_dir)).lower() == str(target_ws).lower():
                    continue
                if junc_dir.exists() or _is_win32_reparse_dir(junc_dir):
                    continue
                ws_existed = ws_container.exists()
                content_dir.mkdir(parents=True, exist_ok=True)
                if not ws_existed:
                    marker.write_text("run_live_smoke temporary workshop bridge\n", encoding="ascii")
                _winapi.CreateJunction(str(target_ws), str(junc_dir))
                created.append((junc_dir, content_dir, ws_container, marker))
        yield
    finally:
        for junc_dir, content_dir, ws_container, marker in reversed(created):
            try:
                if _is_win32_reparse_dir(junc_dir):
                    # os.rmdir (RemoveDirectoryW) unlinks ONLY the junction reparse point; NEVER target files.
                    os.rmdir(junc_dir)
            except OSError:
                pass
            if marker.is_file():
                try:
                    marker.unlink()
                except OSError:
                    pass
            for empty_cand in (content_dir, ws_container):
                try:
                    if empty_cand.is_dir() and not any(empty_cand.iterdir()):
                        os.rmdir(empty_cand)
                except OSError:
                    pass


def _invoke_stage_frontline_script(
    tesmio_dir: Path,
    action: str,
    host_dir: Path,
    client_dir: Path,
    extra_args: Sequence[str] = (),
) -> subprocess.CompletedProcess:
    script = tesmio_dir / "stage_frontline_test.ps1"
    ps_cmd = [
        "powershell",
        "-NoProfile",
        "-ExecutionPolicy",
        "Bypass",
        "-Command",
        (
            f"& '{script}' -Action {action} "
            f"-GameDir @('{host_dir}', '{client_dir}') "
            + " ".join(extra_args)
        ),
    ]
    return subprocess.run(ps_cmd, capture_output=True, text=True, errors="replace", check=True)


def _cleanup_frontline_tainted_coop_saves(host_dir: Path, client_dir: Path) -> None:
    for base in (host_dir, client_dir):
        for bank in ("save_coop", "save"):
            bank_dir = base / "media_soviet" / bank
            if not bank_dir.is_dir():
                continue
            for entry in bank_dir.iterdir():
                if not entry.is_dir():
                    continue
                if entry.name in ("coop_client_backup", "coop_remote_current", "_e2e_run_tmp") or entry.name.startswith("mp_syncsave_"):
                    shutil.rmtree(entry, ignore_errors=True)


@contextlib.contextmanager
def stage_frontline_e2e(
    tesmio_dir: Path,
    host_dir: Path,
    client_dir: Path,
    runner_fn: Any = None,
):
    invoke = runner_fn if runner_fn is not None else _invoke_stage_frontline_script
    try:
        res_inst = invoke(
            tesmio_dir,
            "Install",
            host_dir,
            client_dir,
            ("-MutateClientIni", "-RequireInstalled"),
        )
        if getattr(res_inst, "stdout", ""):
            for ln in res_inst.stdout.splitlines():
                if "[STAGE-FL]" in ln:
                    print(ln, flush=True)
        yield (
            host_dir / "FrontlineLoader" / "plugins" / "FrontlineResources.ini",
            client_dir / "FrontlineLoader" / "plugins" / "FrontlineResources.ini",
        )
    finally:
        clean_errors: List[str] = []
        try:
            _cleanup_frontline_tainted_coop_saves(host_dir, client_dir)
        except Exception as exc:
            clean_errors.append(f"tainted_saves_cleanup: {exc}")
        try:
            res_clean = invoke(tesmio_dir, "Clean", host_dir, client_dir, ())
            if getattr(res_clean, "stdout", ""):
                for ln in res_clean.stdout.splitlines():
                    if "[STAGE-FL]" in ln:
                        print(ln, flush=True)
        except Exception as exc:
            clean_errors.append(f"Clean failed: {exc}")
        try:
            res_stat = invoke(tesmio_dir, "Status", host_dir, client_dir, ("-RequireClean",))
            if getattr(res_stat, "stdout", ""):
                for ln in res_stat.stdout.splitlines():
                    if "[STAGE-FL]" in ln:
                        print(ln, flush=True)
        except Exception as exc:
            clean_errors.append(f"Status -RequireClean failed: {exc}")
        if clean_errors:
            raise RuntimeError("Frontline staging cleanup failed: " + "; ".join(clean_errors))


def find_client_synced_srwar_ini(client_dir: Path) -> Optional[Path]:
    for bank in ("save_coop", "save"):
        root = client_dir / "media_soviet" / bank
        for sub in (
            "mp_syncsave_incoming_received",
            "coop_remote_current",
            "coop_client_backup",
            "coop_last_session",
        ):
            cand = root / sub / "srwar.ini"
            if cand.is_file() and cand.stat().st_size > 0:
                return cand
        if root.is_dir():
            hits = [p / "srwar.ini" for p in root.iterdir() if p.is_dir() and (p / "srwar.ini").is_file()]
            hits = [p for p in hits if p.stat().st_size > 0]
            if hits:
                hits.sort(key=lambda p: p.stat().st_mtime, reverse=True)
                return hits[0]
    return None


def find_host_latest_srwar_ini(host_dir: Path) -> Optional[Path]:
    for bank in ("save_coop", "save"):
        root = host_dir / "media_soviet" / bank
        if root.is_dir():
            hits = [p / "srwar.ini" for p in root.iterdir() if p.is_dir() and (p / "srwar.ini").is_file()]
            hits = [p for p in hits if p.stat().st_size > 0]
            if hits:
                hits.sort(key=lambda p: p.stat().st_mtime, reverse=True)
                return hits[0]
    for rel in ("SRWar/last_state.ini",):
        p = host_dir / rel
        if p.is_file() and p.stat().st_size > 0:
            return p
    return None


def archive_frontline_e2e_artifacts(
    repo_root: Path,
    host_dir: Path,
    client_dir: Path,
    csv_path: Optional[Path],
) -> Path:
    stamp = time.strftime("%Y%m%d_%H%M%S")
    out_dir = repo_root / "local" / "smoke_reports" / f"frontline_e2e_{stamp}"
    out_dir.mkdir(parents=True, exist_ok=True)
    pairs = [
        (host_dir / "RepublicMP_Diagnostics.log", "HOST_RepublicMP_Diagnostics.log"),
        (client_dir / "RepublicMP_Diagnostics.log", "CLIENT_RepublicMP_Diagnostics.log"),
        (host_dir / "tesmioloader.log", "HOST_tesmioloader.log"),
        (client_dir / "tesmioloader.log", "CLIENT_tesmioloader.log"),
        (host_dir / "SRWar.log", "HOST_SRWar.log"),
        (client_dir / "SRWar.log", "CLIENT_SRWar.log"),
        (host_dir / "FrontlineLoader" / "plugins" / "FrontlineResources.ini", "HOST_disk_FrontlineResources.ini"),
        (client_dir / "FrontlineLoader" / "plugins" / "FrontlineResources.ini", "CLIENT_disk_FrontlineResources.ini"),
    ]
    h_srwar = find_host_latest_srwar_ini(host_dir)
    c_srwar = find_client_synced_srwar_ini(client_dir)
    if h_srwar is not None:
        pairs.append((h_srwar, "HOST_srwar.ini"))
    if c_srwar is not None:
        pairs.append((c_srwar, "CLIENT_synced_srwar.ini"))
    if csv_path is not None and csv_path.is_file():
        pairs.append((csv_path, csv_path.name))
    for src, dst_name in pairs:
        if src.is_file():
            try:
                shutil.copy2(src, out_dir / dst_name)
            except OSError:
                pass
    print(f"[FRONTLINE_ARCHIVE] Preserved live Frontline 0.6.3 logs & srwar.ini to: {out_dir}", flush=True)
    return out_dir


def evaluate_frontline_e2e_gate(
    host_diag: str,
    client_diag: str,
    host_tl: str,
    client_tl: str,
    client_disk_ini_text: str,
    client_has_synced_srwar_ini: bool,
    host_srwar_log: str = "",
    client_srwar_log: str = "",
) -> List[str]:
    failures: List[str] = []
    det_err_re = re.compile(
        r"Слой детерминизма недоступен|Determinism layer unavailable|DETERMINISM:\s+activation refused",
        re.IGNORECASE,
    )
    for label, txt in (
        ("HOST Diagnostics.log", host_diag),
        ("CLIENT Diagnostics.log", client_diag),
        ("HOST tesmioloader.log", host_tl),
        ("CLIENT tesmioloader.log", client_tl),
    ):
        if det_err_re.search(txt):
            failures.append(f"{label} reported Determinism unavailable / activation refused")

    if not re.search(r"(?m)^\s*price_report\s*=\s*0\s*$", client_disk_ini_text):
        failures.append(
            f"CLIENT disk FrontlineResources.ini was overwritten or missing price_report=0: {client_disk_ini_text!r}"
        )

    for role_label, tl_txt in (("HOST", host_tl), ("CLIENT", client_tl)):
        if tl_txt:
            if not re.search(r"(?i)frontlineresources", tl_txt):
                failures.append(f"{role_label} tesmioloader.log missing FrontlineResources plugin load")
            if not re.search(r"(?i)\bfrontline\b", tl_txt):
                failures.append(f"{role_label} tesmioloader.log missing frontline plugin load")

    if not re.search(r"(?i)\[MOD_SYNC\].*RPMPMOD4.*frontline", host_diag):
        failures.append("HOST Diagnostics.log missing RPMPMOD4 manifest containing Frontline plugins")

    if not client_has_synced_srwar_ini:
        failures.append("CLIENT synced save directory missing preserved srwar.ini after Live Resync")

    srwar_loaded_re = re.compile(r"state:\s+\d+\s+records\s+\(schema\s+\d+,\s+\d+\s+unknown\)\s+from\s+.*srwar\.ini", re.IGNORECASE)
    for role_label, sr_txt in (("HOST", host_srwar_log), ("CLIENT", client_srwar_log)):
        if sr_txt and not srwar_loaded_re.search(sr_txt):
            failures.append(f"{role_label} SRWar.log did not reload preserved srwar.ini on deferred post-resync tick")

    parsed: Dict[Tuple[str, str], Dict[str, int]] = {}
    for role, diag_txt in (("HOST", host_diag), ("CLIENT", client_diag)):
        for m in SMOKE_FRONTLINE_RE.finditer(diag_txt):
            if m.group(2) != role:
                continue
            parsed[(m.group(1), role)] = {
                "res_dll": int(m.group(3)),
                "fl_dll": int(m.group(4)),
                "n_res": int(m.group(5)),
                "fl_res": int(m.group(6)),
                "min_fl_idx": int(m.group(7)),
                "priced": int(m.group(8)),
                "def_menu": int(m.group(9)),
                "fac_menu": int(m.group(10)),
                "fl_veh_types": int(m.group(11)),
                "fl_veh_allowed": int(m.group(12)),
                "live_blds": int(m.group(13)),
                "live_vehs": int(m.group(14)),
                "ini_price_rep": int(m.group(15)),
                "ok": int(m.group(16)),
            }

    for phase, min_blds, min_vehs in (("CATALOG", 0, 0), ("PRE_RESYNC", 2, 1), ("POST_RESYNC", 2, 1)):
        for role in ("HOST", "CLIENT"):
            rec = parsed.get((phase, role))
            if rec is None:
                failures.append(f"{role} Diagnostics.log missing [SMOKE_FRONTLINE] phase={phase}")
                continue
            if rec["ok"] != 1:
                failures.append(f"{role} [SMOKE_FRONTLINE] phase={phase} reported ok={rec['ok']}")
            if rec["res_dll"] != 1 or rec["fl_dll"] != 1:
                failures.append(f"{role} phase={phase} missing loaded Frontline DLLs ({rec['res_dll']}/{rec['fl_dll']})")
            if rec["n_res"] < 65 or rec["fl_res"] != 4 or rec["min_fl_idx"] < 51 or rec["priced"] != 4:
                failures.append(
                    f"{role} phase={phase} custom resources invalid "
                    f"(nRes={rec['n_res']}, flRes={rec['fl_res']}, minIdx={rec['min_fl_idx']}, priced={rec['priced']})"
                )
            if rec["def_menu"] < 10 or rec["fac_menu"] < 5:
                failures.append(f"{role} phase={phase} WIP menus low (def={rec['def_menu']}, fac={rec['fac_menu']})")
            if rec["fl_veh_types"] < 10 or rec["fl_veh_allowed"] != rec["fl_veh_types"]:
                failures.append(
                    f"{role} phase={phase} [FL] vehicles invalid (types={rec['fl_veh_types']}, allowed={rec['fl_veh_allowed']})"
                )
            if rec["ini_price_rep"] != 1:
                failures.append(f"{role} phase={phase} virtual .ini price_report={rec['ini_price_rep']} != 1")
            if rec["live_blds"] < min_blds or rec["live_vehs"] < min_vehs:
                failures.append(
                    f"{role} phase={phase} live Frontline entities low "
                    f"(blds={rec['live_blds']}<{min_blds}, vehs={rec['live_vehs']}<{min_vehs})"
                )
        h_rec = parsed.get((phase, "HOST"))
        c_rec = parsed.get((phase, "CLIENT"))
        if h_rec is not None and c_rec is not None:
            for key in ("n_res", "fl_res", "def_menu", "fac_menu", "fl_veh_types", "live_blds", "live_vehs"):
                if h_rec[key] != c_rec[key]:
                    failures.append(
                        f"Frontline {phase} {key} mismatch: HOST={h_rec[key]} vs CLIENT={c_rec[key]}"
                    )
    return failures


@contextlib.contextmanager
def stage_conflict_probe_dlls(plugin_dir: Path):
    plugin_dir.mkdir(parents=True, exist_ok=True)
    staged: List[Path] = []
    try:
        for name in CONFLICT_PROBE_DUMMY_NAMES:
            p = plugin_dir / name
            p.write_bytes(b"DUMMY_CONFLICT\r\n")
            staged.append(p)
        yield staged
    finally:
        errors: List[str] = []
        for p in staged:
            try:
                if p.exists():
                    p.unlink()
                assert not p.exists(), f"Staged conflict DLL still exists after unlink: {p}"
            except Exception as exc:
                errors.append(f"{p}: {exc}")
        if errors:
            raise RuntimeError("Failed to clean up staged conflict DLLs: " + "; ".join(errors))


def evaluate_conflict_probe_gate(host_diag: str, client_diag: str, client_tl: str) -> List[str]:
    failures: List[str] = []
    client_loader_checks = (
        ("client_loader_blocked_multiplayer",
         r'plugin\s+CONFLICT blocked "multiplayer\.dll" \(conflicting multiplayer plugin, ini_enabled=0\)'),
        ("client_loader_blocked_dup",
         r'plugin\s+CONFLICT blocked "RepublicMP_dup\.dll" \(duplicate RepublicMP DLL, ini_enabled=0\)'),
        ("client_loader_1_loaded_2_blocked",
         r'plugin\s+1 loaded(?:\s+across\s+\d+\s+root\(s\))?\s+\(2 conflict\(s\) blocked\)'),
    )
    for name, pat in client_loader_checks:
        if not re.search(pat, client_tl, re.MULTILINE):
            failures.append(f"CLIENT tesmioloader.log missing {name}")

    client_diag_checks = (
        ("client_diag_detected_2_blocked",
         r'\[CONFLICT\]\s+Detected 2 conflicting DLL\(s\) \(loaded=0, blocked=2, disk=0\)'),
        ("client_diag_banner_shown",
         r'\[CONFLICT\]\s+Banner shown \(count=2, critical=0\)'),
    )
    for name, pat in client_diag_checks:
        if not re.search(pat, client_diag, re.MULTILINE):
            failures.append(f"CLIENT Diagnostics.log missing {name}")

    if re.search(r'\[CONFLICT\].*\bloaded=[1-9]\d*', client_diag):
        failures.append("CLIENT Diagnostics.log reported loaded > 0 in [CONFLICT]")
    if re.search(r'(?i)\b(?:foreign_mp_loaded|duplicate_rmp_loaded)\b', client_diag):
        failures.append("CLIENT Diagnostics.log reported loaded conflict kind")

    if CONFLICT_CLEAN_MARKER not in host_diag:
        failures.append(f"HOST Diagnostics.log missing '{CONFLICT_CLEAN_MARKER}'")
    if re.search(r'\[CONFLICT\]', host_diag):
        failures.append("HOST Diagnostics.log unexpectedly emitted [CONFLICT]")
    if not re.search(r'\[MOD_SYNC\]\s+\[HOST\] Sending (?:RPMPMOD4 )?manifest: .* 0 plugin\(s\) \[\]', host_diag, re.MULTILINE):
        failures.append("HOST Diagnostics.log missing ModSync 0 plugin(s) [] manifest")
    if not re.search(r'\[MOD_SYNC\]\s+\[HOST\] Pre-save mod handshake complete', host_diag, re.MULTILINE):
        failures.append("HOST Diagnostics.log missing Pre-save mod handshake complete")
    return failures


def _strip_ui_mirror_lines(text: str) -> str:
    if not text:
        return ""
    return "\n".join(line for line in text.splitlines() if not UI_MIRROR_LINE_RE.search(line))


def evaluate_v1818_markers(
    profile: str,
    conflict_probe: bool,
    host_diag: str,
    client_diag: str,
    client_tl: str = "",
    require_state_hash: bool = True,
    host_tl: str = "",
    resync: bool = False,
    reconnect_enabled: bool = False,
    dll_plugin_sync_probe: bool = False,
    client_disk_ini_text: str = "",
    frontline_e2e: bool = False,
    client_has_synced_srwar_ini: bool = False,
    host_srwar_log: str = "",
    client_srwar_log: str = "",
) -> List[str]:
    host_diag = _strip_ui_mirror_lines(host_diag)
    client_diag = _strip_ui_mirror_lines(client_diag)
    host_tl = _strip_ui_mirror_lines(host_tl)
    client_tl = _strip_ui_mirror_lines(client_tl)
    if conflict_probe:
        return evaluate_conflict_probe_gate(host_diag, client_diag, client_tl)

    failures: List[str] = []
    if dll_plugin_sync_probe:
        failures.extend(
            evaluate_dll_plugin_sync_probe_gate(
                host_diag, client_diag, host_tl, client_tl, client_disk_ini_text
            )
        )
    if frontline_e2e:
        failures.extend(
            evaluate_frontline_e2e_gate(
                host_diag, client_diag, host_tl, client_tl,
                client_disk_ini_text, client_has_synced_srwar_ini,
                host_srwar_log, client_srwar_log,
            )
        )
    if profile not in ("full", "one_state", "lifecycle"):
        return failures

    common_diag_checks = [
        ("exit_process_iat_hooks",
         r'Exit process IAT hooks: crt_exit=1 crt__exit=1 ucrt_ExitProcess=1 exe_ExitProcess=[01] steam_shutdown=1'),
        ("sim_patches_install_hooks",
         r'SIM_PATCHES:\s+late hook 1, relays 1 \(stepCalls=40 incl\. 0x32C1DE, render world 0x4A8D15,.*tool stubs 1 \(187 calls incl\. 0x33337A\)'),
        ("sim_patches_31_applied",
         r'SIM_PATCHES:\s+31 applied \(.*farm speed gate 0x69BF35, cat6 LShift 0x1EC822\)'),
        ("sim_patches_vis_norm",
         r'SIM_PATCHES:\s+normalized building visibility \(count=[1-9]\d*, reset=\d+\)'),
    ]
    if require_state_hash:
        common_diag_checks.append((
            "state_hash_util_filter",
            r'\[STATE_HASH\]\s+Transient utility filter active \(utilSkipped=[1-9]\d*, realStorage=[-\d.]+, blds=[1-9]\d*\)',
        ))

    for role, text in (("HOST", host_diag), ("CLIENT", client_diag)):
        for name, pat in common_diag_checks:
            if not re.search(pat, text, re.MULTILINE):
                failures.append(f"{role} Diagnostics.log missing {name}")

    if profile in ("full", "one_state"):
        host_gameplay_checks = (
            ("road_sync_saved_drag_guard",
             r'ROAD_SYNC:\s+saved drag guard \(dragActive=1, activeMgrs=1, rejectedMgrs=0, primary=PEDESTRIAN\)'),
            ("road_sync_drag_guard_restored",
             r'ROAD_SYNC:\s+drag guard restored \(restoredMgrs=1, invalidated=0, endNodeRejected=0, dragActiveAfter=1\)'),
            ("soft_sync_immediate_sweep",
             r'SOFT_SYNC:\s+immediate sweep start \(blds=\d+, vehs=\d+, batches=\d+, fast=[01]\)'),
            ("soft_sync_veh_pos_drift",
             r'SOFT_SYNC:\s+tick \d+ in-transit drift \([^\)]*\bvehPos=1\b'),
            ("sim_patches_det_disasters_skip",
             r'SIM_PATCHES:\s+DetDisasters skipped on held frame \(skips=\d+, timer=[-\d.]+\)'),
            ("smoke_f1_grid_snap_preserved",
             r'\[SMOKE_F1\]\s+driftFixes=\+[1-9]\d*\s+gridSnapAfterRoad=1\s+nearSnapAfterRoad=1\s+wireframe=1\s+origRestored=1'),
            ("smoke_co_movein_verified",
             r'\[SMOKE_CO_MOVEIN\]\s+type=\S+\s+b00=(?:65|265)\s+restrict=0\s+progress=1\.00\s+citizens=[1-9]\d*\b'),
            ("smoke_constr_guards_verified",
             r'\[SMOKE_CONSTR\]\s+passiveBorderClamp=1\s+b00After=270\s+blueprintCitizens=0\s+inviteSubmitted=1\s+relocateSubmitted=1'),
            ("smoke_cancel_demol_verified",
             r'\[SMOKE_CANCEL_DEMOL\]\s+hookUi=1\s+dedup=1\s+eb1Masked=1\s+eb0Cap=1\s+timer=[\d.]+\s+tickDelta=0\s+restored=1'),
            ("smoke_oneway_twoway_verified",
             r'\[SMOKE_ONEWAY\]\s+segType=\d+\s+dir=0->1->0\s+roads=\d+==\d+\s+autoSearch=1\s+demol=0'),
            ("demolish_immediate_drain",
             r'\[DEMOLISH\]\s+immediate boundary drain bld=0x[0-9A-Fa-f]+ timer=[\d.]+ drained=1'),
            ("demolish_cancel_drain",
             r'\[DEMOLISH\]\s+cancel-demolish boundary drain bld=0x[0-9A-Fa-f]+ drained=1'),
            ("smoke_heldframe_veh_verified",
             r'\[SMOKE_HELDFRAME\]\s+vehId=-?\d+\s+cat=\d+\s+stops=\d+->\d+\s+drawn=\+\d+\s+clearPark=\+[1-9]\d*\s+refusals=0\s+fallbacks=0'),
            ("smoke_bld_scrub_verified",
             r'\[SMOKE_BLD_SCRUB\]\s+resCitBefore=[1-9]\d*\s+unfinProg=0\.[0-9]+\s+bothGone=1\s+scrubbedTotal=\d+'),
            ("smoke_dlc_power_verified",
             r'\[SMOKE_DLC_PWR\]\s+baseType20=1\s+blockedType200=1\s+segs=\d+->\d+->\d+\s+netHashInv=1'),
            ("smoke_cat6_lshift_verified",
             r'\[SMOKE_CAT6_LSHIFT\]\s+role=HOST\s+cat6Blds=[1-9]\d*\s+patchApplied=1\s+lshift=0x80\s+ticks=\d+->\d+\s+restored=1'),
            ("smoke_net_rail_veh_verified",
             r'\[SMOKE_NET_RAIL_VEH\]\s+railSegs=\d+->\d+->\d+\s+upg=\d+->\d+\s+dtorScrubs=\d+\s+unregAll=\d+\s+invalidSkips=0\s+movVeh=\d+\s+ok=1\b'),
            ("smoke_post_load_host",
             r'\[SMOKE_POST_LOAD\]\s+role=HOST\s+worldLoading=0\s+loadScreen=0\s+inLoad=0\s+session=1\s+loadCompleted=[1-9]\d*\b'),
            ("smoke_second_road_place_verified",
             r'\[SMOKE_SECOND_ROAD_PLACE\]\s+blds=\d+->\d+\s+roads=\d+->\d+->\d+->\d+\s+secRoad=\d+->\d+\s+mirrorDirty=1\s+mirror=1\s+ok=1\b'),
            ("smoke_autoconn_port_to_port_host",
             r'\[SMOKE_AUTOCONN\]\s+role=HOST\s+type=\S+\s+netCat=\d+\s+blds=\d+->\d+->\d+\s+segs=\d+->\d+->\d+\s+delta=\+[1-9]\d*\s+ok=1\b'),
            ("smoke_ctrl_no_autoconn_host",
             r'\[SMOKE_CTRL_NO_AUTOCONN\]\s+role=HOST\s+type=\S+\s+pickModes=0x4\s+blds=\d+->\d+\s+dRoad=0\s+dPath=0\s+dPipe=0\s+dConv=0\s+dFc=0\s+ok=1\b'),
        )
        for name, pat in host_gameplay_checks:
            if not re.search(pat, host_diag, re.MULTILINE):
                failures.append(f"HOST Diagnostics.log missing {name}")

        cli_catchup_pat = (
            r'SOFT_SYNC:\s+(?:active-path catch-up id=\d+ '
            r'dist=(?:[5-9]\d|\d{3,})\.\dm -> step=(?:1[5-9]|2\d|30)\.\dm \(blended=\d+\)'
            r'|active-path road reset\+snap id=\d+ '
            r'dist=(?:[5-9]\d|\d{3,})\.\dm \(snapped=\d+\))'
        )
        if not re.search(cli_catchup_pat, client_diag, re.MULTILINE):
            failures.append("CLIENT Diagnostics.log missing soft_sync_active_path_catchup (>=50m)")
        for name, pat in (
            ("demolish_immediate_drain",
             r'\[DEMOLISH\]\s+immediate boundary drain bld=0x[0-9A-Fa-f]+ timer=[\d.]+ drained=1'),
            ("demolish_cancel_drain",
             r'\[DEMOLISH\]\s+cancel-demolish boundary drain bld=0x[0-9A-Fa-f]+ drained=1'),
            ("smoke_softsync_bld_prod_verified",
             r'\[SMOKE_SOFTSYNC_BLD_PROD\]\s+bldId=\d+\s+origProd=[-\d.]+\s+perturbed=[-\d.]+\s+healed=[-\d.]+\s+origUtil=[-\d.]+\s+healedUtil=[-\d.]+\s+timer=[-\d.]+\s+bldUpdated=\+[1-9]\d*\b'),
            ("smoke_post_load_client",
             r'\[SMOKE_POST_LOAD\]\s+role=CLIENT\s+worldLoading=0\s+loadScreen=0\s+inLoad=0\s+session=1\s+loadCompleted=[1-9]\d*\b'),
            ("smoke_autoconn_port_to_port_client",
             r'\[SMOKE_AUTOCONN\]\s+role=CLIENT\s+type=\S+\s+netCat=\d+\s+blds=\d+->\d+->\d+\s+segs=\d+->\d+->\d+\s+delta=\+[1-9]\d*\s+ok=1\b'),
            ("smoke_ctrl_no_autoconn_client",
             r'\[SMOKE_CTRL_NO_AUTOCONN\]\s+role=CLIENT\s+type=\S+\s+pickModes=0x4\s+blds=\d+->\d+\s+dRoad=0\s+dPath=0\s+dPipe=0\s+dConv=0\s+dFc=0\s+ok=1\b'),
        ):
            if not re.search(pat, client_diag, re.MULTILINE):
                failures.append(f"CLIENT Diagnostics.log missing {name}")

        tl_checks = (
            ("invite_citizens_under_constr_skipped", r'GAME CALL:\s+invite_citizens skipped \(not ready: progress=0\.00\b'),
            ("worker_relocate_under_constr_rejected", r'building under construction or demolishing'),
            ("demolish_idempotent_skip", r'\[DEMOLISH\]\s+idempotent_skip\s+bld=0x[0-9A-Fa-f]+'),
            ("save_load_verified_completed", r'SAVE_LOAD:\s+WaitForLoadToFinish verified load completed\b'),
            ("save_load_phase_completed", r'\[SAVE_LOAD\]\s+phase=completed\b'),
            ("determinism_load_screen_hooks", r'DETERMINISM:\s+14/14 imports redirected, sim step hook 1, load hook 1, load screen 1\b'),
            ("c3d_guards_sound_installed", r'C3D_GUARDS:\s+WaveFile::ReadMMIO=1 RenderBMF_VertexBuffer=1 Sound3D=1 Sound2D=1\b'),
            ("mod_sync_workshop_filter", r'\[MOD_SYNC\]\s+workshop_filter total=\d+ kept=\d+ skippedSelf=\d+ skippedZero=\d+ skippedMissing=\d+ keptText=\d+ skippedDup=\d+\b'),
            ("achievements_hook_installed", r'achievements hook: 1\b'),
        )
        for role, tl_text in (("HOST", host_tl), ("CLIENT", client_tl)):
            for name, pat in tl_checks:
                if not re.search(pat, tl_text, re.MULTILINE):
                    failures.append(f"{role} tesmioloader.log missing {name}")
        if not re.search(r'ACHIEVEMENTS:\s+restored local Steam \$ProgressIdent for co-op session\b', client_tl, re.MULTILINE):
            failures.append("CLIENT tesmioloader.log missing achievements_progress_ident_restored")
        if not re.search(r'\[SOFT_SYNC\]\s+sweep_done\b.*\bbldSent=\d+\s+vehSent=\d+\b', host_tl, re.MULTILINE):
            failures.append("HOST tesmioloader.log missing soft_sync_sweep_done_stats")
        if not re.search(r'\[SAVE_SYNC\]\s+step7_socket_upgrade\s+role=HOST\s+ok=1\s+transport=(?:TCP|SteamP2P)\b', host_tl, re.MULTILINE):
            failures.append("HOST tesmioloader.log missing save_sync_step7_socket_upgrade")
        if not re.search(r'\[SAVE_SYNC\]\s+step7_ready_wait\s+waitedMs=\d+\s+signaled=1\b', client_tl, re.MULTILINE):
            failures.append("CLIENT tesmioloader.log missing save_sync_step7_ready_wait")
        if not re.search(r'\[SAVE_SYNC\]\s+step7_socket_upgrade\s+role=CLIENT\s+ok=1\s+transport=(?:TCP|SteamP2P)\b', client_tl, re.MULTILINE):
            failures.append("CLIENT tesmioloader.log missing save_sync_step7_socket_upgrade")

        for role, diag_text in (("HOST", host_diag), ("CLIENT", client_diag)):
            if not re.search(
                rf'\[SMOKE_ACH\]\s+role={role}\s+hook=1\s+hasCtrl=1\s+identSet=1\s+canUnlock=1\s+wipeRestored=1\s+spBlocked=1\s+hashInv=1\s+mask=0x[0-9A-Fa-f]+\b',
                diag_text,
                re.MULTILINE,
            ):
                failures.append(f"{role} Diagnostics.log missing smoke_ach_{role.lower()}")

        # Verify genuine non-vacuous tree planting & clearing ([SMOKE_TREE]) on BOTH Host & Client
        tree_op_re = re.compile(
            r'\[SMOKE_TREE\]\s+role=(HOST|CLIENT)\s+x=([-\d.]+)\s+z=([-\d.]+)\s+'
            r'before=(\d+)\s+afterPlant=(\d+)\s+afterClear=(\d+)\s+'
            r'planted=\+(-?\d+)\s+cleared=-(-?\d+)\s+'
            r'totalAlive=(\d+)->(\d+)->(\d+)\s+saplings=(\d+)->(\d+)->(\d+)'
        )
        for role, diag_text in (("HOST", host_diag), ("CLIENT", client_diag)):
            m_tree = None
            for cand_m in tree_op_re.finditer(diag_text):
                if cand_m.group(1) == role:
                    m_tree = cand_m
            if m_tree is None:
                failures.append(f"{role} Diagnostics.log missing smoke_tree_{role.lower()}")
            else:
                t_before = int(m_tree.group(4))
                t_after_p = int(m_tree.group(5))
                t_after_c = int(m_tree.group(6))
                t_planted = int(m_tree.group(7))
                t_cleared = int(m_tree.group(8))
                tot_0 = int(m_tree.group(9))
                tot_p = int(m_tree.group(10))
                tot_c = int(m_tree.group(11))
                if (
                    t_planted < 1
                    or t_cleared < 1
                    or t_after_p <= t_before
                    or t_after_c >= t_after_p
                    or t_after_c != 0
                    or tot_p <= 0
                    or tot_c < 0
                    or (tot_p == tot_0 and tot_c == tot_p)
                ):
                    failures.append(
                        f"{role} smoke_tree_{role.lower()} vacuous/zero-delta "
                        f"(before={t_before}, afterPlant={t_after_p}, afterClear={t_after_c}, "
                        f"planted=+{t_planted}, cleared=-{t_cleared}, total={tot_0}->{tot_p}->{tot_c})"
                    )

        # Cross-verify HOST == CLIENT forest tree & sapling counts ([SMOKE_TREE_PARITY])
        tree_par_re = re.compile(
            r'\[SMOKE_TREE_PARITY\]\s+tag=(PLANTED|CLEARED)\s+role=(HOST|CLIENT)\s+tick=\d+\s+'
            r'hostTrees=(\d+)\s+cliTrees=(\d+)\s+totalAlive=(\d+)\s+saplings=(\d+)'
        )
        host_tree_par: Dict[str, Tuple[int, int, int, int]] = {}
        cli_tree_par: Dict[str, Tuple[int, int, int, int]] = {}
        for m_trp in tree_par_re.finditer(host_diag):
            if m_trp.group(2) == "HOST":
                host_tree_par[m_trp.group(1)] = (
                    int(m_trp.group(3)), int(m_trp.group(4)), int(m_trp.group(5)), int(m_trp.group(6))
                )
        for m_trp in tree_par_re.finditer(client_diag):
            if m_trp.group(2) == "CLIENT":
                cli_tree_par[m_trp.group(1)] = (
                    int(m_trp.group(3)), int(m_trp.group(4)), int(m_trp.group(5)), int(m_trp.group(6))
                )
        for ptag in ("PLANTED", "CLEARED"):
            if ptag not in host_tree_par:
                failures.append(f"HOST Diagnostics.log missing smoke_tree_parity_{ptag.lower()}")
            if ptag not in cli_tree_par:
                failures.append(f"CLIENT Diagnostics.log missing smoke_tree_parity_{ptag.lower()}")
            if ptag in host_tree_par and ptag in cli_tree_par:
                ht_tup = host_tree_par[ptag]
                ct_tup = cli_tree_par[ptag]
                if ht_tup != ct_tup:
                    failures.append(
                        f"Tree forest parity mismatch ({ptag}): HOST={ht_tup} vs CLIENT={ct_tup}"
                    )
                elif ptag == "PLANTED" and (ht_tup[0] < 1 or ht_tup[1] < 1):
                    failures.append(
                        f"Tree forest PLANTED parity vacuous zero count: hostTrees={ht_tup[0]}, cliTrees={ht_tup[1]}"
                    )
                elif ptag == "CLEARED" and (ht_tup[0] != 0 or ht_tup[1] != 0):
                    failures.append(
                        f"Tree forest CLEARED parity residual trees: hostTrees={ht_tup[0]}, cliTrees={ht_tup[1]}"
                    )

        # Verify genuine non-zero terrain deformation ([SMOKE_TERRAIN]) on BOTH Host & Client
        terrain_op_re = re.compile(
            r'\[SMOKE_TERRAIN\]\s+role=(HOST|CLIENT)\s+op=(RAISE|SMOOTH|LEVEL|LOWER|PAUSED_RAISE)\s+'
            r'mode=(-?\d+)\s+x=([-\d.]+)\s+z=([-\d.]+)\s+maxDelta=([\d.]+)\s+changed=(\d+)\s+'
            r'center=([-\d.]+)->([-\d.]+)\s+hash=0x([0-9A-Fa-f]+)->0x([0-9A-Fa-f]+)'
        )
        min_op_deltas = {"RAISE": 0.05, "SMOOTH": 0.015, "LEVEL": 0.03, "LOWER": 0.05, "PAUSED_RAISE": 0.05}
        for role, diag_text, req_ops in (
            ("HOST", host_diag, ("RAISE", "SMOOTH", "LEVEL", "LOWER", "PAUSED_RAISE")),
            ("CLIENT", client_diag, ("RAISE", "SMOOTH", "LEVEL", "LOWER")),
        ):
            seen_ops: Dict[str, Tuple[float, int, str, str]] = {}
            for m_tr in terrain_op_re.finditer(diag_text):
                if m_tr.group(1) == role:
                    seen_ops[m_tr.group(2)] = (
                        float(m_tr.group(6)),
                        int(m_tr.group(7)),
                        m_tr.group(10).upper(),
                        m_tr.group(11).upper(),
                    )
            for op in req_ops:
                if op not in seen_ops:
                    failures.append(f"{role} Diagnostics.log missing smoke_terrain_{op.lower()}")
                    continue
                max_d, chg, h_before, h_after = seen_ops[op]
                if max_d < min_op_deltas[op] or chg < 1:
                    failures.append(
                        f"{role} smoke_terrain_{op.lower()} silent no-op (maxDelta={max_d:.3f} < {min_op_deltas[op]}, changed={chg})"
                    )

        # Cross-verify HOST == CLIENT heightmap hashes & centers ([SMOKE_TERRAIN_PARITY])
        terr_par_re = re.compile(
            r'\[SMOKE_TERRAIN_PARITY\]\s+tag=(UNPAUSED|PAUSED)\s+role=(HOST|CLIENT)\s+tick=\d+\s+'
            r'hostHash=0x([0-9A-Fa-f]+)\s+hostCenter=([-\d.]+)\s+cliHash=0x([0-9A-Fa-f]+)\s+cliCenter=([-\d.]+)'
        )
        host_tpar: Dict[str, Tuple[str, float, str, float]] = {}
        cli_tpar: Dict[str, Tuple[str, float, str, float]] = {}
        for m_tp in terr_par_re.finditer(host_diag):
            if m_tp.group(2) == "HOST":
                host_tpar[m_tp.group(1)] = (
                    m_tp.group(3).upper(), float(m_tp.group(4)), m_tp.group(5).upper(), float(m_tp.group(6))
                )
        for m_tp in terr_par_re.finditer(client_diag):
            if m_tp.group(2) == "CLIENT":
                cli_tpar[m_tp.group(1)] = (
                    m_tp.group(3).upper(), float(m_tp.group(4)), m_tp.group(5).upper(), float(m_tp.group(6))
                )
        for ptag in ("UNPAUSED", "PAUSED"):
            if ptag not in host_tpar:
                failures.append(f"HOST Diagnostics.log missing smoke_terrain_parity_{ptag.lower()}")
            if ptag not in cli_tpar:
                failures.append(f"CLIENT Diagnostics.log missing smoke_terrain_parity_{ptag.lower()}")
            if ptag in host_tpar and ptag in cli_tpar:
                hh, hc, hch, hcc = host_tpar[ptag]
                ch, cc, cch, ccc = cli_tpar[ptag]
                if hh != ch or abs(hc - cc) > 0.05 or hch != cch or abs(hcc - ccc) > 0.05:
                    failures.append(
                        f"Terrain heightmap parity mismatch ({ptag}): HOST=({hh}/{hc:.2f}, {hch}/{hcc:.2f}) vs CLIENT=({ch}/{cc:.2f}, {cch}/{ccc:.2f})"
                    )
        if profile == "full" and resync:
            if not re.search(
                r'\[SMOKE_TOOLCO\]\s+role=CLIENT\s+phase=resync\b.*\bautoSearch=1->1\b.*\bok=1\b',
                client_diag,
                re.MULTILINE,
            ):
                failures.append("CLIENT Diagnostics.log missing smoke_toolco_resync_verified")
            if not re.search(
                r'CLIENT_SETTINGS:\s+captured live client toolco\.bin\s+\(groups=[1-9]\d*\s+offices=\d+\s+bytes=[1-9]\d*\s+fp=[0-9a-fA-F]{16}\)',
                client_tl,
                re.MULTILINE,
            ):
                failures.append("CLIENT tesmioloader.log missing client_settings_toolco_captured")
            if not re.search(
                r'CLIENT_SETTINGS:\s+restored client BuildMode, autoPopulate=\d+\s+&\s+autoSearchOffices=1 after resync',
                client_tl,
                re.MULTILINE,
            ):
                failures.append("CLIENT tesmioloader.log missing client_settings_autosearch_restored")
        elif profile == "one_state" and resync:
            if client_tl and not re.search(
                r'CLIENT_SETTINGS:\s+preserved authoritative host BuildMode, autoPopulate & autoSearchOffices in One-State mode \(resync\)',
                client_tl,
                re.MULTILINE,
            ):
                failures.append("CLIENT tesmioloader.log missing client_settings_one_state_resync_preserved")
    elif profile == "lifecycle":
        for role, diag_text in (("HOST", host_diag), ("CLIENT", client_diag)):
            if not re.search(
                rf'\[SMOKE_POST_LOAD\]\s+role={role}\s+worldLoading=0\s+loadScreen=0\s+inLoad=0\s+session=1\s+loadCompleted=[1-9]\d*\b',
                diag_text,
                re.MULTILINE,
            ):
                failures.append(f"{role} Diagnostics.log missing smoke_post_load_{role.lower()}")
            if not re.search(
                rf'\[SMOKE_ACH\]\s+role={role}\s+hook=1\s+hasCtrl=1\s+identSet=1\s+canUnlock=1\s+wipeRestored=1\s+spBlocked=1\s+hashInv=1\s+mask=0x[0-9A-Fa-f]+\b',
                diag_text,
                re.MULTILINE,
            ):
                failures.append(f"{role} Diagnostics.log missing smoke_ach_{role.lower()}")
        for role, tl_text in (("HOST", host_tl), ("CLIENT", client_tl)):
            if tl_text and not re.search(r'SAVE_LOAD:\s+WaitForLoadToFinish verified load completed\b', tl_text, re.MULTILINE):
                failures.append(f"{role} tesmioloader.log missing save_load_verified_completed")
            if tl_text and not re.search(r'\[SAVE_LOAD\]\s+phase=completed\b', tl_text, re.MULTILINE):
                failures.append(f"{role} tesmioloader.log missing save_load_phase_completed")
            if tl_text and not re.search(r'DETERMINISM:\s+14/14 imports redirected, sim step hook 1, load hook 1, load screen 1\b', tl_text, re.MULTILINE):
                failures.append(f"{role} tesmioloader.log missing determinism_load_screen_hooks")
            if tl_text and not re.search(r'achievements hook: 1\b', tl_text, re.MULTILINE):
                failures.append(f"{role} tesmioloader.log missing achievements_hook_installed")
        if client_tl and not re.search(r'ACHIEVEMENTS:\s+restored local Steam \$ProgressIdent for co-op session\b', client_tl, re.MULTILINE):
            failures.append("CLIENT tesmioloader.log missing achievements_progress_ident_restored")
        if host_tl and not re.search(r'\[SAVE_SYNC\]\s+step7_socket_upgrade\s+role=HOST\s+ok=1\s+transport=(?:TCP|SteamP2P)\b', host_tl, re.MULTILINE):
            failures.append("HOST tesmioloader.log missing save_sync_step7_socket_upgrade")
        if client_tl and not re.search(r'\[SAVE_SYNC\]\s+step7_ready_wait\s+waitedMs=\d+\s+signaled=1\b', client_tl, re.MULTILINE):
            failures.append("CLIENT tesmioloader.log missing save_sync_step7_ready_wait")
        if client_tl and not re.search(r'\[SAVE_SYNC\]\s+step7_socket_upgrade\s+role=CLIENT\s+ok=1\s+transport=(?:TCP|SteamP2P)\b', client_tl, re.MULTILINE):
            failures.append("CLIENT tesmioloader.log missing save_sync_step7_socket_upgrade")
        if reconnect_enabled:
            if not re.search(
                r'\[SMOKE_TOOLCO\]\s+role=CLIENT\s+phase=reconnect\b.*\bok=1\b',
                client_diag,
                re.MULTILINE,
            ):
                failures.append("CLIENT Diagnostics.log missing smoke_toolco_reconnect_verified")
            if client_tl and not re.search(
                r'CLIENT_SETTINGS:\s+captured live client toolco\.bin\s+\(groups=[1-9]\d*\s+offices=\d+\s+bytes=[1-9]\d*\s+fp=[0-9a-fA-F]{16}\)',
                client_tl,
                re.MULTILINE,
            ):
                failures.append("CLIENT tesmioloader.log missing client_settings_toolco_captured")
            if client_tl and not re.search(
                r'CLIENT_SETTINGS:\s+restored client toolco\.bin from world cache on join\s+\(fp=[0-9a-fA-F]{16}\)',
                client_tl,
                re.MULTILINE,
            ):
                failures.append("CLIENT tesmioloader.log missing client_settings_toolco_cache_restored")

    return failures


def evaluate_perf_gates(state: SmokeState, in_game_s: float = 0.0) -> Tuple[List[str], str]:
    failures: List[str] = []
    role_summaries: List[str] = []

    if state.expected_clients <= 1:
        perf_roles: List[Tuple[str, RolePerfStats]] = [("HOST", state.host_perf), ("CLIENT", state.client_perf)]
    else:
        perf_roles = [("HOST", state.host_perf)] + [
            (r, state.per_client_perf.get(r, RolePerfStats()))
            for r in client_roles_for_count(state.expected_clients)
        ]

    for rname, rp in perf_roles:
        if in_game_s >= 15.0 and rp.vq_samples < 1:
            failures.append(f"{rname} missing steady-state PerfRnd VQ telemetry (vq_samples=0, inGame={in_game_s:.1f}s)")
        if in_game_s >= 30.0 and rp.held_samples < 4:
            failures.append(
                f"{rname} insufficient steady-state HeldFrame telemetry (held_samples={rp.held_samples} < 4, inGame={in_game_s:.1f}s)"
            )
        if rp.max_vq_ms > 150.0:
            failures.append(f"{rname} steady-state max_vq_ms={rp.max_vq_ms:.2f}ms > 150.0ms")
        if rp.max_vq_count > 50000:
            failures.append(f"{rname} steady-state max_vq_count={rp.max_vq_count} > 50000")
        if rp.max_fallbacks > 0:
            failures.append(f"{rname} HeldFrame max_fallbacks={rp.max_fallbacks} > 0")
        if rp.max_restore_refusals > 0:
            failures.append(f"{rname} HeldFrame max_restore_refusals={rp.max_restore_refusals} > 0")
        d_imm_sweeps = _role_imm_sweeps_delta(rp)
        cum_ticks = state.cumulative_ticks()
        max_imm = 40 if cum_ticks == 0 else max(6, min(40, int(0.45 * (cum_ticks / 60.0)) + 2))
        if d_imm_sweeps > max_imm:
            failures.append(f"{rname} SoftSync steady-state dImmSweeps={d_imm_sweeps} > {max_imm}")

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
            f"pin={rp.alpha_pinned_samples}/{rp.held_samples},fb={rp.max_fallbacks},rr={rp.max_restore_refusals},imm={d_imm_sweeps}])"
        )

    if state.max_behind > 16:
        failures.append(f"HOST steady-state max_behind={state.max_behind} > 16")

    if state.client_action_latencies:
        vals = sorted(ms for _st, ms in state.client_action_latencies)
        lat_min = vals[0]
        lat_med = float(statistics.median(vals))
        max_step, lat_max = max(state.client_action_latencies, key=lambda kv: kv[1])
        if lat_med > 600.0:
            failures.append(
                f"CLIENT action latency median={lat_med:.0f}ms > 600ms (min={lat_min}, max={lat_max}@{max_step}, n={len(vals)})"
            )
        if lat_max > 1200:
            failures.append(
                f"CLIENT action latency max={lat_max}ms@{max_step} > 1200ms (min={lat_min}, med={lat_med:.0f}, n={len(vals)})"
            )
        lat_summary = f"Lat(n={len(vals)},min={lat_min}ms,med={lat_med:.0f}ms,max={lat_max}ms@{max_step})"
    else:
        lat_summary = "Lat(n=0)"

    status = "PASS" if not failures else f"FAIL({len(failures)}: {'; '.join(failures)})"
    summary = " | ".join(role_summaries + [lat_summary, f"Status={status}"])
    return failures, summary


def evaluate_delta_gate(
    state: SmokeState,
    expected_warm_count: int,
    cold_first_join: bool = True,
    is_chaos: bool = False,
    is_full_gen0: bool = False,
    is_one_state_gen0: bool = False,
) -> Tuple[List[str], str]:
    failures: List[str] = []

    def _warm_bounds(idx: int) -> Tuple[float, float]:
        if is_chaos:
            return 15.0, 80.0
        if is_full_gen0 and idx == 1:
            return 25.0, 72.0
        if is_one_state_gen0 and idx == 1:
            return 20.0, 78.0
        return 35.0, 65.0

    host_events = state.host_delta_events
    if state.expected_clients >= 2:
        per_client_expected = 1 + max(0, expected_warm_count)
        # Host packs one lobby batch archive when lobby peers start together (or up to N if hot-joined),
        # plus at least 1 archive per warm resync generation.
        min_host_events = 1 + max(0, expected_warm_count)
        if len(host_events) < min_host_events:
            failures.append(f"HOST missing [SAVE_DELTA] events ({len(host_events)}/{min_host_events})")
        h0 = host_events[0] if host_events else None
        if h0 is not None:
            if h0["archive"] <= 0:
                failures.append(f"initial join HOST archive={h0['archive']} <= 0")
            if cold_first_join and (h0["used"] != 0 or h0["reused"] != 0):
                failures.append(f"initial join expected cold HOST used=0 reused=0 (used={h0['used']}, reused={h0['reused']})")
        cli_summaries: List[str] = []
        for c_role in client_roles_for_count(state.expected_clients):
            c_ev = state.per_client_delta_events.get(c_role, [])
            if len(c_ev) < per_client_expected:
                failures.append(f"{c_role} missing [SAVE_DELTA] events ({len(c_ev)}/{per_client_expected})")
                continue
            c0 = c_ev[0]
            if c0["verified"] != 1:
                failures.append(f"initial join {c_role} verified={c0['verified']} != 1")
            if cold_first_join and (c0["used"] != 0 or c0["reused"] != 0):
                failures.append(f"initial cold join {c_role} expected used=0 reused=0 (used={c0['used']}, reused={c0['reused']})")
            for w_idx, crec in enumerate(c_ev[1:], 1):
                min_reuse_pct, _ = _warm_bounds(w_idx)
                c_raw = int(crec["raw"])
                c_reuse_pct = (100.0 * crec["reused"] / c_raw) if c_raw > 0 else 0.0
                if crec["used"] != 1 or crec["verified"] != 1:
                    failures.append(f"{c_role} warm #{w_idx} delta verify failed (used={crec['used']}, verified={crec['verified']})")
                if c_raw <= 0 or c_reuse_pct < min_reuse_pct:
                    failures.append(f"{c_role} warm #{w_idx} reuse={c_reuse_pct:.1f}% < {min_reuse_pct:.1f}%")
            cli_summaries.append(f"{c_role}:{len(c_ev)}")
        cold_arch = int(h0["archive"]) if h0 else 0
        status = "PASS" if not failures else f"FAIL({len(failures)}: {'; '.join(failures)})"
        summary = f"multi_clients={state.expected_clients} host={len(host_events)} cold={cold_arch}B clients=[{', '.join(cli_summaries)}] Status={status}"
        return failures, summary

    client_events = state.client_delta_events
    expected_total = 1 + max(0, expected_warm_count)
    if len(host_events) < expected_total:
        failures.append(f"HOST missing [SAVE_DELTA] events ({len(host_events)}/{expected_total})")
    if len(client_events) < expected_total:
        failures.append(f"CLIENT missing [SAVE_DELTA] events ({len(client_events)}/{expected_total})")

    h0 = host_events[0] if host_events else None
    c0 = client_events[0] if client_events else None
    cold_archive = int(h0["archive"]) if h0 else (int(c0["archive"]) if c0 else 0)
    cold_used = int(h0["used"]) if h0 else (int(c0["used"]) if c0 else 0)
    cold_verified = int(c0["verified"]) if c0 else 0

    if h0 is not None and c0 is not None:
        if c0["verified"] != 1:
            failures.append(f"initial join CLIENT verified={c0['verified']} != 1")
        if h0["archive"] <= 0:
            failures.append(f"initial join HOST archive={h0['archive']} <= 0")
        if h0["archive"] != c0["archive"]:
            failures.append(f"initial join archive mismatch HOST={h0['archive']} vs CLI={c0['archive']}")
        if h0["used"] != c0["used"]:
            failures.append(f"initial join used mismatch HOST={h0['used']} vs CLI={c0['used']}")
        if cold_first_join:
            if h0["used"] != 0 or c0["used"] != 0:
                failures.append(
                    f"initial join expected cold used=0 (HOST={h0['used']}, CLI={c0['used']})"
                )
            if h0["reused"] != 0 or c0["reused"] != 0:
                failures.append(
                    f"initial cold join expected reused=0 (HOST={h0['reused']}, CLI={c0['reused']})"
                )
            if h0["raw"] > 0 and c0["raw"] > 0 and h0["raw"] != c0["raw"]:
                failures.append(f"initial join raw mismatch HOST={h0['raw']} vs CLI={c0['raw']}")
            if h0["files"] > 0 and c0["files"] > 0 and h0["files"] != c0["files"]:
                failures.append(f"initial join files mismatch HOST={h0['files']} vs CLI={c0['files']}")

    host_warm = host_events[1:]
    client_warm = client_events[1:]
    ratios: List[str] = []
    for idx, hrec in enumerate(host_warm, 1):
        min_reuse_pct, max_vs_cold_pct = _warm_bounds(idx)
        raw = int(hrec["raw"])
        arch = int(hrec["archive"])
        reused = int(hrec["reused"])
        wire_pct = (100.0 * arch / raw) if raw > 0 else 0.0
        reuse_pct = (100.0 * reused / raw) if raw > 0 else 0.0
        if cold_archive > 0 and cold_used == 0:
            vs_cold_pct = 100.0 * arch / cold_archive
            vs_cold_s = f"{vs_cold_pct:.1f}%"
        else:
            vs_cold_pct = 0.0
            vs_cold_s = "n/a"
        ratios.append(
            f"#{idx}:{wire_pct:.1f}%(reuse={reuse_pct:.1f}%,vsCold={vs_cold_s},"
            f"skip={hrec['skipped']},patch={hrec['patched']})"
        )
        if hrec["used"] != 1:
            failures.append(f"HOST warm #{idx} fell back to non-delta ZIP (used={hrec['used']})")
        if raw <= 0 or reuse_pct < min_reuse_pct:
            failures.append(
                f"HOST warm #{idx} reuse={reuse_pct:.1f}% < {min_reuse_pct:.1f}% (reused={reused}, raw={raw})"
            )
        if raw > 0 and wire_pct >= 35.0:
            failures.append(f"HOST warm #{idx} archive/raw={wire_pct:.1f}% >= 35.0%")
        if cold_archive > 0 and cold_used == 0 and arch >= cold_archive * (max_vs_cold_pct / 100.0):
            failures.append(
                f"HOST warm #{idx} vsCold={vs_cold_pct:.1f}% >= {max_vs_cold_pct:.1f}% ({arch}/{cold_archive})"
            )
        if hrec["files"] >= 30 and hrec["skipped"] < 20:
            failures.append(f"HOST warm #{idx} skipped={hrec['skipped']} < 20 (files={hrec['files']})")

    for idx, crec in enumerate(client_warm, 1):
        min_reuse_pct, _ = _warm_bounds(idx)
        c_raw = int(crec["raw"])
        c_reuse_pct = (100.0 * crec["reused"] / c_raw) if c_raw > 0 else 0.0
        if crec["used"] != 1 or crec["verified"] != 1:
            failures.append(f"CLIENT warm #{idx} delta verify failed (used={crec['used']}, verified={crec['verified']})")
        if c_raw <= 0 or c_reuse_pct < min_reuse_pct:
            failures.append(f"CLIENT warm #{idx} reuse={c_reuse_pct:.1f}% < {min_reuse_pct:.1f}%")
        if idx <= len(host_warm):
            hrec = host_warm[idx - 1]
            diffs = [
                f"{k}(HOST={hrec[k]} vs CLI={crec[k]})"
                for k in ("raw", "archive", "reused", "files", "skipped", "patched", "full")
                if hrec[k] != crec[k]
            ]
            if diffs:
                failures.append(f"warm #{idx} HOST != CLIENT mismatch: " + ", ".join(diffs))

    status = "PASS" if not failures else f"FAIL({len(failures)}: {'; '.join(failures)})"
    summary = (
        f"cold={cold_archive}B(used={cold_used},v={cold_verified}) "
        f"warm={len(host_warm)}/{len(client_warm)}[{', '.join(ratios)}] Status={status}"
    )
    return failures, summary


evaluate_save_delta_gate = evaluate_delta_gate


def evaluate_net_bulk_gate(state: SmokeState, expected_transfers: int) -> Tuple[List[str], str]:
    failures: List[str] = []
    host_ev = state.host_bulk_events
    cli_ev = state.client_bulk_events
    expected_host_xfers = expected_transfers * max(1, state.expected_clients)
    if len(host_ev) < expected_host_xfers:
        failures.append(f"HOST missing [NET_BULK] SEND events ({len(host_ev)}/{expected_host_xfers})")
    if state.expected_clients <= 1:
        if len(cli_ev) < expected_transfers:
            failures.append(f"CLIENT missing [NET_BULK] RECV events ({len(cli_ev)}/{expected_transfers})")
    else:
        for c_role in client_roles_for_count(state.expected_clients):
            role_ev = state.per_client_bulk_events.get(c_role, [])
            if len(role_ev) < expected_transfers:
                failures.append(f"{c_role} missing [NET_BULK] RECV events ({len(role_ev)}/{expected_transfers})")

    transports: List[str] = []
    mbps_vals: List[float] = []
    ack_ratios: List[str] = []
    allowed_tcp_windows = {
        max(524288, 8388608 // k) for k in range(1, max(1, state.expected_clients) + 1)
    }
    for idx, rec in enumerate(host_ev, 1):
        transports.append(rec["transport"])
        mbps_vals.append(rec["mbps"])
        if rec["ok"] != 1 or rec["err"] != "none":
            failures.append(f"HOST bulk #{idx} failed (ok={rec['ok']}, err={rec['err']})")
        if rec["transport"] == "TCP" and rec["window"] not in allowed_tcp_windows:
            if len(allowed_tcp_windows) == 1:
                failures.append(f"HOST bulk #{idx} TCP window={rec['window']} != 8388608")
            else:
                failures.append(
                    f"HOST bulk #{idx} TCP window={rec['window']} not in {sorted(allowed_tcp_windows)}"
                )
        elif rec["transport"] == "SteamP2P" and rec["window"] not in (1048576, 8388608):
            failures.append(f"HOST bulk #{idx} SteamP2P unexpected window={rec['window']}")

    for idx, rec in enumerate(cli_ev, 1):
        ack_ratios.append(f"#{idx}:{rec['acks']}/{rec['chunks']}")
        if rec["ok"] != 1 or rec["err"] != "none":
            failures.append(f"CLIENT bulk #{idx} failed (ok={rec['ok']}, err={rec['err']})")
        if rec["bytes"] >= 2000000 and rec["chunks"] >= 16:
            ack_cap = max(4, rec["chunks"] // 2)
            if rec["acks"] > ack_cap:
                failures.append(
                    f"CLIENT bulk #{idx} per-chunk ACK storm (acks={rec['acks']} > {ack_cap}, chunks={rec['chunks']})"
                )

    tp_str = ",".join(sorted(set(transports))) if transports else "none"
    mbps_str = (
        f"{min(mbps_vals):.2f}-{max(mbps_vals):.2f}Mbps" if mbps_vals else "n/a"
    )
    status = "PASS" if not failures else f"FAIL({len(failures)}: {'; '.join(failures)})"
    summary = (
        f"xfers={len(host_ev)}/{len(cli_ev)} transport=[{tp_str}] "
        f"speed={mbps_str} acks=[{', '.join(ack_ratios)}] Status={status}"
    )
    return failures, summary


def evaluate_lockstep_net_gate(state: SmokeState, expect_disconnect: bool) -> Tuple[List[str], str]:
    failures: List[str] = []
    events = state.lockstep_net_events
    warns = [e for e in events if e["kind"] == "silence_warn"]
    diags = [e for e in events if e["kind"] == "disconnect_diag"]
    timeout_diags = [e for e in diags if e["reason"] == "silence_timeout"]

    if not expect_disconnect:
        for e in timeout_diags:
            failures.append(
                f"unexpected [LOCKSTEP_NET] disconnect_diag reason=silence_timeout on {e['role']} "
                f"(silenceMs={e['silence_ms']}, limitMs={e['limit_ms']}, mode={e['mode'] or 'unknown'})"
            )
    else:
        expected_limit_for_mode = {"tcp": 20000, "gns": 20000, "legacy": 20000}
        valid_diags = [
            e for e in diags
            if e["mode"] in expected_limit_for_mode and e["limit_ms"] == expected_limit_for_mode[e["mode"]]
        ]
        if not diags:
            failures.append("missing [LOCKSTEP_NET] disconnect_diag entry on Host or Client (expect_disconnect=True)")
        elif not valid_diags:
            observed = ", ".join(
                f"{e['role']}(reason={e['reason'] or 'none'},mode={e['mode'] or 'missing'},limitMs={e['limit_ms']})"
                for e in diags
            )
            failures.append(
                f"no [LOCKSTEP_NET] disconnect_diag with valid mode/limitMs "
                f"(tcp|gns|legacy->20000); observed=[{observed}]"
            )

    modes = sorted({e["mode"] for e in diags if e["mode"]}) or ["none"]
    reasons = sorted({e["reason"] for e in diags if e["reason"]}) or ["none"]
    status = "PASS" if not failures else f"FAIL({len(failures)}: {'; '.join(failures)})"
    summary = (
        f"expect_disconnect={int(expect_disconnect)} warns={len(warns)} diags={len(diags)} "
        f"timeouts={len(timeout_diags)} modes=[{','.join(modes)}] reasons=[{','.join(reasons)}] Status={status}"
    )
    return failures, summary


def evaluate_prev_crash_dedup_gate(state: SmokeState) -> Tuple[List[str], str]:
    failures: List[str] = []
    hits = state.spurious_prev_crash_events
    if hits:
        failures.append(f"spurious PREV_CRASH/HOST_PREV_CRASH remote log send(s) detected ({len(hits)}: {hits[0]})")
    status = "PASS" if not failures else f"FAIL({len(failures)}: {'; '.join(failures)})"
    summary = f"spurious={len(hits)} Status={status}"
    return failures, summary


STALE_CRASH_MARKER_FILES = (
    "RepublicMP_LastCrash.log",
    "RepublicMP_PrevCrashSent.marker",
    "republicmp_crash_sent.dat",
)


def cleanup_stale_crash_markers(*inst_dirs: Path) -> None:
    for d in inst_dirs:
        for name in STALE_CRASH_MARKER_FILES:
            p = d / name
            if p.is_file():
                p.unlink()


def evaluate_shutdown_result(
    role_results: Dict[str, Tuple[Optional[int], bool]],
    crash_log_roles: Sequence[str],
    drained_texts: Dict[str, str],
    timeout_s: float = 20.0,
    allow_client_conflict: bool = False,
) -> Optional[str]:
    issues: List[str] = []
    extra_cli_roles = sorted(r for r in role_results.keys() if r not in ("CLIENT", "HOST"))
    ordered_roles = ("CLIENT", *extra_cli_roles, "HOST")
    for role in ordered_roles:
        if role not in role_results:
            continue
        rc, timed_out = role_results[role]
        if timed_out:
            issues.append(f"[{role}] hung > {timeout_s:g}s after WM_CLOSE and required TerminateProcess")
        elif rc is None:
            issues.append(f"[{role}] exit code unavailable after WM_CLOSE")
        elif rc != 0:
            issues.append(f"[{role}] non-zero exit code on WM_CLOSE: rc={rc} (0x{rc & 0xFFFFFFFF:08X})")
    for role in crash_log_roles:
        issues.append(f"[{role}] RepublicMP_LastCrash.log appeared during shutdown")
    for key, text in drained_texts.items():
        if not text:
            continue
        m_cidx = re.match(r"^(CLI\d+)_", key)
        if key.startswith("HOST"):
            role = "HOST"
        elif m_cidx:
            role = m_cidx.group(1)
        else:
            role = "CLIENT"
        bad = scan_forbidden_lines(text, role, allow_conflict=(allow_client_conflict and role != "HOST"))
        if bad:
            issues.append(f"post-WM_CLOSE drain ({key}): {bad}")
    return "; ".join(issues) if issues else None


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
    mode: Optional[int] = None,
    dll_plugin_sync_probe: bool = False,
    frontline_e2e: bool = False,
) -> Tuple[Tuple[str, str], ...]:
    if profile == "soak":
        return ()
    if profile == "lifecycle":
        steps: List[Tuple[str, str]] = [
            ("POST_LOAD_TRANSITION_PARITY", "HOST"),
            ("POST_LOAD_TRANSITION_PARITY", "CLIENT"),
            ("ACHIEVEMENTS_ELIGIBILITY_PROBE", "HOST"),
            ("ACHIEVEMENTS_ELIGIBILITY_PROBE", "CLIENT"),
        ]
        if dll_plugin_sync_probe:
            steps.extend([
                ("DLL_MOD_COOP_AUTO_SYNC", "HOST"),
                ("DLL_MOD_COOP_AUTO_SYNC", "CLIENT"),
            ])
            if resync:
                steps.extend([
                    ("LIVE_RESYNC", "HOST"),
                    ("RESYNC_TIMER_RESET", "HOST"),
                    ("RESYNC_TIMER_RESET", "CLIENT"),
                ])
        if frontline_e2e:
            steps.extend([
                ("FRONTLINE_CATALOG_PARITY", "HOST"),
                ("FRONTLINE_CATALOG_PARITY", "CLIENT"),
                ("PLACE_DEPOT_HOST", "HOST"),
                ("FRONTLINE_PLACE_DEFENCE", "HOST"),
                ("FRONTLINE_PLACE_FACTORY", "CLIENT"),
                ("FRONTLINE_BUY_FL_VEHICLE", "HOST"),
            ])
            if resync:
                steps.extend([
                    ("LIVE_RESYNC", "HOST"),
                    ("RESYNC_TIMER_RESET", "HOST"),
                    ("RESYNC_TIMER_RESET", "CLIENT"),
                    ("FRONTLINE_POST_RESYNC_PARITY", "HOST"),
                    ("FRONTLINE_POST_RESYNC_PARITY", "CLIENT"),
                ])
        if lan_discovery:
            steps.append(("LAN_DISCOVERY_JOIN", "CLIENT"))
        if reconnect_enabled:
            steps.append(("RESYNC_TIMER_RESET", "CLIENT"))
            steps.append(("CLIENT_TOOLCO_AND_AUTOSEARCH", "CLIENT"))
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
        ("PLACE_RESIDENTIAL_HOST", "HOST"),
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
            ("ROAD_ONEWAY_TWOWAY_HOST", "HOST"),
            ("ROAD_DEMOLISH_CLEANUP", "HOST"),
            ("ROAD_JOIN_HUB_HOST", "HOST"),
            ("ROAD_SIGN_PLACE_TOGGLE_HOST", "HOST"),
            ("CARGO_SETTINGS_LINK_HOST", "HOST"),
            ("CAPTURE_BLD_SWITCH", "HOST"),
            ("CAPTURE_VEH_SWITCH", "HOST"),
            ("CAPTURE_SETTING_DIFF", "HOST"),
            ("UTILITY_TRANSIENT_HASH_INVARIANCE", "CLIENT"),
            ("PED_CONCURRENT_DRAG_HOST", "HOST"),
            ("PED_CONCURRENT_DRAG_PLACE", "CLIENT"),
            ("SOFTSYNC_ACTIVE_PATH_CATCHUP", "CLIENT"),
            ("DISASTER_HELD_FRAME_GUARD", "HOST"),
            ("F1_WIREFRAME_GRID_SNAP_HOST", "HOST"),
            ("CO_RESIDENTIAL_AUTO_MOVEIN_COMPLETE", "HOST"),
            ("CO_RESIDENTIAL_GET_CITIZENS_B00", "HOST"),
            ("CONSTR_GUARDS_CLAMP_INVITE_RELOCATE", "HOST"),
            ("PAUSED_BLUEPRINT_DEMOLISH_DRAIN", "HOST"),
            ("PAUSED_CANCEL_DEMOLISH_AND_HOOK_DEDUP", "HOST"),
            ("HELDFRAME_VEH_CARGO_STOP_HOST", "HOST"),
            ("ACTIVE_BLD_DEMOLISH_SCRUB_HOST", "HOST"),
            ("DLC_POWER_HIGH_AND_BLOCK_HOST", "HOST"),
            ("CAT6_LSHIFT_DETERMINISM_PROBE", "HOST"),
            ("NET_VEH_DEMOL_AND_RAIL_UPG_HOST", "HOST"),
            ("SOFTSYNC_BLD_PROD_CONVERGE_CLIENT", "CLIENT"),
            ("CO_SOURCE_REORDER_AND_OFFICE_DEMOLISH_SCRUB", "HOST"),
            ("LINE_ACCEPT_AND_VEH_COPY_REPLACE", "HOST"),
            ("OPEN_WINDOW_REMOTE_DEMOLISH_SAFETY", "CLIENT"),
            ("TERRAIN_BRUSH_HOST", "HOST"),
            ("TERRAIN_BRUSH_CLIENT", "CLIENT"),
            ("PAUSED_TERRAIN_BRUSH_HOST", "HOST"),
            ("NET_DEMOL_PLACE_SECOND_ROAD", "HOST"),
            ("TREE_PLANT_CLEAR_HOST", "HOST"),
            ("TREE_PLANT_CLEAR_CLIENT", "CLIENT"),
            ("ACHIEVEMENTS_ELIGIBILITY_PROBE", "HOST"),
            ("ACHIEVEMENTS_ELIGIBILITY_PROBE", "CLIENT"),
            ("POST_LOAD_TRANSITION_PARITY", "HOST"),
            ("POST_LOAD_TRANSITION_PARITY", "CLIENT"),
            ("CLIENT_SPEED_MODES", "HOST"),
            ("CLIENT_SPEED_MODES", "CLIENT"),
            ("SOFT_SYNC_BLD_IDENTITY", "CLIENT"),
            ("BLD_AUTOCONN_PORT_TO_PORT", "HOST"),
            ("BLD_AUTOCONN_PORT_TO_PORT", "CLIENT"),
            ("BLD_CTRL_SUPPRESS_AUTOCONN", "HOST"),
            ("BLD_CTRL_SUPPRESS_AUTOCONN", "CLIENT"),
            ("FARM_FIELDS_PLACE_ASSIGN_DEMOLISH", "HOST"),
            ("FARM_FIELDS_PLACE_ASSIGN_DEMOLISH", "CLIENT"),
            ("DO_DEBOUNCE_AND_INTRANSIT_ROAD_HEAL", "HOST"),
            ("DO_DEBOUNCE_AND_INTRANSIT_ROAD_HEAL", "CLIENT"),
            ("BLDPICK_GUARD_AND_SOFTSYNC_STEADY", "HOST"),
            ("BLDPICK_GUARD_AND_SOFTSYNC_STEADY", "CLIENT"),
        ])
    elif mode != 0:
        common.extend([
            ("PLACE_FOREIGN_REFUSED", "CLIENT"),
            ("STATE_TRANSFER_W2E", "HOST"),
            ("CONCURRENT_RESEARCH_HOST", "HOST"),
            ("CONCURRENT_RESEARCH_CLIENT", "CLIENT"),
        ])
    if profile == "full":
        common.extend([
            ("PLACE_CONSTR_STOP_PAY", "HOST"),
            ("ROAD_BUILD_HOST", "HOST"),
            ("FOOTPATH_JOIN_ROAD", "HOST"),
            ("ROAD_UPGRADE_HOST", "HOST"),
            ("ROAD_ONEWAY_TWOWAY_HOST", "HOST"),
            ("ROAD_DEMOLISH_CLEANUP", "HOST"),
            ("ROAD_JOIN_HUB_HOST", "HOST"),
            ("ROAD_SIGN_PLACE_TOGGLE_HOST", "HOST"),
            ("ROAD_JOIN_HUB_CLIENT", "CLIENT"),
            ("ROAD_SIGN_PLACE_TOGGLE_CLIENT", "CLIENT"),
            ("CARGO_SETTINGS_LINK_HOST", "HOST"),
            ("CARGO_SETTINGS_STOP_CLIENT", "CLIENT"),
            ("NET_POWER_BUILD_DEMOLISH", "HOST"),
            ("NET_PIPE_BUILD_DEMOLISH", "HOST"),
            ("NET_RAIL_BUILD_DEMOLISH", "HOST"),
            ("NET_SECOND_ROAD_BUILD_DEMOLISH", "HOST"),
            ("CAPTURE_BLD_SWITCH", "HOST"),
            ("CAPTURE_VEH_SWITCH", "HOST"),
            ("CAPTURE_SETTING_DIFF", "HOST"),
            ("CAPTURE_GAME_RULES_GUARD", "HOST"),
            ("VEH_ACTIONS_HOST", "HOST"),
            ("AUTO_REPLACE_SET_CLEAR", "HOST"),
            ("BORDER_STOP_ADD_DELETE_HOST", "HOST"),
            ("LINE_CREATE_DELETE", "HOST"),
            ("TERRAIN_BRUSH_HOST", "HOST"),
            ("TERRAIN_BRUSH_CLIENT", "CLIENT"),
            ("PAUSED_TERRAIN_BRUSH_HOST", "HOST"),
            ("NET_DEMOL_PLACE_SECOND_ROAD", "HOST"),
            ("TREE_PLANT_CLEAR_HOST", "HOST"),
            ("TREE_PLANT_CLEAR_CLIENT", "CLIENT"),
            ("ACHIEVEMENTS_ELIGIBILITY_PROBE", "HOST"),
            ("ACHIEVEMENTS_ELIGIBILITY_PROBE", "CLIENT"),
            ("SAME_TICK_COLLISION_BURST", "HOST"),
            ("SAME_TICK_COLLISION_BURST", "CLIENT"),
            ("UTILITY_TRANSIENT_HASH_INVARIANCE", "CLIENT"),
            ("PED_CONCURRENT_DRAG_HOST", "HOST"),
            ("PED_CONCURRENT_DRAG_PLACE", "CLIENT"),
            ("SOFTSYNC_ACTIVE_PATH_CATCHUP", "CLIENT"),
            ("MEASUREMENT_TOOL_ISOLATION", "HOST"),
            ("DISASTER_HELD_FRAME_GUARD", "HOST"),
            ("F1_WIREFRAME_GRID_SNAP_HOST", "HOST"),
            ("CO_RESIDENTIAL_AUTO_MOVEIN_COMPLETE", "HOST"),
            ("CO_RESIDENTIAL_GET_CITIZENS_B00", "HOST"),
            ("CONSTR_GUARDS_CLAMP_INVITE_RELOCATE", "HOST"),
            ("PAUSED_BLUEPRINT_DEMOLISH_DRAIN", "HOST"),
            ("PAUSED_CANCEL_DEMOLISH_AND_HOOK_DEDUP", "HOST"),
            ("HELDFRAME_VEH_CARGO_STOP_HOST", "HOST"),
            ("ACTIVE_BLD_DEMOLISH_SCRUB_HOST", "HOST"),
            ("DLC_POWER_HIGH_AND_BLOCK_HOST", "HOST"),
            ("CAT6_LSHIFT_DETERMINISM_PROBE", "HOST"),
            ("NET_VEH_DEMOL_AND_RAIL_UPG_HOST", "HOST"),
            ("SOFTSYNC_BLD_PROD_CONVERGE_CLIENT", "CLIENT"),
            ("CO_SOURCE_REORDER_AND_OFFICE_DEMOLISH_SCRUB", "HOST"),
            ("LINE_ACCEPT_AND_VEH_COPY_REPLACE", "HOST"),
            ("RAIL_SIGNAL_PLACE_AND_REMOVE", "HOST"),
            ("OPEN_WINDOW_REMOTE_DEMOLISH_SAFETY", "CLIENT"),
            ("FACTORY_DIR_AND_GROUP_PLAN_START", "HOST"),
            ("POST_LOAD_TRANSITION_PARITY", "HOST"),
            ("POST_LOAD_TRANSITION_PARITY", "CLIENT"),
            ("CLIENT_SPEED_MODES", "HOST"),
            ("CLIENT_SPEED_MODES", "CLIENT"),
            ("SOFT_SYNC_BLD_IDENTITY", "CLIENT"),
            ("BLD_AUTOCONN_PORT_TO_PORT", "HOST"),
            ("BLD_AUTOCONN_PORT_TO_PORT", "CLIENT"),
            ("BLD_CTRL_SUPPRESS_AUTOCONN", "HOST"),
            ("BLD_CTRL_SUPPRESS_AUTOCONN", "CLIENT"),
            ("FARM_FIELDS_PLACE_ASSIGN_DEMOLISH", "HOST"),
            ("FARM_FIELDS_PLACE_ASSIGN_DEMOLISH", "CLIENT"),
            ("DO_DEBOUNCE_AND_INTRANSIT_ROAD_HEAL", "HOST"),
            ("DO_DEBOUNCE_AND_INTRANSIT_ROAD_HEAL", "CLIENT"),
            ("BLDPICK_GUARD_AND_SOFTSYNC_STEADY", "HOST"),
            ("BLDPICK_GUARD_AND_SOFTSYNC_STEADY", "CLIENT"),
        ])
        if mode != 0:
            common.extend([
                ("PLACE_BORDER_ZONE", "HOST"),
                ("ROAD_JOIN_HUB_CONSTR_BMOD_HOST", "HOST"),
                ("ROAD_JOIN_HUB_CONSTR_BMOD_CLIENT", "CLIENT"),
                ("STATE_TRANSFER_BOTH", "HOST"),
                ("BANK_LOAN_HOST_RUB", "HOST"),
                ("BANK_LOAN_CLIENT_USD", "CLIENT"),
                ("TWO_STATES_VEH_OWNER_SHIFT_AND_CROSS_BORDER", "HOST"),
                ("TWO_STATES_VEH_OWNER_SHIFT_AND_CROSS_BORDER", "CLIENT"),
            ])
    if resync:
        common.append(("LIVE_RESYNC", "HOST"))
        common.append(("RESYNC_TIMER_RESET", "HOST"))
        common.append(("RESYNC_TIMER_RESET", "CLIENT"))
        if profile == "full":
            common.append(("CLIENT_TOOLCO_AND_AUTOSEARCH", "CLIENT"))
    if lan_discovery:
        common.append(("LAN_DISCOVERY_JOIN", "CLIENT"))
    return tuple(common)


def required_parity_tags_for_profile(
    profile: str,
    resync: bool,
    resync_count: int = 1,
    reconnect_enabled: bool = False,
    dll_plugin_sync_probe: bool = False,
    frontline_e2e: bool = False,
) -> Tuple[str, ...]:
    if profile == "soak":
        return ()
    if profile == "lifecycle":
        if (dll_plugin_sync_probe or frontline_e2e) and resync:
            return ("BASELINE", "PRE_RESYNC", "POST_RESYNC")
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
        tags.extend(["AFTER_BLOCK2", "POST_AUTOCONN", "AFTER_AUTOCONN"])
    if profile == "full":
        tags.append("AFTER_BURST")
    if resync:
        tags.extend(["PRE_RESYNC", "POST_RESYNC"])
        if profile == "full" and resync_count >= 2:
            tags.append("POST_RESYNC_G2")
    return tuple(tags)


def resolve_loader_log_path(instance_dir: Path) -> Path:
    nested_dll = instance_dir / "TesmioLoader" / "build" / "tesmioloader.dll"
    if nested_dll.is_file():
        return instance_dir / "TesmioLoader" / "build" / "tesmioloader.log"
    return instance_dir / "tesmioloader.log"


def all_completion_criteria_met(state: SmokeState, args: argparse.Namespace, actions_enabled: bool) -> bool:
    if not state.base_stats_captured or state.start_tick is None or state.resync_in_progress or state.reconnect_in_progress:
        return False
    if state.cumulative_ticks() < args.ticks or state.max_matched_tick <= 0:
        return False
    reconnect_enabled = bool(args.reconnect_at > 0)
    if reconnect_enabled and not state.reconnect_done:
        return False
    effective_mode = state.runtime_mode if state.runtime_mode is not None else args.mode
    dll_probe_on = bool(getattr(args, "dll_plugin_sync_probe", False))
    frontline_on = bool(getattr(args, "frontline_e2e", False))
    req_steps = required_steps_for_profile(
        args.profile, args.resync, args.lan_discovery, reconnect_enabled, effective_mode,
        dll_probe_on, frontline_on,
    )
    if actions_enabled:
        if any(st == "SUBMITTED" for st in state.act_states.values()):
            return False
        if req_steps and not any(st == "VERIFIED" for st in state.act_states.values()):
            return False
        if args.strict_actions or args.profile in ("full", "one_state"):
            for key in req_steps:
                if state.act_states.get(key) != "VERIFIED":
                    return False
            for tag in required_parity_tags_for_profile(
                args.profile, args.resync, args.resync_count, reconnect_enabled,
                dll_probe_on, frontline_on,
            ):
                if tag not in state.parity_verified_tags:
                    return False
    if getattr(args, "conflict_probe", False) and "BASELINE" not in state.parity_verified_tags:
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
    parser.add_argument("--self-test", action="store_true",
                        help="Run offline unit self-tests for regexes, delta/perf/shutdown gates, and exit")
    parser.add_argument("--ticks", type=int, default=360, help="Minimum simulated Lockstep ticks to verify (default: 360)")
    parser.add_argument("--save", default=None, help="Explicit save folder/path or 'auto-heavy' for largest compatible save")
    parser.add_argument("--timeout", type=int, default=240, help="Overall timeout in seconds (default: 240)")
    parser.add_argument("--speed", type=int, default=2, choices=(1, 2), help="Target Lockstep speed for Host auto-resume (default: 2)")
    parser.add_argument("--no-sync", action="store_true", help="Skip syncing DLLs from TesmioLoader/build before launch")
    parser.add_argument("--keep-client-backup", action="store_true",
                        help="Preserve existing CLIENT coop_client_backup instead of clearing it for a deterministic cold first join")
    parser.add_argument("--actions", action="store_true", help="Enable active smoke scenario (REPUBLICMP_SMOKE_ACTIONS=1)")
    parser.add_argument("--profile", default="quick", choices=("quick", "full", "one_state", "soak", "chaos", "lifecycle"),
                        help="Active smoke scenario profile (default: quick)")
    parser.add_argument("--clients", type=int, default=1,
                        help="Number of Client SOVIET64.exe instances to launch (1..2, default: 1)")
    parser.add_argument("--mode", type=int, default=None, choices=(0, 1),
                        help="Override co-op mode in ephemeral save & REPUBLICMP_AUTO_MODE (0=OneState, 1=TwoStates)")
    parser.add_argument("--border-orient", type=int, default=None, choices=(0, 1),
                        help="Override border orientation in ephemeral save & REPUBLICMP_AUTO_BORDER_ORIENT (0=Vertical X=0, 1=Diagonal X=Z)")
    parser.add_argument("--pack-mode", type=int, default=None, choices=(0, 1, 2),
                        help="Transiently override ModSync pack mode via REPUBLICMP_AUTO_PACK_MODE (0=HostMods, 1=SaveOnly, 2=VanillaOnly)")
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
    parser.add_argument("--minimize", dest="minimize", action="store_true",
                        help="Launch Host/Client minimized (SW_SHOWMINNOACTIVE) and suppress popups (default: ON)")
    parser.add_argument("--no-minimize", "--foreground", dest="minimize", action="store_false",
                        help="Opt-out of minimized launch (use SW_SHOWNOACTIVATE)")
    parser.set_defaults(minimize=True)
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
    parser.add_argument("--conflict-probe", action="store_true",
                        help="Stage dummy conflicting DLLs in client/plugins to verify Loader & Conflict Guard E2E")
    parser.add_argument("--dll-plugin-sync-probe", action="store_true",
                        help="Stage coop_probe.dll (Host mult=77, Client mult=13) + Client-only blackbox_probe.dll for [E2E 5/5]")
    parser.add_argument("--frontline-e2e", action="store_true",
                        help="Stage Frontline 0.6.3 (3835680832) via stage_frontline_test.ps1, run full Co-op E2E + Live Resync, and clean in try/finally")
    return parser


def validate_cli_args(args: argparse.Namespace) -> Optional[str]:
    if args.clients < 1 or args.clients > 2:
        return f"--clients must be 1..2 (got {args.clients})"
    if args.clients > 1 and args.mode == 1:
        return "--clients > 1 is not supported with --mode 1 (Two-States mode is strictly locked to 2 players)"
    if args.clients > 1 and (not args.minimize or args.foreground_ui):
        return "--clients > 1 requires minimized mode (cannot combine with --no-minimize / --foreground / --foreground-ui)"
    return None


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


def _read_log_tail_lines(path: Path, max_lines: int = 40) -> List[str]:
    if not path.is_file():
        return ["<missing>"]
    try:
        lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
    except OSError as exc:
        return [f"<read error: {exc}>"]
    return lines[-max_lines:]


def archive_failure_bundle(
    repo_root: Path,
    host_dir: Path,
    client_dir: Path,
    csv_path: Optional[Path],
    argv_list: Sequence[str],
    seed: int,
    failure_reason: str,
    state: Optional[SmokeState] = None,
    perf_summary: str = "",
    delta_summary: str = "",
    lockstep_net_summary: str = "",
    prev_crash_summary: str = "",
) -> Path:
    bundle_dir = repo_root / "local" / "smoke_reports" / f"fail_{time.strftime('%Y%m%d_%H%M%S')}_seed{seed}"
    bundle_dir.mkdir(parents=True, exist_ok=True)
    copy_pairs = [
        (host_dir / "RepublicMP_Diagnostics.log", "host_diag.log"),
        (host_dir / "RepublicMP_Diagnostics.prev.log", "host_diag.prev.log"),
        (host_dir / "tesmioloader.log", "host_loader.log"),
        (host_dir / "tesmioloader.prev.log", "host_loader.prev.log"),
        (host_dir / "RepublicMP_LastCrash.log", "host_crash.log"),
        (client_dir / "RepublicMP_Diagnostics.log", "client_diag.log"),
        (client_dir / "RepublicMP_Diagnostics.prev.log", "client_diag.prev.log"),
        (client_dir / "RepublicMP_Diagnostics.log.pre_reconnect", "client_diag.pre_reconnect"),
        (client_dir / "tesmioloader.log", "client_loader.log"),
        (client_dir / "tesmioloader.prev.log", "client_loader.prev.log"),
        (client_dir / "tesmioloader.log.pre_reconnect", "client_loader.pre_reconnect"),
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

    lines_out = [
        f"Reason: {failure_reason}",
        f"Seed: {seed}",
        f"Repro: {repro_cmd}",
    ]
    if state is not None:
        act_parts = [f"{step}({role})={st}" for (step, role), st in sorted(state.act_states.items())]
        lines_out.append(f"RuntimeMode: {state.runtime_mode}")
        lines_out.append(f"SMOKE_ACT ({len(act_parts)}): " + (", ".join(act_parts) if act_parts else "none"))
        lines_out.append(
            f"PARITY_VERIFIED ({len(state.parity_verified_tags)}): "
            + (", ".join(state.parity_verified_tags) if state.parity_verified_tags else "none")
        )
    if perf_summary:
        lines_out.append(f"PERF_GATES: {perf_summary}")
    if delta_summary:
        lines_out.append(f"SAVE_DELTA_GATE: {delta_summary}")
    if lockstep_net_summary:
        lines_out.append(f"LOCKSTEP_NET_GATE: {lockstep_net_summary}")
    if prev_crash_summary:
        lines_out.append(f"PREV_CRASH_DEDUP_GATE: {prev_crash_summary}")
    lines_out.append("")
    lines_out.append("=== Last 40 lines of HOST_DIAG ===")
    lines_out.extend(_read_log_tail_lines(host_dir / "RepublicMP_Diagnostics.log", 40))
    lines_out.append("")
    lines_out.append("=== Last 40 lines of CLI_DIAG ===")
    lines_out.extend(_read_log_tail_lines(client_dir / "RepublicMP_Diagnostics.log", 40))

    (bundle_dir / "repro.txt").write_text("\n".join(lines_out) + "\n", encoding="utf-8")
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
    minimize: bool = False,
) -> Tuple[Optional[PROCESS_INFORMATION], Optional[str]]:
    print("[RECONNECT] Closing CLIENT cleanly via WM_CLOSE ...", flush=True)
    post_wm_close_to_pid(client_pi.dwProcessId)
    close_deadline = time.monotonic() + 15.0
    cli_rc: Optional[int] = None
    cli_timed_out = False
    while time.monotonic() < close_deadline:
        rc = get_process_exit_code(client_pi.hProcess)
        if rc is not None:
            kernel32.WaitForSingleObject(client_pi.hProcess, 5000)
            cli_rc = rc
            break
        time.sleep(0.25)
    else:
        cli_timed_out = True
        kernel32.TerminateProcess(client_pi.hProcess, 1)
    kernel32.CloseHandle(client_pi.hProcess)

    drained: Dict[str, str] = {}
    for key in ("CLI_DIAG", "CLI_LOAD"):
        chunk, offsets[key] = read_appended_text(logs[key], offsets[key])
        drained[key] = partials[key] + chunk
        partials[key] = ""
    crash_roles = ["CLIENT"] if (client_dir / "RepublicMP_LastCrash.log").is_file() else []
    shutdown_err = evaluate_shutdown_result(
        {"CLIENT": (cli_rc, cli_timed_out)}, crash_roles, drained, timeout_s=15.0
    )
    if shutdown_err:
        return None, f"[RECONNECT] {shutdown_err}"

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
    new_pi = launch_game_process(
        client_dir / "SOVIET64.exe", client_dir, reconn_env,
        show_cmd=window_show_command(minimize),
    )
    if minimize:
        minimize_process_windows(new_pi.dwProcessId)
    print(f"[RECONNECT] Relaunched CLIENT pid={new_pi.dwProcessId} (awaiting rejoin)...", flush=True)
    return new_pi, None


def _self_test_forbidden_and_act() -> None:
    positive_samples = [
        ("CRASH_CATEGORY", "[2026-12-03] [CRASH  ] fatal exception"),
        ("VEH_UEF_EXCEPTION", "[VEH] EXCEPTION 0xC0000005 at 0x7FF7"),
        ("VEH_UEF_EXCEPTION", "[UEF] EXCEPTION 0xC00000FD stack overflow"),
        ("TERMINATE", "[TERMINATE] std::terminate called"),
        ("ACCESS_VIOLATION", "EXCEPTION_ACCESS_VIOLATION at 0x1234"),
        ("ACCESS_VIOLATION", "Access Violation: read 0x0"),
        ("SEH_FAULT", "WARN: [CARGO] seh_fault op=read kind=0 rec=0 half=0 SEH fault 0xC0000005"),
        ("CARGO_OOM", "WARN: [CARGO] link_oom src=1234 dst=5678 freedLink=1"),
        ("DELTA_VERIFY_FAIL", "[SAVE_DELTA] verification FAILED on buildings.bin"),
        ("DELTA_VERIFY_FAIL", "[SAVE_DELTA] verify_fail file=[buildings.bin] op=1 ioErr=0 size=1/2 crc=0/0 fnv=0/0"),
        ("DELTA_MANIFEST_FAIL", "[SAVE_DELTA] host: manifest parse failed (12 bytes, err=bad_magic)"),
        ("DELTA_MANIFEST_FAIL", "[SAVE_DELTA] manifest_recv role=HOST bytes=12 files=0 blocks=0 blockSize=0 parseOk=0 err=bad_magic ms=1"),
        ("DELTA_SKIP_MANIFEST", "[SAVE_DELTA] client: skipping delta manifest after prior unpack failure"),
        ("NET_BULK_FAIL", "[NET_BULK] dir=SEND transport=TCP bytes=100 ms=5 mbps=0.10 window=4194304 peakInFlight=100 winWaits=0(0ms) acks=0 chunks=1 ok=0 err=invalid_ack"),
        ("INVALID_ACK", "NETWORK: invalid ACK 99999 > sentTotal 1000"),
        ("PURCHASE_REFUSED", "PURCHASE: refused foreign depot"),
        ("CONFLICT_DETECTED", "[2026-12-04] [CONFLICT] WARN [FOREIGN_MP_BLOCKED] file=multiplayer.dll"),
        ("CONFLICT_DETECTED", "republicmp  [CONFLICT] WARN FOREIGN_MP_LOADED: multiplayer.dll"),
        ("WORLD_B32_SPAM", "SWITCH: world setting (category 0x0), 1 word(s) from +0xB32: made"),
        ("WORLD_B32_SPAM", "SWITCH: world setting (category 0x0), 1 byte(s) from +0xB33: made"),
    ]
    for expected_label, sample in positive_samples:
        hit = scan_forbidden_lines(sample, "HOST")
        assert hit is not None and expected_label in hit, f"Expected {expected_label} match for: {sample!r}, got {hit!r}"

    clean_lines = "\n".join([
        "INIT:  Crash hooks installed: veh=1 uef=1 terminate=1 prevUef=00007FF0 tid=1234",
        f"[2026-12-04] [INIT   ] {CONFLICT_CLEAN_MARKER}",
        "Lockstep: Tick=100 | MatchedTick=100 | Paused=0 | Speed=2 | Desync=''",
        "[NET_BULK] dir=SEND transport=TCP bytes=5000 ms=2 mbps=2.50 window=4194304 peakInFlight=5000 winWaits=0(0ms) acks=1 chunks=1 ok=1 err=none",
        "[SAVE_DELTA] manifest_recv role=HOST bytes=128 files=60 blocks=1000 blockSize=65536 parseOk=1 err=none ms=1",
    ])
    assert scan_forbidden_lines(clean_lines, "HOST") is None, "Clean boot/telemetry lines must not false-positive"
    desync_hit = scan_forbidden_lines("Lockstep: Tick=42 | MatchedTick=40 | Paused=0 | Speed=2 | Desync='tick 42 mismatch'", "HOST")
    assert desync_hit is not None and "desync" in desync_hit.lower()

    st_clean = SmokeState()
    assert evaluate_conflict_clean_gate(st_clean) is not None
    assert process_log_chunk(st_clean, "HOST_DIAG", "HOST", f"[INIT   ] {CONFLICT_CLEAN_MARKER}\n", strict_actions=True) is None
    assert evaluate_conflict_clean_gate(st_clean) is not None  # CLIENT still missing
    assert process_log_chunk(st_clean, "CLI_DIAG", "CLIENT", f"[INIT   ] {CONFLICT_CLEAN_MARKER}\n", strict_actions=True) is None
    assert evaluate_conflict_clean_gate(st_clean) is None

    import tempfile
    with tempfile.TemporaryDirectory() as td:
        inst_root = Path(td) / "inst"
        inst_root.mkdir()
        assert resolve_loader_log_path(inst_root) == inst_root / "tesmioloader.log"
        nested_dir = inst_root / "TesmioLoader" / "build"
        nested_dir.mkdir(parents=True)
        (nested_dir / "tesmioloader.dll").write_bytes(b"dll")
        assert resolve_loader_log_path(inst_root) == nested_dir / "tesmioloader.log"

    st = SmokeState()
    err = process_log_chunk(
        st, "HOST_DIAG", "HOST",
        "[SMOKE_ACT] step=BORDER_STOP_ADD_DELETE_HOST role=HOST status=VERIFIED gen=0 tick=558 detail=stops=0->1->0\n"
        "[SMOKE_ACT] step=LEGACY_STEP role=HOST status=VERIFIED detail=legacy_ok\n",
        strict_actions=True,
    )
    assert err is None
    assert st.act_states[("BORDER_STOP_ADD_DELETE_HOST", "HOST")] == "VERIFIED"
    assert st.act_states[("LEGACY_STEP", "HOST")] == "VERIFIED"
    skip_err = process_log_chunk(
        st, "HOST_DIAG", "HOST",
        "[SMOKE_ACT] step=OPT_STEP role=HOST status=SKIPPED gen=0 tick=600 detail=skip\n",
        strict_actions=True,
    )
    assert skip_err is not None and "SKIPPED" in skip_err


def _self_test_parity_and_profiles() -> None:
    st = SmokeState()
    line_h = (
        "[SMOKE_PARITY] tag=AFTER_BLOCK4 role=HOST tick=852 all=1111222233334444 "
        "bld=90 con=1 veh=46 cit=5020 lines=3 loans=1 net=AAAA0000BBBB1111 rub=100/200 usd=300/400 "
        "clk=0000000000000001 bldh=0000000000000002 conh=0000000000000003 vehh=0000000000000004 "
        "pos=0000000000000005 cith=0000000000000006 linh=0000000000000007 loanh=0000000000000008 "
        "rsch=0000000000000009 spc=000000000000000A\n"
    )
    line_c = line_h.replace("role=HOST", "role=CLIENT")
    assert process_log_chunk(st, "HOST_DIAG", "HOST", line_h, True) is None
    assert process_log_chunk(st, "CLI_DIAG", "CLIENT", line_c, True) is None
    assert "AFTER_BLOCK4" in st.parity_verified_tags

    st_diff = SmokeState()
    assert process_log_chunk(st_diff, "HOST_DIAG", "HOST", line_h, True) is None
    line_bad = line_c.replace("rsch=0000000000000009", "rsch=DEADBEEFDEADBEEF")
    diff_err = process_log_chunk(st_diff, "CLI_DIAG", "CLIENT", line_bad, True)
    assert diff_err is not None and "rsch(HOST=0000000000000009 vs CLI=DEADBEEFDEADBEEF)" in diff_err

    st_mode = SmokeState()
    assert process_log_chunk(
        st_mode, "HOST_DIAG", "HOST",
        "[SMOKE_DISCOVERY] role=HOST profile=full mode=0 vehCount=45 citCount=5000 bldCount=84 rubWest=100 rubEast=100\n",
        True,
    ) is None
    assert st_mode.runtime_mode == 0
    full_m0 = required_steps_for_profile("full", resync=False, mode=0)
    full_m1 = required_steps_for_profile("full", resync=False, mode=1)
    one_st = required_steps_for_profile("one_state", resync=False, mode=0)
    assert ("PLACE_RESIDENTIAL_HOST", "HOST") in full_m0
    assert ("BORDER_STOP_ADD_DELETE_HOST", "HOST") in full_m1
    assert ("ROAD_JOIN_HUB_CONSTR_BMOD_CLIENT", "CLIENT") in full_m1
    assert ("ROAD_JOIN_HUB_CONSTR_BMOD_CLIENT", "CLIENT") not in full_m0
    assert ("STATE_TRANSFER_W2E", "HOST") not in full_m0
    assert ("CARGO_SETTINGS_LINK_HOST", "HOST") in one_st
    assert ("BLDPICK_GUARD_AND_SOFTSYNC_STEADY", "HOST") in full_m0
    assert ("BLDPICK_GUARD_AND_SOFTSYNC_STEADY", "CLIENT") in full_m0


def _self_test_delta_perf_and_shutdown() -> None:
    st = SmokeState()
    host_cold = (
        "[SAVE_DELTA] host: used=0 raw=197000000 archive=52000000 reused=0 files=60 "
        "(skipped=0 patched=0 full=60) aborts80=0 blkStream=0 packMs=3200 reason=cold_join\n"
    )
    cli_cold = (
        "[SAVE_DELTA] client: used=0 verified=1 raw=197000000 archive=52000000 reused=0 files=60 "
        "(skipped=0 patched=0 full=60) applyMs=900 err=none failFile=[]\n"
    )
    host_warm = (
        "[SAVE_DELTA] host: used=1 raw=197000000 archive=4500000 reused=190000000 files=60 "
        "(skipped=55 patched=3 full=2) aborts80=0 blkStream=7000000 packMs=410 reason=delta\n"
    )
    cli_warm = (
        "[SAVE_DELTA] client: used=1 verified=1 raw=197000000 archive=4500000 reused=190000000 files=60 "
        "(skipped=55 patched=3 full=2) applyMs=320 err=none failFile=[]\n"
    )
    assert process_log_chunk(st, "HOST_DIAG", "HOST", host_cold + host_warm + host_warm, True) is None
    assert process_log_chunk(st, "CLI_DIAG", "CLIENT", cli_cold + cli_warm + cli_warm, True) is None
    fails, summary = evaluate_delta_gate(st, expected_warm_count=2, cold_first_join=True)
    assert not fails, f"Expected cold+2x warm PASS, got {fails}"
    assert summary.startswith("cold=52000000B(used=0,v=1) warm=2/2[#1:") and "Status=PASS" in summary

    # Paired [PLUGIN ] STATUS: + [UI     ] mirror lines (SaveStatus double-log) must count as ONE event
    st_ui = SmokeState()
    ui_pair_host = (
        "[2026-12-03 18:35:27.269] [TID:23276] [PLUGIN ] republicmp  [SAVE_DELTA] manifest_recv role=HOST bytes=0 files=0 blocks=0 blockSize=65536 parseOk=1 err=none ms=16\n"
        "[2026-12-03 18:35:27.269] [TID:23276] [UI     ] [SAVE_DELTA] manifest_recv role=HOST bytes=0 files=0 blocks=0 blockSize=65536 parseOk=1 err=none ms=16\n"
        "[2026-12-03 18:35:31.507] [TID:23276] [PLUGIN ] republicmp  STATUS: [SAVE_DELTA] host: used=0 raw=197055121 archive=52869903 reused=0 files=60 (skipped=0 patched=0 full=60) aborts80=0 blkStream=0 packMs=3890 reason=cold_join\n"
        "[2026-12-03 18:35:31.507] [TID:23276] [UI     ] [SAVE_DELTA] host: used=0 raw=197055121 archive=52869903 reused=0 files=60 (skipped=0 patched=0 full=60) aborts80=0 blkStream=0 packMs=3890 reason=cold_join\n"
        "[UI     ] [SAVE_DELTA] host: used=0 raw=197055121 archive=52869903 reused=0 files=60 (skipped=0 patched=0 full=60) aborts80=0 blkStream=0 packMs=3890 reason=cold_join\n"
        "[2026-12-03 18:35:32.087] [TID:23276] [PLUGIN ] republicmp  [NET_BULK] dir=SEND transport=TCP bytes=52869903 ms=574 mbps=87.80 window=4194304 peakInFlight=1441792 winWaits=0(0ms) acks=202 chunks=807 ok=1 err=none\n"
        "[2026-12-03 18:35:32.087] [TID:23276] [UI     ] [NET_BULK] dir=SEND transport=TCP bytes=52869903 ms=574 mbps=87.80 window=4194304 peakInFlight=1441792 winWaits=0(0ms) acks=202 chunks=807 ok=1 err=none\n"
        "[2026-12-03 18:35:32.087] [TID:23276] [PLUGIN ] republicmp  STATUS: [SAVE_SYNC] transfer_done role=HOST rejoin=0 delta=0 transport=TCP bytes=52869903 ms=577 mbps=87.28 ok=1\n"
        "[2026-12-03 18:35:32.097] [TID:23276] [UI     ] [SAVE_SYNC] transfer_done role=HOST rejoin=0 delta=0 transport=TCP bytes=52869903 ms=577 mbps=87.28 ok=1\n"
        "[2026-12-03 18:35:55.000] [TID:13952] [SMOKE  ] [SMOKE_ACT] step=UI_DETAIL_TEST role=HOST status=VERIFIED gen=0 tick=55 detail=label_[UI]_ok\n"
    )
    ui_pair_cli = (
        "[2026-12-03 18:35:32.787] [TID:13940] [PLUGIN ] republicmp  STATUS: [SAVE_DELTA] client: used=0 verified=1 raw=197055121 archive=52869903 reused=0 files=60 (skipped=0 patched=0 full=60) applyMs=688 err=none failFile=[]\n"
        "[2026-12-03 18:35:32.787] [TID:13940] [UI     ] [SAVE_DELTA] client: used=0 verified=1 raw=197055121 archive=52869903 reused=0 files=60 (skipped=0 patched=0 full=60) applyMs=688 err=none failFile=[]\n"
        "[UI     ] [SAVE_DELTA] client: used=0 verified=1 raw=197055121 archive=52869903 reused=0 files=60 (skipped=0 patched=0 full=60) applyMs=688 err=none failFile=[]\n"
    )
    ui_buf = io.StringIO()
    with contextlib.redirect_stdout(ui_buf):
        assert process_log_chunk(st_ui, "HOST_DIAG", "HOST", ui_pair_host, True) is None
        assert process_log_chunk(st_ui, "CLI_DIAG", "CLIENT", ui_pair_cli, True) is None
    assert len(st_ui.host_delta_events) == 1, f"Expected 1 host delta event, got {len(st_ui.host_delta_events)}"
    assert len(st_ui.client_delta_events) == 1, f"Expected 1 client delta event, got {len(st_ui.client_delta_events)}"
    assert st_ui.act_states.get(("UI_DETAIL_TEST", "HOST")) == "VERIFIED"
    ui_out = ui_buf.getvalue()
    assert ui_out.count("[NET_BULK] [HOST]") == 1
    assert ui_out.count("manifest_recv") == 1
    fails_ui, sum_ui = evaluate_delta_gate(st_ui, expected_warm_count=0, cold_first_join=True)
    assert not fails_ui, f"Expected paired STATUS+UI cold join PASS, got {fails_ui}"
    assert "warm=0/0[]" in sum_ui and "Status=PASS" in sum_ui

    # Cold + 1x warm reconnect (lifecycle)
    st_reconn = SmokeState()
    assert process_log_chunk(st_reconn, "HOST_DIAG", "HOST", host_cold + host_warm, True) is None
    assert process_log_chunk(st_reconn, "CLI_DIAG", "CLIENT", cli_cold + cli_warm, True) is None
    fails_r, _ = evaluate_delta_gate(st_reconn, expected_warm_count=1, cold_first_join=True)
    assert not fails_r

    # False-positive DEFLATE rejection (archive/raw=25% < 35%, but reused/raw=10% < 35% and vsCold >= 65%)
    st_deflate = SmokeState()
    bad_h_warm = "[SAVE_DELTA] host: used=1 raw=200000000 archive=49000000 reused=20000000 files=60 (skipped=25 patched=5 full=30)\n"
    bad_c_warm = "[SAVE_DELTA] client: used=1 verified=1 raw=200000000 archive=49000000 reused=20000000 files=60 (skipped=25 patched=5 full=30)\n"
    assert process_log_chunk(st_deflate, "HOST_DIAG", "HOST", host_cold + bad_h_warm, True) is None
    assert process_log_chunk(st_deflate, "CLI_DIAG", "CLIENT", cli_cold + bad_c_warm, True) is None
    fails_d, _ = evaluate_delta_gate(st_deflate, expected_warm_count=1, cold_first_join=True)
    assert any("reuse=" in f for f in fails_d) and any("vsCold=" in f for f in fails_d)

    # Reuse floor boundary: 30.0% (< 35.0%) must FAIL, 41.9% (>= 35.0%) must PASS
    st_r30 = SmokeState()
    r30_h = "[SAVE_DELTA] host: used=1 raw=200000000 archive=25000000 reused=60000000 files=60 (skipped=25 patched=8 full=27)\n"
    r30_c = "[SAVE_DELTA] client: used=1 verified=1 raw=200000000 archive=25000000 reused=60000000 files=60 (skipped=25 patched=8 full=27)\n"
    assert process_log_chunk(st_r30, "HOST_DIAG", "HOST", host_cold + r30_h, True) is None
    assert process_log_chunk(st_r30, "CLI_DIAG", "CLIENT", cli_cold + r30_c, True) is None
    fails_r30, _ = evaluate_delta_gate(st_r30, expected_warm_count=1, cold_first_join=True)
    assert any("reuse=30.0% < 35.0%" in f for f in fails_r30), f"Expected 30% reuse FAIL, got {fails_r30}"

    st_r419 = SmokeState()
    r419_h = "[SAVE_DELTA] host: used=1 raw=197396657 archive=29370000 reused=82791215 files=60 (skipped=30 patched=8 full=22)\n"
    r419_c = "[SAVE_DELTA] client: used=1 verified=1 raw=197396657 archive=29370000 reused=82791215 files=60 (skipped=30 patched=8 full=22)\n"
    assert process_log_chunk(st_r419, "HOST_DIAG", "HOST", host_cold + r419_h, True) is None
    assert process_log_chunk(st_r419, "CLI_DIAG", "CLIENT", cli_cold + r419_c, True) is None
    fails_r419, _ = evaluate_delta_gate(st_r419, expected_warm_count=1, cold_first_join=True)
    assert not fails_r419, f"Expected 41.9% reuse PASS, got {fails_r419}"

    # Chaos profile relaxation (min_reuse=15.0%, max_vs_cold=80.0%) vs strict non-chaos rejection
    st_chaos_ok = SmokeState()
    chaos_cold_h = "[SAVE_DELTA] host: used=0 raw=244372841 archive=65161010 reused=0 files=60 (skipped=0 patched=0 full=60)\n"
    chaos_cold_c = "[SAVE_DELTA] client: used=0 verified=1 raw=244372841 archive=65161010 reused=0 files=60 (skipped=0 patched=0 full=60)\n"
    chaos_warm_h = "[SAVE_DELTA] host: used=1 raw=244372841 archive=45171246 reused=54757660 files=60 (skipped=25 patched=10 full=25)\n"
    chaos_warm_c = "[SAVE_DELTA] client: used=1 verified=1 raw=244372841 archive=45171246 reused=54757660 files=60 (skipped=25 patched=10 full=25)\n"
    assert process_log_chunk(st_chaos_ok, "HOST_DIAG", "HOST", chaos_cold_h + chaos_warm_h, True) is None
    assert process_log_chunk(st_chaos_ok, "CLI_DIAG", "CLIENT", chaos_cold_c + chaos_warm_c, True) is None
    fails_strict_ch, _ = evaluate_delta_gate(st_chaos_ok, expected_warm_count=1, cold_first_join=True, is_chaos=False)
    assert any("reuse=22.4% < 35.0%" in f for f in fails_strict_ch) and any("vsCold=69.3% >= 65.0%" in f for f in fails_strict_ch)
    fails_chaos_ok, _ = evaluate_delta_gate(st_chaos_ok, expected_warm_count=1, cold_first_join=True, is_chaos=True)
    assert not fails_chaos_ok, f"Expected chaos delta PASS at 22.4% reuse / 69.3% vsCold, got {fails_chaos_ok}"

    st_chaos_bad = SmokeState()
    bad_ch_h = "[SAVE_DELTA] host: used=1 raw=244372841 archive=52500000 reused=34000000 files=60 (skipped=25 patched=10 full=25)\n"
    bad_ch_c = "[SAVE_DELTA] client: used=1 verified=1 raw=244372841 archive=52500000 reused=34000000 files=60 (skipped=25 patched=10 full=25)\n"
    assert process_log_chunk(st_chaos_bad, "HOST_DIAG", "HOST", chaos_cold_h + bad_ch_h, True) is None
    assert process_log_chunk(st_chaos_bad, "CLI_DIAG", "CLIENT", chaos_cold_c + bad_ch_c, True) is None
    fails_chaos_bad, _ = evaluate_delta_gate(st_chaos_bad, expected_warm_count=1, cold_first_join=True, is_chaos=True)
    assert any("reuse=13.9% < 15.0%" in f for f in fails_chaos_bad) and any("vsCold=80.6% >= 80.0%" in f for f in fails_chaos_bad)

    # Full-profile gen-0 -> gen-1 warm #1 relaxation (25% / 72%) while keeping warm #2+ strict (35% / 65%)
    fg0_cold_h = "[SAVE_DELTA] host: used=0 raw=197055122 archive=56433860 reused=0 files=60 (skipped=0 patched=0 full=60)\n"
    fg0_cold_c = "[SAVE_DELTA] client: used=0 verified=1 raw=197055122 archive=56433860 reused=0 files=60 (skipped=0 patched=0 full=60)\n"
    fg0_w1_h = "[SAVE_DELTA] host: used=1 raw=197464772 archive=36784216 reused=61255832 files=60 (skipped=31 patched=6 full=23)\n"
    fg0_w1_c = "[SAVE_DELTA] client: used=1 verified=1 raw=197464772 archive=36784216 reused=61255832 files=60 (skipped=31 patched=6 full=23)\n"
    fg0_w2_h = "[SAVE_DELTA] host: used=1 raw=197289658 archive=13532714 reused=109745085 files=60 (skipped=39 patched=6 full=15)\n"
    fg0_w2_c = "[SAVE_DELTA] client: used=1 verified=1 raw=197289658 archive=13532714 reused=109745085 files=60 (skipped=39 patched=6 full=15)\n"

    st_full_ok = SmokeState()
    assert process_log_chunk(st_full_ok, "HOST_DIAG", "HOST", fg0_cold_h + fg0_w1_h + fg0_w2_h, True) is None
    assert process_log_chunk(st_full_ok, "CLI_DIAG", "CLIENT", fg0_cold_c + fg0_w1_c + fg0_w2_c, True) is None
    fails_full_ok, _ = evaluate_delta_gate(
        st_full_ok, expected_warm_count=2, cold_first_join=True, is_full_gen0=True
    )
    assert not fails_full_ok, f"Expected full gen0 warm #1(31%/65.2%) + warm #2(55.6%/24%) PASS, got {fails_full_ok}"

    st_full_w2_bad = SmokeState()
    assert process_log_chunk(st_full_w2_bad, "HOST_DIAG", "HOST", fg0_cold_h + fg0_w1_h + fg0_w1_h, True) is None
    assert process_log_chunk(st_full_w2_bad, "CLI_DIAG", "CLIENT", fg0_cold_c + fg0_w1_c + fg0_w1_c, True) is None
    fails_w2_bad, _ = evaluate_delta_gate(
        st_full_w2_bad, expected_warm_count=2, cold_first_join=True, is_full_gen0=True
    )
    assert any("HOST warm #2 reuse=31.0% < 35.0%" in f for f in fails_w2_bad)
    assert any("HOST warm #2 vsCold=65.2% >= 65.0%" in f for f in fails_w2_bad)
    assert any("CLIENT warm #2 reuse=31.0% < 35.0%" in f for f in fails_w2_bad)

    st_full_w1_bad = SmokeState()
    fg0_w1_low_h = "[SAVE_DELTA] host: used=1 raw=197464772 archive=41200000 reused=47390000 files=60 (skipped=31 patched=6 full=23)\n"
    fg0_w1_low_c = "[SAVE_DELTA] client: used=1 verified=1 raw=197464772 archive=41200000 reused=47390000 files=60 (skipped=31 patched=6 full=23)\n"
    assert process_log_chunk(st_full_w1_bad, "HOST_DIAG", "HOST", fg0_cold_h + fg0_w1_low_h, True) is None
    assert process_log_chunk(st_full_w1_bad, "CLI_DIAG", "CLIENT", fg0_cold_c + fg0_w1_low_c, True) is None
    fails_w1_bad, _ = evaluate_delta_gate(
        st_full_w1_bad, expected_warm_count=1, cold_first_join=True, is_full_gen0=True
    )
    assert any("HOST warm #1 reuse=24.0% < 25.0%" in f for f in fails_w1_bad)
    assert any("HOST warm #1 vsCold=73.0% >= 72.0%" in f for f in fails_w1_bad)
    assert any("CLIENT warm #1 reuse=24.0% < 25.0%" in f for f in fails_w1_bad)

    os_cold_h = "[SAVE_DELTA] host: used=0 raw=289294279 archive=80944258 reused=0 files=57 (skipped=0 patched=0 full=57)\n"
    os_cold_c = "[SAVE_DELTA] client: used=0 verified=1 raw=289294279 archive=80944258 reused=0 files=57 (skipped=0 patched=0 full=57)\n"
    os_w1_h = "[SAVE_DELTA] host: used=1 raw=289291041 archive=58832756 reused=67801564 files=57 (skipped=30 patched=7 full=20)\n"
    os_w1_c = "[SAVE_DELTA] client: used=1 verified=1 raw=289291041 archive=58832756 reused=67801564 files=57 (skipped=30 patched=7 full=20)\n"
    os_w2_h = "[SAVE_DELTA] host: used=1 raw=289291041 archive=40000000 reused=115716416 files=57 (skipped=38 patched=6 full=13)\n"
    os_w2_c = "[SAVE_DELTA] client: used=1 verified=1 raw=289291041 archive=40000000 reused=115716416 files=57 (skipped=38 patched=6 full=13)\n"

    st_os_ok = SmokeState()
    assert process_log_chunk(st_os_ok, "HOST_DIAG", "HOST", os_cold_h + os_w1_h + os_w2_h, True) is None
    assert process_log_chunk(st_os_ok, "CLI_DIAG", "CLIENT", os_cold_c + os_w1_c + os_w2_c, True) is None
    fails_os_ok, _ = evaluate_delta_gate(
        st_os_ok, expected_warm_count=2, cold_first_join=True, is_one_state_gen0=True
    )
    assert not fails_os_ok, f"Expected one_state warm #1(23.4%/72.7%) + warm #2(40%/49.4%) PASS, got {fails_os_ok}"

    st_os_w1_bad = SmokeState()
    os_w1_bad_h = "[SAVE_DELTA] host: used=1 raw=289291041 archive=63200000 reused=55000000 files=57 (skipped=30 patched=7 full=20)\n"
    os_w1_bad_c = "[SAVE_DELTA] client: used=1 verified=1 raw=289291041 archive=63200000 reused=55000000 files=57 (skipped=30 patched=7 full=20)\n"
    assert process_log_chunk(st_os_w1_bad, "HOST_DIAG", "HOST", os_cold_h + os_w1_bad_h, True) is None
    assert process_log_chunk(st_os_w1_bad, "CLI_DIAG", "CLIENT", os_cold_c + os_w1_bad_c, True) is None
    fails_os_w1_bad, _ = evaluate_delta_gate(
        st_os_w1_bad, expected_warm_count=1, cold_first_join=True, is_one_state_gen0=True
    )
    assert any("HOST warm #1 reuse=19.0% < 20.0%" in f for f in fails_os_w1_bad)
    assert any("HOST warm #1 vsCold=78.1% >= 78.0%" in f for f in fails_os_w1_bad)
    assert any("CLIENT warm #1 reuse=19.0% < 20.0%" in f for f in fails_os_w1_bad)

    st_os_w2_bad = SmokeState()
    assert process_log_chunk(st_os_w2_bad, "HOST_DIAG", "HOST", os_cold_h + os_w1_h + os_w1_h, True) is None
    assert process_log_chunk(st_os_w2_bad, "CLI_DIAG", "CLIENT", os_cold_c + os_w1_c + os_w1_c, True) is None
    fails_os_w2_bad, _ = evaluate_delta_gate(
        st_os_w2_bad, expected_warm_count=2, cold_first_join=True, is_one_state_gen0=True
    )
    assert any("HOST warm #2 reuse=23.4% < 35.0%" in f for f in fails_os_w2_bad)
    assert any("HOST warm #2 vsCold=72.7% >= 65.0%" in f for f in fails_os_w2_bad)
    assert any("CLIENT warm #2 reuse=23.4% < 35.0%" in f for f in fails_os_w2_bad)

    # Host != Client warm field mismatch
    st_mm = SmokeState()
    mm_cli_warm = cli_warm.replace("patched=3", "patched=2")
    assert process_log_chunk(st_mm, "HOST_DIAG", "HOST", host_cold + host_warm, True) is None
    assert process_log_chunk(st_mm, "CLI_DIAG", "CLIENT", cli_cold + mm_cli_warm, True) is None
    fails_mm, _ = evaluate_delta_gate(st_mm, expected_warm_count=1, cold_first_join=True)
    assert any("patched(HOST=3 vs CLI=2)" in f for f in fails_mm)

    # Unexpected warm hit when cold_first_join=True
    st_unexp_warm = SmokeState()
    assert process_log_chunk(st_unexp_warm, "HOST_DIAG", "HOST", host_warm, True) is None
    assert process_log_chunk(st_unexp_warm, "CLI_DIAG", "CLIENT", cli_warm, True) is None
    fails_uw, _ = evaluate_delta_gate(st_unexp_warm, expected_warm_count=0, cold_first_join=True)
    assert any("expected cold used=0" in f for f in fails_uw)

    # [NET_BULK_GATE] checks (UI mirror dedup, valid TCP/SteamP2P xfer, ACK-storm block, window check, ok=0 check)
    st_bulk_ok = SmokeState()
    b_host = (
        "[2026-12-05 03:00:00.100] [TID:1234] [PLUGIN ] republicmp  [NET_BULK] dir=SEND transport=TCP bytes=44827571 ms=420 mbps=106.73 window=8388608 peakInFlight=8388608 winWaits=6(20ms) acks=90 chunks=180 ok=1 err=none\n"
        "[2026-12-05 03:00:00.100] [TID:1234] [UI     ] [NET_BULK] dir=SEND transport=TCP bytes=44827571 ms=420 mbps=106.73 window=8388608 peakInFlight=8388608 winWaits=6(20ms) acks=90 chunks=180 ok=1 err=none\n"
    )
    b_cli = (
        "[2026-12-05 03:00:00.105] [TID:5678] [PLUGIN ] republicmp  [NET_BULK] dir=RECV transport=TCP bytes=44827571 ms=425 mbps=105.48 window=8388608 peakInFlight=0 winWaits=0(0ms) acks=88 chunks=685 ok=1 err=none\n"
        "[2026-12-05 03:00:00.105] [TID:5678] [UI     ] [NET_BULK] dir=RECV transport=TCP bytes=44827571 ms=425 mbps=105.48 window=8388608 peakInFlight=0 winWaits=0(0ms) acks=88 chunks=685 ok=1 err=none\n"
    )
    assert process_log_chunk(st_bulk_ok, "HOST_DIAG", "HOST", b_host, True) is None
    assert process_log_chunk(st_bulk_ok, "CLI_DIAG", "CLIENT", b_cli, True) is None
    assert len(st_bulk_ok.host_bulk_events) == 1 and len(st_bulk_ok.client_bulk_events) == 1
    fails_bo, sum_bo = evaluate_net_bulk_gate(st_bulk_ok, expected_transfers=1)
    assert not fails_bo and "Status=PASS" in sum_bo, f"Expected [NET_BULK_GATE] PASS, got {fails_bo}"

    st_storm = SmokeState()
    assert process_log_chunk(
        st_storm, "HOST_DIAG", "HOST",
        "[NET_BULK] dir=SEND transport=SteamP2P bytes=44827571 ms=359295 mbps=0.12 window=1048576 peakInFlight=1048576 winWaits=621(327501ms) acks=684 chunks=2740 ok=1 err=none\n",
        True,
    ) is None
    assert process_log_chunk(
        st_storm, "CLI_DIAG", "CLIENT",
        "[NET_BULK] dir=RECV transport=SteamP2P bytes=44827571 ms=359268 mbps=0.12 window=1048576 peakInFlight=0 winWaits=0(0ms) acks=684 chunks=685 ok=1 err=none\n",
        True,
    ) is None
    fails_st, _ = evaluate_net_bulk_gate(st_storm, expected_transfers=1)
    assert any("ACK storm" in f for f in fails_st), f"Expected ACK storm FAIL, got {fails_st}"

    st_bad_win = SmokeState()
    assert process_log_chunk(
        st_bad_win, "HOST_DIAG", "HOST",
        "[NET_BULK] dir=SEND transport=TCP bytes=4000000 ms=100 mbps=40.00 window=1048576 peakInFlight=1048576 winWaits=1(0ms) acks=16 chunks=16 ok=1 err=none\n",
        True,
    ) is None
    assert process_log_chunk(
        st_bad_win, "CLI_DIAG", "CLIENT",
        "[NET_BULK] dir=RECV transport=TCP bytes=4000000 ms=100 mbps=40.00 window=8388608 peakInFlight=0 winWaits=0(0ms) acks=8 chunks=64 ok=1 err=none\n",
        True,
    ) is None
    fails_bw, _ = evaluate_net_bulk_gate(st_bad_win, expected_transfers=1)
    assert any("TCP window=1048576 != 8388608" in f for f in fails_bw), f"Expected bad window FAIL, got {fails_bw}"

    st_multi_win = SmokeState(expected_clients=2)
    for role in client_roles_for_count(2):
        st_multi_win.host_bulk_events.append(
            {"transport": "TCP", "bytes": 56427991, "ms": 6000, "mbps": 70.0, "window": 4194304, "acks": 26, "chunks": 862, "ok": 1, "err": "none"}
        )
        ev = {"transport": "TCP", "bytes": 56427991, "ms": 6000, "mbps": 70.0, "window": 4194304, "acks": 26, "chunks": 862, "ok": 1, "err": "none"}
        st_multi_win.per_client_bulk_events[role] = [ev]
        if role == "CLI1":
            st_multi_win.client_bulk_events.append(ev)
    fails_mw, sum_mw = evaluate_net_bulk_gate(st_multi_win, expected_transfers=1)
    assert not fails_mw and "Status=PASS" in sum_mw, f"Expected multi-client scaled TCP window PASS, got {fails_mw}"
    st_multi_win.host_bulk_events[0]["window"] = 1048576
    fails_mw_bad, _ = evaluate_net_bulk_gate(st_multi_win, expected_transfers=1)
    assert any("TCP window=1048576 not in" in f for f in fails_mw_bad), f"Expected bad multi-client window FAIL, got {fails_mw_bad}"

    st_ok0 = SmokeState()
    st_ok0.host_bulk_events.append({"transport": "SteamP2P", "bytes": 1000, "ms": 10, "mbps": 0.1, "window": 8388608, "acks": 0, "chunks": 1, "ok": 0, "err": "io_err"})
    st_ok0.client_bulk_events.append({"transport": "SteamP2P", "bytes": 1000, "ms": 10, "mbps": 0.1, "window": 8388608, "acks": 0, "chunks": 1, "ok": 1, "err": "none"})
    fails_o0, _ = evaluate_net_bulk_gate(st_ok0, expected_transfers=1)
    assert any("ok=0, err=io_err" in f for f in fails_o0), f"Expected ok=0 FAIL, got {fails_o0}"

    # Perf gates: min sample rejection + latency step attribution
    st_perf = SmokeState()
    pf_empty, _ = evaluate_perf_gates(st_perf, in_game_s=35.0)
    assert any("vq_samples=0" in f for f in pf_empty) and any("held_samples=0 < 4" in f for f in pf_empty)
    st_perf.host_perf.vq_samples = 5
    st_perf.client_perf.vq_samples = 5
    for rp in (st_perf.host_perf, st_perf.client_perf):
        rp.held_samples = 5
        rp.first_beats = 100
        rp.last_beats = 1100
        rp.first_drawn = 100
        rp.last_drawn = 1050
    st_perf.client_action_latencies = [("BUY_VEHICLE_CLIENT", 120), ("CARGO_SETTINGS_STOP_CLIENT", 1450)]
    pf_lat, pf_sum = evaluate_perf_gates(st_perf, in_game_s=35.0)
    assert any("1450ms@CARGO_SETTINGS_STOP_CLIENT" in f for f in pf_lat)
    assert "max=1450ms@CARGO_SETTINGS_STOP_CLIENT" in pf_sum

    # HeldFrame resync reset: monotonic Beats with resetting Drawn (2303->4340->0->511->0->1481 => d_drawn=4029)
    st_hf = SmokeState()
    st_hf.host_in_game = True
    st_hf.client_in_game = True
    hf_samples = [
        (2449, 2303),
        (5357, 4340),
        (5372, 0),
        (6039, 511),
        (6060, 0),
        (8066, 1481),
    ]
    hf_chunk = "".join(
        f"HeldFrame: Beats={b} | TickDebt=0.00 | SubTickAlpha=0.500 | Drawn={d} | Fallbacks=0 | RestoreRefusals=0\n"
        for b, d in hf_samples
    )
    assert process_log_chunk(st_hf, "HOST_DIAG", "HOST", hf_chunk, True) is None
    assert process_log_chunk(st_hf, "CLI_DIAG", "CLIENT", hf_chunk, True) is None
    hf_fps, hf_drawn = _role_held_deltas(st_hf.host_perf)
    assert hf_drawn == 4029, f"Expected d_drawn=4029 across resync resets, got {hf_drawn}"
    assert hf_fps > 35.0
    st_hf.host_perf.vq_samples = 5
    st_hf.client_perf.vq_samples = 5
    pf_hf, _ = evaluate_perf_gates(st_hf, in_game_s=35.0)
    assert not pf_hf, f"Expected HeldFrame reset perf PASS, got {pf_hf}"

    # SoftSync ImmSweeps steady-state regression gate (> 40 fails, <= 40 passes)
    assert process_log_chunk(
        st_hf, "HOST_DIAG", "HOST",
        "SoftSync: Sent=10 | Applied=10 | ImmSweeps=2 | VehSynced=10 | Blended=0 | Snapped=0 | CargoFixed=0 | BldStorageFixed=0 | MaxDrift=0.10m (AllTime=0.10m)\n"
        "SoftSync: Sent=80 | Applied=80 | ImmSweeps=65 | VehSynced=80 | Blended=0 | Snapped=0 | CargoFixed=0 | BldStorageFixed=0 | MaxDrift=0.10m (AllTime=0.10m)\n",
        True,
    ) is None
    pf_imm, _ = evaluate_perf_gates(st_hf, in_game_s=35.0)
    assert any("dImmSweeps=63 > 40" in f for f in pf_imm), f"Expected ImmSweeps regression FAIL, got {pf_imm}"

    st_imm_short = SmokeState()
    st_imm_short.host_in_game = True
    st_imm_short.client_in_game = True
    st_imm_short.start_tick = 100
    st_imm_short.max_host_tick = 700
    assert process_log_chunk(
        st_imm_short, "HOST_DIAG", "HOST",
        "SoftSync: Sent=10 | Applied=10 | ImmSweeps=1 | VehSynced=10 | Blended=0 | Snapped=0 | CargoFixed=0 | BldStorageFixed=0 | MaxDrift=0.10m (AllTime=0.10m)\n"
        "SoftSync: Sent=20 | Applied=20 | ImmSweeps=10 | VehSynced=20 | Blended=0 | Snapped=0 | CargoFixed=0 | BldStorageFixed=0 | MaxDrift=0.10m (AllTime=0.10m)\n",
        True,
    ) is None
    pf_imm_short, _ = evaluate_perf_gates(st_imm_short, in_game_s=35.0)
    assert any("dImmSweeps=9 > 6" in f for f in pf_imm_short), f"Expected scaled short-run ImmSweeps FAIL, got {pf_imm_short}"

    # Shutdown evaluation
    assert evaluate_shutdown_result({"CLIENT": (0, False), "HOST": (0, False)}, [], {"HOST_DIAG": "clean\n"}) is None
    err_rc = evaluate_shutdown_result({"CLIENT": (0xC0000005, False), "HOST": (0, False)}, [], {})
    assert err_rc is not None and "0xC0000005" in err_rc
    err_hang = evaluate_shutdown_result({"CLIENT": (0, False), "HOST": (None, True)}, [], {}, timeout_s=15.0)
    assert err_hang is not None and "hung > 15s" in err_hang and "TerminateProcess" in err_hang
    err_crash = evaluate_shutdown_result({"CLIENT": (0, False), "HOST": (0, False)}, ["HOST"], {})
    assert err_crash is not None and "RepublicMP_LastCrash.log" in err_crash
    err_drain = evaluate_shutdown_result(
        {"CLIENT": (0, False), "HOST": (0, False)},
        [],
        {"CLI_DIAG": "[2026] [CRASH  ] shutdown fault\n"},
    )
    assert err_drain is not None and "CRASH_CATEGORY" in err_drain


def _self_test_v1818_gates() -> None:
    clean_host_diag = "\n".join([
        f"[2026-12-04] [INIT   ] {CONFLICT_CLEAN_MARKER}",
        "[MOD_SYNC] [HOST] Sending RPMPMOD4 manifest: 0 host mod(s) (saveMods=0, packMode=0), 0 plugin(s) []",
        "[MOD_SYNC] [HOST] Pre-save mod handshake complete: 0 active session mods enabled",
    ])
    good_cli_loader = "\n".join([
        'plugin   CONFLICT blocked "multiplayer.dll" (conflicting multiplayer plugin, ini_enabled=0) at C:\\c\\multiplayer.dll',
        'plugin   CONFLICT blocked "RepublicMP_dup.dll" (duplicate RepublicMP DLL, ini_enabled=0) at C:\\c\\RepublicMP_dup.dll',
        "plugin   1 loaded across 1 root(s) (2 conflict(s) blocked)",
    ])
    good_cli_diag = "\n".join([
        "[2026-12-04] [CONFLICT] Detected 2 conflicting DLL(s) (loaded=0, blocked=2, disk=0)",
        "[2026-12-04] [CONFLICT] Banner shown (count=2, critical=0)",
    ])

    # 1. test_conflict_probe_gate_pass
    assert evaluate_conflict_probe_gate(clean_host_diag, good_cli_diag, good_cli_loader) == []

    # 2. test_conflict_probe_gate_rejects_loaded_nonzero
    bad_loaded_diag = good_cli_diag.replace("loaded=0, blocked=2", "loaded=1, blocked=1")
    fails_loaded = evaluate_conflict_probe_gate(clean_host_diag, bad_loaded_diag, good_cli_loader)
    assert fails_loaded and any("loaded" in f for f in fails_loaded)

    # 3. test_conflict_probe_gate_rejects_missing_dup_block
    missing_dup_loader = "\n".join([
        'plugin   CONFLICT blocked "multiplayer.dll" (conflicting multiplayer plugin, ini_enabled=0) at C:\\c\\multiplayer.dll',
        "plugin   1 loaded (1 conflict(s) blocked)",
    ])
    fails_dup = evaluate_conflict_probe_gate(clean_host_diag, good_cli_diag, missing_dup_loader)
    assert fails_dup and any("dup" in f or "2_blocked" in f for f in fails_dup)

    # 4. test_conflict_probe_forbidden_keeps_crashes_active
    assert scan_forbidden_lines("[CONFLICT] Detected 2 conflicting DLL(s)\n", "CLIENT", allow_conflict=True) is None
    assert scan_forbidden_lines("[CONFLICT] Detected 1 conflicting DLL(s)\n", "HOST", allow_conflict=False) is not None
    assert scan_forbidden_lines("[VEH] EXCEPTION 0xC0000005\n", "CLIENT", allow_conflict=True) is not None
    assert scan_forbidden_lines("SEH fault 0xC0000005\n", "CLIENT", allow_conflict=True) is not None

    # 5. test_conflict_probe_staging_cleanup_finally
    with tempfile.TemporaryDirectory() as tmpd:
        pdir = Path(tmpd) / "plugins"
        raised = False
        try:
            with stage_conflict_probe_dlls(pdir):
                assert (pdir / "multiplayer.dll").is_file()
                assert (pdir / "RepublicMP_dup.dll").is_file()
                raise RuntimeError("simulated_inner_failure")
        except RuntimeError as exc:
            assert "simulated_inner_failure" in str(exc)
            raised = True
        assert raised
        assert not (pdir / "multiplayer.dll").exists()
        assert not (pdir / "RepublicMP_dup.dll").exists()

    # 6. test_v1818_markers_full_pass
    full_host_diag = "\n".join([
        "Exit process IAT hooks: crt_exit=1 crt__exit=1 ucrt_ExitProcess=1 exe_ExitProcess=0 steam_shutdown=1",
        "SIM_PATCHES: late hook 1, relays 1 (stepCalls=40 incl. 0x32C1DE, render world 0x4A8D15, building visibility), tool stubs 1 (187 calls incl. 0x33337A)",
        "SIM_PATCHES: 31 applied (vehicle visibility and placement, sign zones, follow camera, debug keys, farm speed gate 0x69BF35, cat6 LShift 0x1EC822)",
        "SIM_PATCHES: normalized building visibility (count=84, reset=12)",
        "[STATE_HASH] Transient utility filter active (utilSkipped=18, realStorage=124.50, blds=84)",
        "ROAD_SYNC: saved drag guard (dragActive=1, activeMgrs=1, rejectedMgrs=0, primary=PEDESTRIAN)",
        "ROAD_SYNC: drag guard restored (restoredMgrs=1, invalidated=0, endNodeRejected=0, dragActiveAfter=1)",
        "SOFT_SYNC: immediate sweep start (blds=84, vehs=45, batches=8, fast=0)",
        "SOFT_SYNC: tick 480 in-transit drift (bldSoft=0 conSoft=0 vehLogic=0 vehPos=1 citSoft=0 money=0)",
        "SIM_PATCHES: DetDisasters skipped on held frame (skips=1, timer=-0.001)",
        "[SMOKE_F1] driftFixes=+1 gridSnapAfterRoad=1 nearSnapAfterRoad=1 wireframe=1 origRestored=1",
        "[SMOKE_CO_MOVEIN] type=civ_dedina2a b00=65 restrict=0 progress=1.00 citizens=6 hasSoviet=1",
        "[SMOKE_CONSTR] passiveBorderClamp=1 b00After=270 blueprintCitizens=0 inviteSubmitted=1 relocateSubmitted=1",
        "[SMOKE_CANCEL_DEMOL] hookUi=1 dedup=1 eb1Masked=1 eb0Cap=1 timer=7.00 tickDelta=0 restored=1",
        "[SMOKE_ONEWAY] segType=1 dir=0->1->0 roads=14==14 autoSearch=1 demol=0",
        "[DEMOLISH] immediate boundary drain bld=0x12345678 timer=12.10 drained=1",
        "[DEMOLISH] cancel-demolish boundary drain bld=0x12345678 drained=1",
        "[SMOKE_HELDFRAME] vehId=12 cat=1 stops=1->0 drawn=+4 clearPark=+2 refusals=0 fallbacks=0",
        "[SMOKE_BLD_SCRUB] resCitBefore=8 unfinProg=0.25 bothGone=1 scrubbedTotal=3",
        "[SMOKE_DLC_PWR] baseType20=1 blockedType200=1 segs=2->3->2 netHashInv=1",
        "[SMOKE_CAT6_LSHIFT] role=HOST cat6Blds=4 patchApplied=1 lshift=0x80 ticks=675->685 restored=1",
        "[SMOKE_NET_RAIL_VEH] railSegs=4->5->4 upg=0->1 dtorScrubs=1 unregAll=0 invalidSkips=0 movVeh=1 ok=1",
        "[SMOKE_POST_LOAD] role=HOST worldLoading=0 loadScreen=0 inLoad=0 session=1 loadCompleted=1",
        "[SMOKE_SECOND_ROAD_PLACE] blds=84->85 roads=14->16->15->16 secRoad=4->6 mirrorDirty=1 mirror=1 ok=1",
        "[SMOKE_TERRAIN] role=HOST op=RAISE mode=0 x=-720.0 z=340.0 maxDelta=0.840 changed=13 center=18.200->19.040 hash=0x11111111->0x22222222",
        "[SMOKE_TERRAIN] role=HOST op=SMOOTH mode=4 x=-720.0 z=340.0 maxDelta=0.190 changed=9 center=19.040->18.850 hash=0x22222222->0x33333333",
        "[SMOKE_TERRAIN] role=HOST op=LEVEL mode=3 x=-720.0 z=340.0 maxDelta=0.520 changed=11 center=18.850->18.330 hash=0x33333333->0x44444444",
        "[SMOKE_TERRAIN] role=HOST op=LOWER mode=1 x=-720.0 z=340.0 maxDelta=0.760 changed=13 center=18.330->17.570 hash=0x44444444->0x55555555",
        "[SMOKE_TERRAIN] role=HOST op=PAUSED_RAISE mode=0 x=-800.0 z=340.0 maxDelta=0.810 changed=12 center=18.000->18.810 hash=0x66666666->0x77777777",
        "[SMOKE_TERRAIN_PARITY] tag=UNPAUSED role=HOST tick=420 hostHash=0x55555555 hostCenter=17.57 cliHash=0x99999999 cliCenter=21.40",
        "[SMOKE_TERRAIN_PARITY] tag=PAUSED role=HOST tick=940 hostHash=0x77777777 hostCenter=18.81 cliHash=0x99999999 cliCenter=21.40",
        "[SMOKE_ACH] role=HOST hook=1 hasCtrl=1 identSet=1 canUnlock=1 wipeRestored=1 spBlocked=1 hashInv=1 mask=0x1",
        "[SMOKE_TREE] role=HOST x=-620.0 z=240.0 before=0 afterPlant=5 afterClear=0 planted=+5 cleared=-5 totalAlive=1200->1205->1200 saplings=0->5->0",
        "[SMOKE_TREE_PARITY] tag=PLANTED role=HOST tick=256 hostTrees=5 cliTrees=4 totalAlive=1209 saplings=9",
        "[SMOKE_TREE_PARITY] tag=CLEARED role=HOST tick=300 hostTrees=0 cliTrees=0 totalAlive=1200 saplings=0",
        "[SMOKE_AUTOCONN] role=HOST type=pipe_pumping_station netCat=4 blds=84->85->86 segs=6->6->7 delta=+1 ok=1",
        "[SMOKE_CTRL_NO_AUTOCONN] role=HOST type=pipe_pumping_station pickModes=0x4 blds=85->86 dRoad=0 dPath=0 dPipe=0 dConv=0 dFc=0 ok=1",
    ])
    full_cli_diag = "\n".join([
        "Exit process IAT hooks: crt_exit=1 crt__exit=1 ucrt_ExitProcess=1 exe_ExitProcess=0 steam_shutdown=1",
        "SIM_PATCHES: late hook 1, relays 1 (stepCalls=40 incl. 0x32C1DE, render world 0x4A8D15, building visibility), tool stubs 1 (187 calls incl. 0x33337A)",
        "SIM_PATCHES: 31 applied (vehicle visibility and placement, sign zones, follow camera, debug keys, farm speed gate 0x69BF35, cat6 LShift 0x1EC822)",
        "SIM_PATCHES: normalized building visibility (count=84, reset=12)",
        "[STATE_HASH] Transient utility filter active (utilSkipped=18, realStorage=124.50, blds=84)",
        "SOFT_SYNC: active-path catch-up id=7 dist=72.0m -> step=30.0m (blended=1)",
        "[DEMOLISH] immediate boundary drain bld=0x87654321 timer=12.10 drained=1",
        "[DEMOLISH] cancel-demolish boundary drain bld=0x87654321 drained=1",
        "[SMOKE_SOFTSYNC_BLD_PROD] bldId=12 origProd=1.20 perturbed=3.70 healed=1.25 origUtil=0.40 healedUtil=0.42 timer=0.15 bldUpdated=+3",
        "[SMOKE_POST_LOAD] role=CLIENT worldLoading=0 loadScreen=0 inLoad=0 session=1 loadCompleted=1",
        "[SMOKE_TERRAIN] role=CLIENT op=RAISE mode=0 x=720.0 z=340.0 maxDelta=0.830 changed=13 center=22.000->22.830 hash=0xAAAAAAAA->0xBBBBBBBB",
        "[SMOKE_TERRAIN] role=CLIENT op=SMOOTH mode=4 x=720.0 z=340.0 maxDelta=0.180 changed=9 center=22.830->22.650 hash=0xBBBBBBBB->0xCCCCCCCC",
        "[SMOKE_TERRAIN] role=CLIENT op=LEVEL mode=3 x=720.0 z=340.0 maxDelta=0.490 changed=11 center=22.650->22.160 hash=0xCCCCCCCC->0xDDDDDDDD",
        "[SMOKE_TERRAIN] role=CLIENT op=LOWER mode=1 x=720.0 z=340.0 maxDelta=0.760 changed=13 center=22.160->21.400 hash=0xDDDDDDDD->0x99999999",
        "[SMOKE_TERRAIN_PARITY] tag=UNPAUSED role=CLIENT tick=420 hostHash=0x55555555 hostCenter=17.57 cliHash=0x99999999 cliCenter=21.40",
        "[SMOKE_TERRAIN_PARITY] tag=PAUSED role=CLIENT tick=940 hostHash=0x77777777 hostCenter=18.81 cliHash=0x99999999 cliCenter=21.40",
        "[SMOKE_ACH] role=CLIENT hook=1 hasCtrl=1 identSet=1 canUnlock=1 wipeRestored=1 spBlocked=1 hashInv=1 mask=0x1",
        "[SMOKE_TREE] role=CLIENT x=620.0 z=240.0 before=0 afterPlant=4 afterClear=0 planted=+4 cleared=-4 totalAlive=1205->1209->1200 saplings=5->9->0",
        "[SMOKE_TREE_PARITY] tag=PLANTED role=CLIENT tick=256 hostTrees=5 cliTrees=4 totalAlive=1209 saplings=9",
        "[SMOKE_TREE_PARITY] tag=CLEARED role=CLIENT tick=300 hostTrees=0 cliTrees=0 totalAlive=1200 saplings=0",
        "[SMOKE_AUTOCONN] role=CLIENT type=pipe_pumping_station netCat=4 blds=84->85->86 segs=6->6->7 delta=+1 ok=1",
        "[SMOKE_CTRL_NO_AUTOCONN] role=CLIENT type=pipe_pumping_station pickModes=0x4 blds=85->86 dRoad=0 dPath=0 dPipe=0 dConv=0 dFc=0 ok=1",
    ])
    common_tl_lines = [
        "republicmp  DETERMINISM: 14/14 imports redirected, sim step hook 1, load hook 1, load screen 1",
        "republicmp  C3D_GUARDS: WaveFile::ReadMMIO=1 RenderBMF_VertexBuffer=1 Sound3D=1 Sound2D=1 (C3DDLL64=00007FF800000000)",
        "republicmp  achievements hook: 1",
        "republicmp  [MOD_SYNC] workshop_filter total=4 kept=1 skippedSelf=1 skippedZero=0 skippedMissing=0 keptText=1 skippedDup=1",
        "republicmp  GAME CALL: invite_citizens skipped (not ready: progress=0.00 demol=0)",
        "republicmp  ROUTE: worker relocate (this PC): building under construction or demolishing",
        "republicmp  [DEMOLISH] idempotent_skip bld=0x12345678 at (10.00,20.00,30.00) category=14 (+0xEA8=1)",
        "republicmp  SAVE_LOAD: WaitForLoadToFinish verified load completed (waited=2100 ms, rearms=0)",
        "republicmp  [SAVE_LOAD] phase=completed totalMs=2100 rearms=0",
    ]
    full_host_tl = "\n".join(common_tl_lines + [
        "republicmp  [SAVE_SYNC] step7_socket_upgrade role=HOST ok=1 transport=TCP",
        "republicmp  [SOFT_SYNC] sweep_done blds=84 vehs=45 batches=8 perTick=1 ticks=8 bldUpdated=0 vehUpdated=0 hitCap=0 bldSent=12 vehSent=45",
    ])
    full_cli_tl = "\n".join(common_tl_lines + [
        "republicmp  ACHIEVEMENTS: restored local Steam $ProgressIdent for co-op session (cheats=0, settingsChanged=0)",
        "republicmp  [SAVE_SYNC] step7_ready_wait waitedMs=42 signaled=1 code=6",
        "republicmp  [SAVE_SYNC] step7_socket_upgrade role=CLIENT ok=1 transport=TCP",
    ])
    assert evaluate_v1818_markers("full", False, full_host_diag, full_cli_diag, client_tl=full_cli_tl, host_tl=full_host_tl) == []

    # 6b. UI_MIRROR_LINE_RE filtering blocks spoofed [UI     ] markers (SIM_PATCHES: 31 applied, step7, phase=completed)
    spoof_host_diag = full_host_diag.replace(
        "SIM_PATCHES: 31 applied (vehicle visibility and placement, sign zones, follow camera, debug keys, farm speed gate 0x69BF35, cat6 LShift 0x1EC822)",
        "[2026-12-07 12:00:00.000] [TID:1] [UI     ] SIM_PATCHES: 31 applied (vehicle visibility and placement, sign zones, follow camera, debug keys, farm speed gate 0x69BF35, cat6 LShift 0x1EC822)",
    )
    fails_spoof = evaluate_v1818_markers("full", False, spoof_host_diag, full_cli_diag, client_tl=full_cli_tl, host_tl=full_host_tl)
    assert fails_spoof and any("sim_patches_31_applied" in f for f in fails_spoof)

    spoof_step7_host_tl = full_host_tl.replace(
        "republicmp  [SAVE_SYNC] step7_socket_upgrade role=HOST ok=1 transport=TCP",
        "[2026-12-07 12:00:00.000] [TID:1] [UI     ] [SAVE_SYNC] step7_socket_upgrade role=HOST ok=1 transport=TCP",
    )
    fails_step7_h = evaluate_v1818_markers("full", False, full_host_diag, full_cli_diag, client_tl=full_cli_tl, host_tl=spoof_step7_host_tl)
    assert fails_step7_h and any("save_sync_step7_socket_upgrade" in f for f in fails_step7_h)

    spoof_phase_cli_tl = full_cli_tl.replace(
        "republicmp  [SAVE_LOAD] phase=completed totalMs=2100 rearms=0",
        "[2026-12-07 12:00:00.000] [TID:1] [UI     ] [SAVE_LOAD] phase=completed totalMs=2100 rearms=0",
    )
    fails_phase_c = evaluate_v1818_markers("full", False, full_host_diag, full_cli_diag, client_tl=spoof_phase_cli_tl, host_tl=full_host_tl)
    assert fails_phase_c and any("save_load_phase_completed" in f for f in fails_phase_c)

    no_step7_cli_tl = full_cli_tl.replace("signaled=1", "signaled=0")
    fails_step7_c = evaluate_v1818_markers("full", False, full_host_diag, full_cli_diag, client_tl=no_step7_cli_tl, host_tl=full_host_tl)
    assert fails_step7_c and any("save_sync_step7_ready_wait" in f for f in fails_step7_c)

    no_upg_cli_tl = full_cli_tl.replace("step7_socket_upgrade role=CLIENT ok=1", "step7_socket_upgrade role=CLIENT ok=0")
    fails_upg_c = evaluate_v1818_markers("full", False, full_host_diag, full_cli_diag, client_tl=no_upg_cli_tl, host_tl=full_host_tl)
    assert fails_upg_c and any("CLIENT tesmioloader.log missing save_sync_step7_socket_upgrade" in f for f in fails_upg_c)

    # 6c. New v1.8.22 scenario diagnostic markers allow minimized drawn=+0 and reject missing/bad values
    min_hf_host_diag = full_host_diag.replace("drawn=+4", "drawn=+0")
    assert evaluate_v1818_markers("full", False, min_hf_host_diag, full_cli_diag, client_tl=full_cli_tl, host_tl=full_host_tl) == []
    for marker_sub, expected_key in (
        ("clearPark=+2", "clearPark=+0"),
        ("refusals=0", "refusals=1"),
        ("bothGone=1", "bothGone=0"),
        ("netHashInv=1", "netHashInv=0"),
        ("patchApplied=1", "patchApplied=0"),
    ):
        bad_diag = full_host_diag.replace(marker_sub, expected_key)
        fails_m = evaluate_v1818_markers("full", False, bad_diag, full_cli_diag, client_tl=full_cli_tl, host_tl=full_host_tl)
        assert fails_m, f"Expected failure when {marker_sub}->{expected_key}"

    # 7. test_v1818_markers_rejects_missing_catchup_or_sub50m
    sub50_cli = full_cli_diag.replace("dist=72.0m", "dist=32.0m")
    fails_sub50 = evaluate_v1818_markers("full", False, full_host_diag, sub50_cli, client_tl=full_cli_tl, host_tl=full_host_tl)
    assert fails_sub50 and any("soft_sync_active_path_catchup" in f for f in fails_sub50)
    no_catchup_cli = "\n".join(l for l in full_cli_diag.splitlines() if "active-path catch-up" not in l)
    fails_no_cu = evaluate_v1818_markers("full", False, full_host_diag, no_catchup_cli, client_tl=full_cli_tl, host_tl=full_host_tl)
    assert fails_no_cu and any("soft_sync_active_path_catchup" in f for f in fails_no_cu)
    road_reset_cli = no_catchup_cli + "\nrepublicmp  SOFT_SYNC: active-path road reset+snap id=2 dist=72.1m (snapped=1)\n"
    assert not evaluate_v1818_markers("full", False, full_host_diag, road_reset_cli, client_tl=full_cli_tl, host_tl=full_host_tl)
    sub50_road_reset_cli = no_catchup_cli + "\nrepublicmp  SOFT_SYNC: active-path road reset+snap id=2 dist=32.0m (snapped=1)\n"
    fails_sub50_rr = evaluate_v1818_markers("full", False, full_host_diag, sub50_road_reset_cli, client_tl=full_cli_tl, host_tl=full_host_tl)
    assert fails_sub50_rr and any("soft_sync_active_path_catchup" in f for f in fails_sub50_rr)

    # 8. test_v1818_markers_rejects_missing_vis_norm_or_disaster_skip
    no_vis_host = "\n".join(l for l in full_host_diag.splitlines() if "normalized building visibility" not in l)
    fails_vis = evaluate_v1818_markers("full", False, no_vis_host, full_cli_diag, client_tl=full_cli_tl, host_tl=full_host_tl)
    assert fails_vis and any("sim_patches_vis_norm" in f for f in fails_vis)
    no_dis_host = "\n".join(l for l in full_host_diag.splitlines() if "DetDisasters skipped" not in l)
    fails_dis = evaluate_v1818_markers("full", False, no_dis_host, full_cli_diag, client_tl=full_cli_tl, host_tl=full_host_tl)
    assert fails_dis and any("sim_patches_det_disasters_skip" in f for f in fails_dis)

    # 8b. test_v1818_markers_rejects_missing_render_world_f1_or_demolish_drain_or_wave2
    no_rw_host = full_host_diag.replace("render world 0x4A8D15, ", "")
    fails_rw = evaluate_v1818_markers("full", False, no_rw_host, full_cli_diag, client_tl=full_cli_tl, host_tl=full_host_tl)
    assert fails_rw and any("sim_patches_install_hooks" in f for f in fails_rw)
    bad_f1_host = full_host_diag.replace("driftFixes=+1", "driftFixes=+0")
    fails_f1 = evaluate_v1818_markers("full", False, bad_f1_host, full_cli_diag, client_tl=full_cli_tl, host_tl=full_host_tl)
    assert fails_f1 and any("smoke_f1_grid_snap_preserved" in f for f in fails_f1)
    bad_ow_host = full_host_diag.replace("demol=0", "demol=1")
    fails_ow = evaluate_v1818_markers("full", False, bad_ow_host, full_cli_diag, client_tl=full_cli_tl, host_tl=full_host_tl)
    assert fails_ow and any("smoke_oneway_twoway_verified" in f for f in fails_ow)
    no_sl_tl = "\n".join(l for l in full_cli_tl.splitlines() if "WaitForLoadToFinish" not in l)
    fails_sl = evaluate_v1818_markers("full", False, full_host_diag, full_cli_diag, client_tl=no_sl_tl, host_tl=full_host_tl)
    assert fails_sl and any("CLIENT tesmioloader.log missing save_load_verified_completed" in f for f in fails_sl)
    bad_drain_cli = full_cli_diag.replace("timer=12.10 drained=1", "timer=12.10 drained=0")
    fails_drain = evaluate_v1818_markers("full", False, full_host_diag, bad_drain_cli, client_tl=full_cli_tl, host_tl=full_host_tl)
    assert fails_drain and any("demolish_immediate_drain" in f for f in fails_drain)
    no_idem_cli_tl = full_cli_tl.replace("idempotent_skip", "other")
    fails_idem = evaluate_v1818_markers("full", False, full_host_diag, full_cli_diag, client_tl=no_idem_cli_tl, host_tl=full_host_tl)
    assert fails_idem and any("CLIENT tesmioloader.log missing demolish_idempotent_skip" in f for f in fails_idem)
    no_cancel_host = full_host_diag.replace("cancel-demolish boundary drain", "other")
    fails_cancel = evaluate_v1818_markers("full", False, no_cancel_host, full_cli_diag, client_tl=full_cli_tl, host_tl=full_host_tl)
    assert fails_cancel and any("demolish_cancel_drain" in f for f in fails_cancel)

    # 8c. Exit process IAT hooks gate rejects missing or failed crt_exit / crt__exit / ucrt_ExitProcess / steam_shutdown on HOST or CLIENT
    for bad_hook_sub in ("crt_exit=0", "crt__exit=0", "ucrt_ExitProcess=0", "steam_shutdown=0"):
        bad_h_exit = full_host_diag.replace(bad_hook_sub.replace("=0", "=1"), bad_hook_sub)
        fails_he = evaluate_v1818_markers("full", False, bad_h_exit, full_cli_diag, client_tl=full_cli_tl, host_tl=full_host_tl)
        assert fails_he and any("HOST Diagnostics.log missing exit_process_iat_hooks" in f for f in fails_he)
        bad_c_exit = full_cli_diag.replace(bad_hook_sub.replace("=0", "=1"), bad_hook_sub)
        fails_ce = evaluate_v1818_markers("one_state", False, full_host_diag, bad_c_exit, client_tl=full_cli_tl, host_tl=full_host_tl)
        assert fails_ce and any("CLIENT Diagnostics.log missing exit_process_iat_hooks" in f for f in fails_ce)
    no_exit_cli = "\n".join(l for l in full_cli_diag.splitlines() if "Exit process IAT hooks:" not in l)
    fails_ne = evaluate_v1818_markers("lifecycle", False, full_host_diag, no_exit_cli, client_tl=full_cli_tl, host_tl=full_host_tl)
    assert fails_ne and any("CLIENT Diagnostics.log missing exit_process_iat_hooks" in f for f in fails_ne)

    # 9. test_required_steps_include_v1818_pillars
    req_full = required_steps_for_profile("full", resync=False, mode=1)
    req_one = required_steps_for_profile("one_state", resync=False, mode=0)
    for step in (
        ("UTILITY_TRANSIENT_HASH_INVARIANCE", "CLIENT"),
        ("PED_CONCURRENT_DRAG_HOST", "HOST"),
        ("PED_CONCURRENT_DRAG_PLACE", "CLIENT"),
        ("SOFTSYNC_ACTIVE_PATH_CATCHUP", "CLIENT"),
        ("DISASTER_HELD_FRAME_GUARD", "HOST"),
        ("F1_WIREFRAME_GRID_SNAP_HOST", "HOST"),
        ("CO_RESIDENTIAL_AUTO_MOVEIN_COMPLETE", "HOST"),
        ("CO_RESIDENTIAL_GET_CITIZENS_B00", "HOST"),
        ("CONSTR_GUARDS_CLAMP_INVITE_RELOCATE", "HOST"),
        ("PAUSED_BLUEPRINT_DEMOLISH_DRAIN", "HOST"),
        ("PAUSED_CANCEL_DEMOLISH_AND_HOOK_DEDUP", "HOST"),
        ("ROAD_ONEWAY_TWOWAY_HOST", "HOST"),
        ("HELDFRAME_VEH_CARGO_STOP_HOST", "HOST"),
        ("ACTIVE_BLD_DEMOLISH_SCRUB_HOST", "HOST"),
        ("DLC_POWER_HIGH_AND_BLOCK_HOST", "HOST"),
        ("CAT6_LSHIFT_DETERMINISM_PROBE", "HOST"),
        ("NET_VEH_DEMOL_AND_RAIL_UPG_HOST", "HOST"),
        ("SOFTSYNC_BLD_PROD_CONVERGE_CLIENT", "CLIENT"),
        ("CO_SOURCE_REORDER_AND_OFFICE_DEMOLISH_SCRUB", "HOST"),
        ("LINE_ACCEPT_AND_VEH_COPY_REPLACE", "HOST"),
        ("OPEN_WINDOW_REMOTE_DEMOLISH_SAFETY", "CLIENT"),
        ("POST_LOAD_TRANSITION_PARITY", "HOST"),
        ("POST_LOAD_TRANSITION_PARITY", "CLIENT"),
    ):
        assert step in req_full, f"Missing {step} in full"
        assert step in req_one, f"Missing {step} in one_state"
    assert ("RAIL_SIGNAL_PLACE_AND_REMOVE", "HOST") in req_full
    assert ("FACTORY_DIR_AND_GROUP_PLAN_START", "HOST") in req_full
    assert ("RAIL_SIGNAL_PLACE_AND_REMOVE", "HOST") not in req_one
    assert ("FACTORY_DIR_AND_GROUP_PLAN_START", "HOST") not in req_one
    assert ("POST_LOAD_TRANSITION_PARITY", "HOST") in required_steps_for_profile("lifecycle", resync=False)
    assert ("POST_LOAD_TRANSITION_PARITY", "CLIENT") in required_steps_for_profile("lifecycle", resync=False)
    assert ("NET_SECOND_ROAD_BUILD_DEMOLISH", "HOST") in req_full
    assert ("MEASUREMENT_TOOL_ISOLATION", "HOST") in req_full
    assert ("MEASUREMENT_TOOL_ISOLATION", "HOST") not in req_one

    # 9b. Reject missing/invalid v1.8.23 markers (rail/veh, SoftSync bld/prod, load screen, workshop_filter)
    for bad_h, exp_err in (
        (full_host_diag.replace("invalidSkips=0", "invalidSkips=1"), "smoke_net_rail_veh_verified"),
        (full_host_diag.replace("worldLoading=0", "worldLoading=1"), "smoke_post_load_host"),
        (full_host_diag.replace("maxDelta=0.840", "maxDelta=0.000"), "smoke_terrain_raise silent no-op"),
        (full_host_diag.replace("hostHash=0x55555555", "hostHash=0xDEADBEEF"), "Terrain heightmap parity mismatch"),
        (full_host_diag.replace("mirrorDirty=1 mirror=1 ok=1", "mirrorDirty=1 mirror=1 ok=0"), "smoke_second_road_place_verified"),
    ):
        f_v23 = evaluate_v1818_markers("full", False, bad_h, full_cli_diag, client_tl=full_cli_tl, host_tl=full_host_tl)
        assert f_v23 and any(exp_err in x for x in f_v23), f"Expected {exp_err}, got {f_v23}"
    bad_cli_terr = full_cli_diag.replace("maxDelta=0.760", "maxDelta=0.001")
    f_cli_terr = evaluate_v1818_markers("full", False, full_host_diag, bad_cli_terr, client_tl=full_cli_tl, host_tl=full_host_tl)
    assert f_cli_terr and any("CLIENT smoke_terrain_lower silent no-op" in x for x in f_cli_terr)
    bad_c3d_tl = full_host_tl.replace("Sound3D=1", "Sound3D=0")
    f_c3d = evaluate_v1818_markers("full", False, full_host_diag, full_cli_diag, client_tl=full_cli_tl, host_tl=bad_c3d_tl)
    assert f_c3d and any("c3d_guards_sound_installed" in x for x in f_c3d)
    for new_step in (
        ("TERRAIN_BRUSH_HOST", "HOST"),
        ("TERRAIN_BRUSH_CLIENT", "CLIENT"),
        ("PAUSED_TERRAIN_BRUSH_HOST", "HOST"),
        ("NET_DEMOL_PLACE_SECOND_ROAD", "HOST"),
        ("TREE_PLANT_CLEAR_HOST", "HOST"),
        ("TREE_PLANT_CLEAR_CLIENT", "CLIENT"),
        ("ACHIEVEMENTS_ELIGIBILITY_PROBE", "HOST"),
        ("ACHIEVEMENTS_ELIGIBILITY_PROBE", "CLIENT"),
        ("CLIENT_SPEED_MODES", "HOST"),
        ("CLIENT_SPEED_MODES", "CLIENT"),
        ("SOFT_SYNC_BLD_IDENTITY", "CLIENT"),
        ("BLD_AUTOCONN_PORT_TO_PORT", "HOST"),
        ("BLD_AUTOCONN_PORT_TO_PORT", "CLIENT"),
        ("BLD_CTRL_SUPPRESS_AUTOCONN", "HOST"),
        ("BLD_CTRL_SUPPRESS_AUTOCONN", "CLIENT"),
        ("FARM_FIELDS_PLACE_ASSIGN_DEMOLISH", "HOST"),
        ("FARM_FIELDS_PLACE_ASSIGN_DEMOLISH", "CLIENT"),
        ("DO_DEBOUNCE_AND_INTRANSIT_ROAD_HEAL", "HOST"),
        ("DO_DEBOUNCE_AND_INTRANSIT_ROAD_HEAL", "CLIENT"),
        ("BLDPICK_GUARD_AND_SOFTSYNC_STEADY", "HOST"),
        ("BLDPICK_GUARD_AND_SOFTSYNC_STEADY", "CLIENT"),
    ):
        assert new_step in req_full, f"Missing {new_step} in full"
        assert new_step in req_one, f"Missing {new_step} in one_state"
    assert "POST_AUTOCONN" in required_parity_tags_for_profile("full", resync=False)
    assert "POST_AUTOCONN" in required_parity_tags_for_profile("one_state", resync=False)
    assert "AFTER_AUTOCONN" in required_parity_tags_for_profile("full", resync=False)
    assert "AFTER_AUTOCONN" in required_parity_tags_for_profile("one_state", resync=False)
    bad_autoconn_h = full_host_diag.replace("delta=+1 ok=1", "delta=+0 ok=1")
    fails_ac_h = evaluate_v1818_markers("full", False, bad_autoconn_h, full_cli_diag, client_tl=full_cli_tl, host_tl=full_host_tl)
    assert fails_ac_h and any("smoke_autoconn_port_to_port_host" in x for x in fails_ac_h)
    bad_autoconn_c = full_cli_diag.replace("delta=+1 ok=1", "delta=+0 ok=1")
    fails_ac_c = evaluate_v1818_markers("full", False, full_host_diag, bad_autoconn_c, client_tl=full_cli_tl, host_tl=full_host_tl)
    assert fails_ac_c and any("smoke_autoconn_port_to_port_client" in x for x in fails_ac_c)
    bad_ctrl_h = full_host_diag.replace("dRoad=0 dPath=0 dPipe=0", "dRoad=1 dPath=0 dPipe=0")
    fails_ctrl_h = evaluate_v1818_markers("full", False, bad_ctrl_h, full_cli_diag, client_tl=full_cli_tl, host_tl=full_host_tl)
    assert fails_ctrl_h and any("smoke_ctrl_no_autoconn_host" in x for x in fails_ctrl_h)
    bad_ctrl_c = full_cli_diag.replace("dRoad=0 dPath=0 dPipe=0", "dRoad=1 dPath=0 dPipe=0")
    fails_ctrl_c = evaluate_v1818_markers("full", False, full_host_diag, bad_ctrl_c, client_tl=full_cli_tl, host_tl=full_host_tl)
    assert fails_ctrl_c and any("smoke_ctrl_no_autoconn_client" in x for x in fails_ctrl_c)
    # Verify strict action gate parses & enforces CLIENT_SPEED_MODES and SOFT_SYNC_BLD_IDENTITY
    st_speed_gate = SmokeState()
    for step_name, role_name in req_one:
        if (step_name, role_name) != ("CLIENT_SPEED_MODES", "CLIENT"):
            st_speed_gate.act_states[(step_name, role_name)] = "VERIFIED"
    missing_one = [s for s in req_one if st_speed_gate.act_states.get(s) != "VERIFIED"]
    assert missing_one == [("CLIENT_SPEED_MODES", "CLIENT")], f"Unexpected missing steps: {missing_one}"
    fail_spd_err = process_log_chunk(
        st_speed_gate, "CLI_DIAG", "CLIENT",
        "[SMOKE_ACT] step=CLIENT_SPEED_MODES role=CLIENT status=FAILED gen=0 tick=660 detail=stage1_pause_timeout\n",
        strict_actions=True,
    )
    assert fail_spd_err is not None and "CLIENT_SPEED_MODES" in fail_spd_err
    st_speed_ok = SmokeState()
    assert process_log_chunk(
        st_speed_ok, "CLI_DIAG", "CLIENT",
        "[SMOKE_ACT] step=CLIENT_SPEED_MODES role=CLIENT status=VERIFIED gen=0 tick=668 detail=m0_reject_m1_pause_m2_2x_m3_boost\n"
        "[SMOKE_ACT] step=SOFT_SYNC_BLD_IDENTITY role=CLIENT status=VERIFIED gen=0 tick=528 detail=idx=95->94,snapped=63\n",
        strict_actions=True,
    ) is None
    assert st_speed_ok.act_states.get(("CLIENT_SPEED_MODES", "CLIENT")) == "VERIFIED"
    assert st_speed_ok.act_states.get(("SOFT_SYNC_BLD_IDENTITY", "CLIENT")) == "VERIFIED"
    assert ("ACHIEVEMENTS_ELIGIBILITY_PROBE", "HOST") in required_steps_for_profile("lifecycle", resync=False)
    assert ("ACHIEVEMENTS_ELIGIBILITY_PROBE", "CLIENT") in required_steps_for_profile("lifecycle", resync=False)

    # 9c. Reject vacuous/zero-delta tree planting, residual trees after clear, tree parity mismatch, or bad achievements
    for bad_h_tree, exp_tree_err in (
        (full_host_diag.replace("planted=+5", "planted=+0"), "HOST smoke_tree_host vacuous/zero-delta"),
        (full_host_diag.replace("cleared=-5", "cleared=-0"), "HOST smoke_tree_host vacuous/zero-delta"),
        (full_host_diag.replace("afterClear=0", "afterClear=1"), "HOST smoke_tree_host vacuous/zero-delta"),
        (full_host_diag.replace("totalAlive=1200->1205->1200", "totalAlive=1200->1200->1200"), "HOST smoke_tree_host vacuous/zero-delta"),
        (full_host_diag.replace("hostTrees=5 cliTrees=4", "hostTrees=3 cliTrees=4"), "Tree forest parity mismatch (PLANTED)"),
        (full_host_diag.replace("canUnlock=1", "canUnlock=0"), "HOST Diagnostics.log missing smoke_ach_host"),
    ):
        f_tr = evaluate_v1818_markers("full", False, bad_h_tree, full_cli_diag, client_tl=full_cli_tl, host_tl=full_host_tl)
        assert f_tr and any(exp_tree_err in x for x in f_tr), f"Expected {exp_tree_err}, got {f_tr}"
    for bad_c_tree, exp_cli_err in (
        (full_cli_diag.replace("planted=+4", "planted=+0"), "CLIENT smoke_tree_client vacuous/zero-delta"),
        (full_cli_diag.replace("wipeRestored=1", "wipeRestored=0"), "CLIENT Diagnostics.log missing smoke_ach_client"),
        (full_cli_diag.replace("spBlocked=1", "spBlocked=0"), "CLIENT Diagnostics.log missing smoke_ach_client"),
        (full_cli_diag.replace("hashInv=1", "hashInv=0"), "CLIENT Diagnostics.log missing smoke_ach_client"),
    ):
        f_ctr = evaluate_v1818_markers("full", False, full_host_diag, bad_c_tree, client_tl=full_cli_tl, host_tl=full_host_tl)
        assert f_ctr and any(exp_cli_err in x for x in f_ctr), f"Expected {exp_cli_err}, got {f_ctr}"
    vac_planted_h = full_host_diag.replace("hostTrees=5 cliTrees=4", "hostTrees=0 cliTrees=4")
    vac_planted_c = full_cli_diag.replace("hostTrees=5 cliTrees=4", "hostTrees=0 cliTrees=4")
    f_vp = evaluate_v1818_markers("full", False, vac_planted_h, vac_planted_c, client_tl=full_cli_tl, host_tl=full_host_tl)
    assert f_vp and any("Tree forest PLANTED parity vacuous zero count" in x for x in f_vp)
    res_cleared_h = full_host_diag.replace("tag=CLEARED role=HOST tick=300 hostTrees=0 cliTrees=0", "tag=CLEARED role=HOST tick=300 hostTrees=0 cliTrees=1")
    res_cleared_c = full_cli_diag.replace("tag=CLEARED role=CLIENT tick=300 hostTrees=0 cliTrees=0", "tag=CLEARED role=CLIENT tick=300 hostTrees=0 cliTrees=1")
    f_rc = evaluate_v1818_markers("full", False, res_cleared_h, res_cleared_c, client_tl=full_cli_tl, host_tl=full_host_tl)
    assert f_rc and any("Tree forest CLEARED parity residual trees" in x for x in f_rc)
    no_ach_tl = full_cli_tl.replace("achievements hook: 1", "achievements hook: 0")
    f_atl = evaluate_v1818_markers("full", False, full_host_diag, full_cli_diag, client_tl=no_ach_tl, host_tl=full_host_tl)
    assert f_atl and any("CLIENT tesmioloader.log missing achievements_hook_installed" in x for x in f_atl)
    bad_cli_prod = full_cli_diag.replace("bldUpdated=+3", "bldUpdated=+0")
    f_cp = evaluate_v1818_markers("full", False, full_host_diag, bad_cli_prod, client_tl=full_cli_tl, host_tl=full_host_tl)
    assert f_cp and any("smoke_softsync_bld_prod_verified" in x for x in f_cp)
    bad_ls_tl = full_host_tl.replace("load screen 1", "load screen 0")
    f_ls = evaluate_v1818_markers("full", False, full_host_diag, full_cli_diag, client_tl=full_cli_tl, host_tl=bad_ls_tl)
    assert f_ls and any("determinism_load_screen_hooks" in x for x in f_ls)
    bad_wf_tl = full_cli_tl.replace("keptText=1 skippedDup=1", "")
    f_wf = evaluate_v1818_markers("full", False, full_host_diag, full_cli_diag, client_tl=bad_wf_tl, host_tl=full_host_tl)
    assert f_wf and any("mod_sync_workshop_filter" in x for x in f_wf)
    bad_sw_tl = full_host_tl.replace("bldSent=12 vehSent=45", "")
    f_sw = evaluate_v1818_markers("full", False, full_host_diag, full_cli_diag, client_tl=full_cli_tl, host_tl=bad_sw_tl)
    assert f_sw and any("soft_sync_sweep_done_stats" in x for x in f_sw)

    # 10. test_v1820_bug6_toolco_and_autosearch_gates (full+resync and lifecycle+reconnect)
    req_full_resync = required_steps_for_profile("full", resync=True, mode=1)
    req_life_reconn = required_steps_for_profile("lifecycle", resync=False, reconnect_enabled=True)
    assert ("CLIENT_TOOLCO_AND_AUTOSEARCH", "CLIENT") in req_full_resync
    assert ("CLIENT_TOOLCO_AND_AUTOSEARCH", "CLIENT") in req_life_reconn
    resync_cli_diag = full_cli_diag + "\n[SMOKE_TOOLCO] role=CLIENT phase=resync gen=1 groups=10 offices=2 bytes=49 autoSearch=1->1 ok=1"
    resync_cli_tl = full_cli_tl + "\n" + "\n".join([
        "republicmp  CLIENT_SETTINGS: captured live client toolco.bin (groups=10 offices=2 bytes=49 fp=0123456789abcdef)",
        "republicmp  CLIENT_SETTINGS: restored client BuildMode, autoPopulate=0 & autoSearchOffices=1 after resync",
    ])
    assert evaluate_v1818_markers(
        "full", False, full_host_diag, resync_cli_diag,
        client_tl=resync_cli_tl, host_tl=full_host_tl, resync=True,
    ) == []
    bad_as_tl = resync_cli_tl.replace("autoSearchOffices=1 after resync", "autoSearchOffices=0 after resync")
    fails_as = evaluate_v1818_markers(
        "full", False, full_host_diag, resync_cli_diag,
        client_tl=bad_as_tl, host_tl=full_host_tl, resync=True,
    )
    assert fails_as and any("client_settings_autosearch_restored" in f for f in fails_as)

    life_cli_diag = "\n".join([
        "Exit process IAT hooks: crt_exit=1 crt__exit=1 ucrt_ExitProcess=1 exe_ExitProcess=0 steam_shutdown=1",
        "SIM_PATCHES: late hook 1, relays 1 (stepCalls=40 incl. 0x32C1DE, render world 0x4A8D15, building visibility), tool stubs 1 (187 calls incl. 0x33337A)",
        "SIM_PATCHES: 31 applied (vehicle visibility and placement, sign zones, follow camera, debug keys, farm speed gate 0x69BF35, cat6 LShift 0x1EC822)",
        "SIM_PATCHES: normalized building visibility (count=84, reset=12)",
        "[STATE_HASH] Transient utility filter active (utilSkipped=18, realStorage=124.50, blds=84)",
        "[SMOKE_TOOLCO] role=CLIENT phase=reconnect gen=0 groups=10 offices=0 bytes=41 ok=1",
        "[SMOKE_POST_LOAD] role=CLIENT worldLoading=0 loadScreen=0 inLoad=0 session=1 loadCompleted=1",
        "[SMOKE_ACH] role=CLIENT hook=1 hasCtrl=1 identSet=1 canUnlock=1 wipeRestored=1 spBlocked=1 hashInv=1 mask=0x1",
    ])
    life_cli_tl = "\n".join([
        "republicmp  DETERMINISM: 14/14 imports redirected, sim step hook 1, load hook 1, load screen 1",
        "republicmp  achievements hook: 1",
        "republicmp  ACHIEVEMENTS: restored local Steam $ProgressIdent for co-op session (cheats=0, settingsChanged=0)",
        "republicmp  SAVE_LOAD: WaitForLoadToFinish verified load completed (waited=2000 ms, rearms=0)",
        "republicmp  [SAVE_LOAD] phase=completed totalMs=2000 rearms=0",
        "republicmp  [SAVE_SYNC] step7_ready_wait waitedMs=25 signaled=1 code=6",
        "republicmp  [SAVE_SYNC] step7_socket_upgrade role=CLIENT ok=1 transport=TCP",
        "republicmp  CLIENT_SETTINGS: captured live client toolco.bin (groups=10 offices=0 bytes=41 fp=0123456789abcdef)",
        "republicmp  CLIENT_SETTINGS: restored client toolco.bin from world cache on join (fp=0123456789abcdef)",
    ])
    assert evaluate_v1818_markers(
        "lifecycle", False, full_host_diag, life_cli_diag,
        client_tl=life_cli_tl, host_tl=full_host_tl, reconnect_enabled=True,
    ) == []
    bad_cache_tl = life_cli_tl.replace("restored client toolco.bin from world cache on join", "removed host toolco.bin from incoming initial save")
    fails_cache = evaluate_v1818_markers(
        "lifecycle", False, full_host_diag, life_cli_diag,
        client_tl=bad_cache_tl, host_tl=full_host_tl, reconnect_enabled=True,
    )
    assert fails_cache and any("client_settings_toolco_cache_restored" in f for f in fails_cache)

    # 11. HeldFrame heartbeat regex parses extended ClearParkSkipped field
    m_hf_ext = HELDFRAME_RE.search(
        "HeldFrame: InHeldDraw=0 | Beats=240 | TickDebt=0.050 | SubTickAlpha=0.400 | Drawn=180 | Fallbacks=0 | RestoreRefusals=0 | ClearParkSkipped=7"
    )
    assert m_hf_ext and int(m_hf_ext.group(4)) == 180 and int(m_hf_ext.group(5)) == 0 and int(m_hf_ext.group(6)) == 0


def _self_test_lockstep_net_and_prev_crash_gates() -> None:
    # 1. Clean normal pass (with silence_warn + conn_closed, no silence_timeout) -> PASS
    st_norm = SmokeState()
    norm_lines = "\n".join([
        "[2026-12-05 22:00:00.100] [TID:1] [PLUGIN ] republicmp  [LOCKSTEP_NET] silence_warn role=HOST silenceMs=4200 limitMs=20000 mode=gns ch=5555 state=3 relay=1 ping=55ms qLoc=1.00 qRem=1.00 pendRel=0 unackedRel=0 outRate=1024 queueUs=0 endReason=0 desc='relay'",
        "[2026-12-05 22:00:00.100] [TID:1] [UI     ] [LOCKSTEP_NET] silence_warn role=HOST silenceMs=4200 limitMs=20000 mode=gns ch=5555 state=3 relay=1 ping=55ms qLoc=1.00 qRem=1.00 pendRel=0 unackedRel=0 outRate=1024 queueUs=0 endReason=0 desc='relay'",
        "[2026-12-05 22:00:01.000] [TID:1] [PLUGIN ] republicmp  [REMLOG ] Packaged client log bundle (reason='CLIENT_JOIN', raw=4096 B, wire=1024 B)",
        "[2026-12-05 22:00:02.000] [TID:1] [PLUGIN ] republicmp  [REMLOG ] Saved 4 remote client log file(s) from 'Peer' (reason=HOST_JOIN) to C:\\g\\RemoteLogs\\HOST_JOIN",
    ])
    assert process_log_chunk(st_norm, "HOST_DIAG", "HOST", norm_lines, True) is None
    assert len(st_norm.lockstep_net_events) == 1, f"Expected UI mirror dedup to 1 event, got {len(st_norm.lockstep_net_events)}"
    f_norm, s_norm = evaluate_lockstep_net_gate(st_norm, expect_disconnect=False)
    assert not f_norm and "Status=PASS" in s_norm, f"Expected normal pass, got {f_norm}"
    f_pc_ok, s_pc_ok = evaluate_prev_crash_dedup_gate(st_norm)
    assert not f_pc_ok and "spurious=0 Status=PASS" in s_pc_ok, f"Expected clean prev_crash pass, got {f_pc_ok}"

    # 2. Normal pass with unexpected silence_timeout -> FAIL
    st_to = SmokeState()
    to_line = (
        "[PLUGIN ] republicmp  [LOCKSTEP_NET] disconnect_diag role=CLIENT reason=silence_timeout "
        "silenceMs=20050 limitMs=20000 mode=gns ch=5555 state=3 relay=0 ping=40ms qLoc=0.50 qRem=0.50 "
        "pendRel=1 unackedRel=1 outRate=0 queueUs=0 endReason=0 desc='p2p'\n"
    )
    assert process_log_chunk(st_to, "CLI_DIAG", "CLIENT", to_line, True) is None
    f_to, _ = evaluate_lockstep_net_gate(st_to, expect_disconnect=False)
    assert f_to and any("silence_timeout" in f for f in f_to), f"Expected silence_timeout FAIL, got {f_to}"

    # 3. Reconnect pass: mode=gns/legacy/tcp with limitMs=20000 -> PASS
    for mode_str, lim in (("gns", 20000), ("legacy", 20000), ("tcp", 20000)):
        st_rec = SmokeState()
        rec_line = (
            f"[PLUGIN ] republicmp  [LOCKSTEP_NET] disconnect_diag role=HOST reason=conn_closed "
            f"silenceMs=120 limitMs={lim} mode={mode_str} peer=127.0.0.1:5555 soErr=0\n"
        )
        assert process_log_chunk(st_rec, "HOST_DIAG", "HOST", rec_line, True) is None
        f_rec, s_rec = evaluate_lockstep_net_gate(st_rec, expect_disconnect=True)
        assert not f_rec and "Status=PASS" in s_rec, f"Expected reconnect PASS for {mode_str}/{lim}, got {f_rec}"

    # 4. Reconnect pass: missing disconnect_diag -> FAIL; mismatched mode/limitMs (gns/10000 & tcp/10000) -> FAIL
    st_missing = SmokeState()
    assert process_log_chunk(
        st_missing, "HOST_DIAG", "HOST",
        "[LOCKSTEP_NET] silence_warn role=HOST silenceMs=4000 limitMs=20000 mode=tcp peer=127.0.0.1:5555 soErr=0\n",
        True,
    ) is None
    f_miss, _ = evaluate_lockstep_net_gate(st_missing, expect_disconnect=True)
    assert f_miss and any("missing [LOCKSTEP_NET] disconnect_diag" in f for f in f_miss)

    for bad_mode, bad_lim in (("gns", 10000), ("tcp", 10000)):
        st_bad_lim = SmokeState()
        assert process_log_chunk(
            st_bad_lim, "HOST_DIAG", "HOST",
            f"[LOCKSTEP_NET] disconnect_diag role=HOST reason=conn_closed silenceMs=100 limitMs={bad_lim} mode={bad_mode} ch=5555\n",
            True,
        ) is None
        f_bl, _ = evaluate_lockstep_net_gate(st_bad_lim, expect_disconnect=True)
        assert f_bl and any("valid mode/limitMs" in f for f in f_bl)

    # 5. Spurious PREV_CRASH / HOST_PREV_CRASH rejection (ignoring UI mirrors)
    for reason_txt in (
        "[PLUGIN ] republicmp  [REMLOG ] Packaged client log bundle (reason='PREV_CRASH', raw=100 B, wire=80 B)\n",
        "[PLUGIN ] republicmp  [REMLOG ] Saved 4 remote client log file(s) from 'Host' (reason=HOST_PREV_CRASH) to C:\\x\n",
    ):
        st_pc = SmokeState()
        assert process_log_chunk(st_pc, "CLI_DIAG", "CLIENT", reason_txt, True) is None
        f_pc, s_pc = evaluate_prev_crash_dedup_gate(st_pc)
        assert f_pc and "spurious=1 Status=FAIL" in s_pc, f"Expected spurious prev_crash FAIL for {reason_txt!r}, got {f_pc}"

    # 6. Pre-run crash marker cleanup helper
    with tempfile.TemporaryDirectory() as tmpd:
        hdir = Path(tmpd) / "host"
        cdir = Path(tmpd) / "client"
        for d in (hdir, cdir):
            d.mkdir(parents=True, exist_ok=True)
            for fname in STALE_CRASH_MARKER_FILES:
                (d / fname).write_text("stale\n", encoding="utf-8")
        cleanup_stale_crash_markers(hdir, cdir)
        for d in (hdir, cdir):
            for fname in STALE_CRASH_MARKER_FILES:
                assert not (d / fname).exists(), f"Expected stale marker removed: {d / fname}"


def _self_test_minimized_mode() -> None:
    assert SW_SHOWNOACTIVATE == 4
    assert SW_SHOWMINNOACTIVE == 7
    assert window_show_command(True) == SW_SHOWMINNOACTIVE
    assert window_show_command(False) == SW_SHOWNOACTIVATE

    parser = build_parser()
    assert parser.parse_args([]).minimize is True
    assert parser.parse_args(["--minimize"]).minimize is True
    assert parser.parse_args(["--no-minimize"]).minimize is False
    assert parser.parse_args(["--foreground"]).minimize is False
    assert parser.parse_args(["--minimize", "--foreground"]).minimize is False
    assert parser.parse_args(["--pack-mode", "2"]).pack_mode == 2
    assert parser.parse_args([]).pack_mode is None

    orig_find = globals()["find_hwnds_for_pid"]
    orig_vis = user32.IsWindowVisible
    orig_iconic = user32.IsIconic
    orig_show_async = user32.ShowWindowAsync
    calls: List[Tuple[int, int]] = []
    try:
        globals()["find_hwnds_for_pid"] = lambda _pid: [101, 102, 103]
        user32.IsWindowVisible = lambda hwnd: hwnd in (101, 102)
        user32.IsIconic = lambda hwnd: hwnd == 102
        user32.ShowWindowAsync = lambda hwnd, cmd: calls.append((hwnd, cmd)) or 1
        assert minimize_process_windows(9999) == 1
        assert calls == [(101, SW_SHOWMINNOACTIVE)]
    finally:
        globals()["find_hwnds_for_pid"] = orig_find
        user32.IsWindowVisible = orig_vis
        user32.IsIconic = orig_iconic
        user32.ShowWindowAsync = orig_show_async


def _self_test_resolve_auto_heavy() -> None:
    def _make_header(ascii_paths: Sequence[str], script_ids: Sequence[int] = ()) -> bytes:
        buf = bytearray(_HEADER_BIN_DATA_OFFSET + len(ascii_paths) * _HEADER_BIN_RECORD_SIZE + len(script_ids) * 8)
        struct.pack_into("<I", buf, _HEADER_BIN_VEH_COUNT_OFFSET, len(ascii_paths))
        struct.pack_into("<I", buf, _HEADER_BIN_BLD_COUNT_OFFSET, 0)
        struct.pack_into("<I", buf, _HEADER_BIN_SCRIPT_COUNT_OFFSET, len(script_ids))
        for i, p in enumerate(ascii_paths):
            raw = p.encode("ascii")[:99]
            off = _HEADER_BIN_DATA_OFFSET + i * _HEADER_BIN_RECORD_SIZE
            buf[off : off + len(raw)] = raw
        scripts_off = _HEADER_BIN_DATA_OFFSET + len(ascii_paths) * _HEADER_BIN_RECORD_SIZE
        for i, sid in enumerate(script_ids):
            struct.pack_into("<Q", buf, scripts_off + i * 8, sid)
        return bytes(buf)

    with tempfile.TemporaryDirectory() as tmpd:
        root = Path(tmpd)
        host_dir = root / "host"
        save_sp = host_dir / "media_soviet" / "save"
        save_coop = host_dir / "media_soviet" / "save_coop"
        save_sp.mkdir(parents=True, exist_ok=True)
        save_coop.mkdir(parents=True, exist_ok=True)

        ws_heavy = save_sp / "1_workshop_heavy"
        ws_heavy.mkdir()
        (ws_heavy / "header.bin").write_bytes(_make_header(["media_soviet/workshop_subscribed/2987654321/bus.ini"]))
        (ws_heavy / "big_blob.bin").write_bytes(b"x" * 65536)

        ws_bare = save_sp / "2b_workshop_bare"
        ws_bare.mkdir()
        (ws_bare / "header.bin").write_bytes(
            _make_header(["2332626247/freeheatingplant", "MIRRORZ_3553515984/dump"])
        )
        (ws_bare / "big_blob.bin").write_bytes(b"x" * 65536)

        ws_script = save_sp / "2_workshop_script"
        ws_script.mkdir()
        (ws_script / "header.bin").write_bytes(_make_header(["vehicles/bus/bus.ini"], [3012345678]))
        (ws_script / "big_blob.bin").write_bytes(b"x" * 32768)

        vanilla = save_coop / "3_vanilla_coop"
        vanilla.mkdir()
        (vanilla / "header.bin").write_bytes(
            _make_header(
                [
                    "vehicles/bus/skoda_706_rto.ini",
                    "2026/custom",
                    "media_soviet/workshop_subscribed/3823543010/dummy.ini",
                ]
            )
        )
        (vanilla / "payload.bin").write_bytes(b"x" * 4096)

        assert _save_has_workshop_mods(ws_heavy)
        assert _save_has_workshop_mods(ws_bare)
        assert _save_has_workshop_mods(ws_script)
        assert not _save_has_workshop_mods(vanilla)
        picked_name, picked_dir = _select_heavy_save_from_roots((save_sp, save_coop))
        assert picked_name == "3_vanilla_coop" and picked_dir == vanilla, (picked_name, picked_dir)


def _self_test_dll_plugin_sync_probe() -> None:
    with tempfile.TemporaryDirectory() as tmpd:
        root = Path(tmpd)
        host_dir = root / "host"
        cli_dir = root / "client"
        (host_dir / "plugins").mkdir(parents=True)
        (cli_dir / "plugins").mkdir(parents=True)
        orig_h_ini = "[tesmioloader]\nplugins =1\n\n[plugins]\nRepublicMP =1\n"
        orig_c_ini = "[tesmioloader]\nplugins =1\n\n[plugins]\nRepublicMP =1\nwalking =0\n"
        (host_dir / "tesmioloader.ini").write_text(orig_h_ini, encoding="utf-8")
        (cli_dir / "tesmioloader.ini").write_text(orig_c_ini, encoding="utf-8")

        fake_coop = root / "fake_coop.dll"
        fake_bb = root / "fake_bb.dll"
        fake_coop.write_bytes(b"MZ_FAKE_COOP")
        fake_bb.write_bytes(b"MZ_FAKE_BB")

        caught = False
        try:
            with stage_dll_plugin_sync_probe(root, host_dir, cli_dir, prebuilt_dlls=(fake_coop, fake_bb)) as cli_ini:
                assert (host_dir / "plugins" / "coop_probe.dll").is_file()
                assert not (host_dir / "plugins" / "blackbox_probe.dll").exists()
                assert (cli_dir / "plugins" / "coop_probe.dll").is_file()
                assert (cli_dir / "plugins" / "blackbox_probe.dll").is_file()
                assert "multiplier = 77" in (host_dir / "plugins" / "coop_probe.ini").read_text(encoding="ascii")
                assert "multiplier = 13" in cli_ini.read_text(encoding="ascii")
                assert "coop_probe =1" in (host_dir / "tesmioloader.ini").read_text(encoding="utf-8")
                assert "blackbox_probe =1" in (cli_dir / "tesmioloader.ini").read_text(encoding="utf-8")
                ((cli_dir / "plugins" / ".mp_session_ini")).mkdir(parents=True)
                ((cli_dir / "plugins" / ".mp_session_ini" / "coop_probe.ini")).write_text("multiplier=77\n", encoding="ascii")
                raise ValueError("simulated_mid_run_error")
        except ValueError:
            caught = True
        assert caught
        assert not (host_dir / "plugins" / "coop_probe.dll").exists()
        assert not (cli_dir / "plugins" / "coop_probe.dll").exists()
        assert not (cli_dir / "plugins" / "blackbox_probe.dll").exists()
        assert not (cli_dir / "plugins" / ".mp_session_ini").exists()
        assert (host_dir / "tesmioloader.ini").read_text(encoding="utf-8") == orig_h_ini
        assert (cli_dir / "tesmioloader.ini").read_text(encoding="utf-8") == orig_c_ini

    h_tl = "coop_probe  start (coopSvc=1 reg=1 simHook=1 bldHook=1 mult=77)\n"
    c_tl = (
        "coop_probe  start (coopSvc=1 reg=1 simHook=1 bldHook=1 mult=13)\n"
        "blackbox_probe  start (inline=1 raw=1 patchByte=144)\n"
    )
    h_diag = (
        "[SMOKE_DLL_SYNC] phase=PRE_RESYNC role=HOST sharedHooks=4250 simHooks=110 bldHooks=4140 "
        "mult=77/77/77/77 cmds=2 loadCalls=0 saveCalls=0 accum=0x1122334455667788 hash=0xAABBCCDDEEFF0011 "
        "bbRawRolledBack=1 bbHookDelta=0 ok=1\n"
        "[SMOKE_DLL_SYNC] phase=POST_RESYNC role=HOST sharedHooks=3800 simHooks=85 bldHooks=3715 "
        "mult=77/77/77/77 cmds=3 loadCalls=1 saveCalls=1 accum=0x9988776655443322 hash=0xFFEEDDCCBBAA0099 "
        "bbRawRolledBack=1 bbHookDelta=0 ok=1\n"
    )
    c_diag = (
        "[SMOKE_DLL_SYNC] phase=PRE_RESYNC role=CLIENT sharedHooks=4250 simHooks=110 bldHooks=4140 "
        "mult=77/77/77/77 cmds=2 loadCalls=0 saveCalls=0 accum=0x1122334455667788 hash=0xAABBCCDDEEFF0011 "
        "bbRawRolledBack=1 bbHookDelta=0 ok=1\n"
        "[SMOKE_DLL_SYNC] phase=POST_RESYNC role=CLIENT sharedHooks=3800 simHooks=85 bldHooks=3715 "
        "mult=77/77/77/77 cmds=3 loadCalls=1 saveCalls=0 accum=0x9988776655443322 hash=0xFFEEDDCCBBAA0099 "
        "bbRawRolledBack=1 bbHookDelta=0 ok=1\n"
    )
    assert evaluate_dll_plugin_sync_probe_gate(h_diag, c_diag, h_tl, c_tl, "[coop_probe]\nmultiplier = 13\n") == []
    assert evaluate_dll_plugin_sync_probe_gate(h_diag, c_diag, h_tl, c_tl, "[coop_probe]\nmultiplier = 77\n") != []
    assert evaluate_dll_plugin_sync_probe_gate(
        h_diag + "Слой детерминизма недоступен\n", c_diag, h_tl, c_tl, "[coop_probe]\nmultiplier = 13\n"
    ) != []
    assert evaluate_dll_plugin_sync_probe_gate(
        h_diag, c_diag.replace("bbRawRolledBack=1", "bbRawRolledBack=0"), h_tl, c_tl, "[coop_probe]\nmultiplier = 13\n"
    ) != []


def _self_test_frontline_e2e() -> None:
    calls: List[Tuple[str, Tuple[str, ...]]] = []

    def fake_runner(_tesmio: Path, action: str, _hdir: Path, _cdir: Path, extra: Sequence[str] = ()) -> Any:
        calls.append((action, tuple(extra)))
        return subprocess.CompletedProcess(args=[action], returncode=0, stdout=f"[STAGE-FL] {action} OK\n", stderr="")

    with tempfile.TemporaryDirectory() as tmpd:
        root = Path(tmpd)
        hdir = root / "test-host"
        cdir = root / "test-client"
        (cdir / "media_soviet" / "save_coop" / "coop_remote_current").mkdir(parents=True)
        (cdir / "media_soviet" / "save_coop" / "coop_remote_current" / "srwar.ini").write_text("[srwar]\nera=1975\n", encoding="utf-8")
        assert find_client_synced_srwar_ini(cdir) is not None
        caught = False
        try:
            with stage_frontline_e2e(root, hdir, cdir, runner_fn=fake_runner):
                raise RuntimeError("simulated_frontline_failure")
        except RuntimeError as exc:
            caught = ("simulated_frontline_failure" in str(exc))
        assert caught
        assert calls == [
            ("Install", ("-MutateClientIni", "-RequireInstalled")),
            ("Clean", ()),
            ("Status", ("-RequireClean",)),
        ], f"Unexpected stage_frontline_e2e try/finally sequence: {calls}"
        assert not (cdir / "media_soviet" / "save_coop" / "coop_remote_current").exists()

    h_tl = "plugin FrontlineResources loaded\nplugin frontline loaded\n"
    c_tl = "plugin FrontlineResources loaded\nplugin frontline loaded\n"
    h_diag = (
        "[MOD_SYNC] [HOST] Sending RPMPMOD4 manifest: 2 host mod(s), 2 plugin(s) [FrontlineResources,frontline]\n"
        "[SMOKE_FRONTLINE] phase=CATALOG role=HOST resDll=1 flDll=1 nRes=65 flRes=4 minFlIdx=61 priced=4 "
        "defMenu=28 facMenu=9 flVehTypes=42 flVehAllowed=42 liveFlBlds=0 liveFlVehs=0 iniPriceRep=1 ok=1\n"
        "[SMOKE_FRONTLINE] phase=PRE_RESYNC role=HOST resDll=1 flDll=1 nRes=65 flRes=4 minFlIdx=61 priced=4 "
        "defMenu=28 facMenu=9 flVehTypes=42 flVehAllowed=42 liveFlBlds=2 liveFlVehs=1 iniPriceRep=1 ok=1\n"
        "[SMOKE_FRONTLINE] phase=POST_RESYNC role=HOST resDll=1 flDll=1 nRes=65 flRes=4 minFlIdx=61 priced=4 "
        "defMenu=28 facMenu=9 flVehTypes=42 flVehAllowed=42 liveFlBlds=2 liveFlVehs=1 iniPriceRep=1 ok=1\n"
    )
    c_diag = h_diag.replace("role=HOST", "role=CLIENT")
    c_ini = "[resources]\nprice_report = 0\n"
    h_sr = "[22:15:38.404] state: 35 records (schema 3, 0 unknown) from media_soviet/save/mp_syncsave_0b098dbc/srwar.ini, 0 units, 0 reservists\n"
    c_sr = "[22:15:39.586] state: 35 records (schema 3, 0 unknown) from media_soviet/save/mp_syncsave_incoming_received/srwar.ini, 0 units, 0 reservists\n"
    assert evaluate_frontline_e2e_gate(h_diag, c_diag, h_tl, c_tl, c_ini, True, h_sr, c_sr) == []
    assert evaluate_frontline_e2e_gate(h_diag, c_diag, h_tl, c_tl, c_ini, True, h_sr, "state: no srwar.ini\n") != []
    assert evaluate_frontline_e2e_gate(h_diag, c_diag, h_tl, c_tl, "[resources]\nprice_report = 1\n", True, h_sr, c_sr) != []
    assert evaluate_frontline_e2e_gate(h_diag, c_diag, h_tl, c_tl, c_ini, False, h_sr, c_sr) != []
    assert evaluate_frontline_e2e_gate(
        h_diag + "Слой детерминизма недоступен\n", c_diag, h_tl, c_tl, c_ini, True
    ) != []
    assert evaluate_frontline_e2e_gate(
        h_diag, c_diag.replace("liveFlBlds=2", "liveFlBlds=1"), h_tl, c_tl, c_ini, True
    ) != []


def _self_test_dual_testbed_workshop_bridge() -> None:
    with tempfile.TemporaryDirectory(prefix="rmp_ws_bridge_test_") as td:
        root = Path(td)
        fake_steam_ws = root / "fake_steam_784150"
        mod_dir = fake_steam_ws / "2215572749"
        mod_dir.mkdir(parents=True)
        cfg = mod_dir / "workshopconfig.ini"
        cfg.write_text("$ITEM_ID 2215572749\n", encoding="ascii")

        workspace = root / "repo"
        h_dir = workspace / "local" / "test-host"
        c_dir = workspace / "local" / "test-client"
        h_dir.mkdir(parents=True)
        c_dir.mkdir(parents=True)
        bridge_junc = workspace / "workshop" / "content" / "784150"

        try:
            with stage_dual_testbed_workshop_bridge(h_dir, c_dir, real_ws_784150=fake_steam_ws):
                assert _is_win32_reparse_dir(bridge_junc)
                assert (bridge_junc / "2215572749" / "workshopconfig.ini").is_file()
                raise RuntimeError("simulated run error")
        except RuntimeError:
            pass

        assert not (workspace / "workshop").exists()
        assert cfg.is_file()


def _self_test_border_orient_override() -> None:
    args = build_parser().parse_args(["--mode", "1", "--border-orient", "1"])
    assert args.mode == 1 and args.border_orient == 1
    with tempfile.TemporaryDirectory() as tmpd:
        root = Path(tmpd)
        host_dir = root / "host"
        src_save = root / "src_save"
        src_save.mkdir(parents=True)
        (src_save / "republicmp_coop.ini").write_text("[republicmp_coop]\ncoop_mode=0\n", encoding="utf-8")
        dst = prepare_ephemeral_save_copy(host_dir, src_save, 1, 1)
        ini_text = (dst / "republicmp_coop.ini").read_text(encoding="utf-8")
        assert "coop_mode=1" in ini_text and "border_orientation=1" in ini_text, ini_text

        (src_save / "republicmp_coop.ini").write_text(
            "[republicmp_coop]\ncoop_mode=1\nborder_orientation=1\n", encoding="utf-8"
        )
        dst2 = prepare_ephemeral_save_copy(host_dir, src_save, None, 0)
        ini_text2 = (dst2 / "republicmp_coop.ini").read_text(encoding="utf-8")
        assert "border_orientation=0" in ini_text2 and "border_orientation=1" not in ini_text2, ini_text2


def _self_test_multi_client_harness() -> None:
    parser = build_parser()
    assert parser.parse_args([]).clients == 1
    assert validate_cli_args(parser.parse_args([])) is None
    assert validate_cli_args(parser.parse_args(["--clients", "1", "--mode", "1", "--no-minimize"])) is None
    assert validate_cli_args(parser.parse_args(["--clients", "2", "--mode", "0"])) is None
    assert validate_cli_args(parser.parse_args(["--clients", "2"])) is None

    err_m1 = validate_cli_args(parser.parse_args(["--clients", "2", "--mode", "1"]))
    assert err_m1 is not None and "--mode 1" in err_m1
    err_nomin = validate_cli_args(parser.parse_args(["--clients", "2", "--no-minimize"]))
    assert err_nomin is not None and "minimized" in err_nomin
    err_fg = validate_cli_args(parser.parse_args(["--clients", "2", "--foreground-ui"]))
    assert err_fg is not None and "minimized" in err_fg
    assert validate_cli_args(parser.parse_args(["--clients", "0"])) is not None
    assert validate_cli_args(parser.parse_args(["--clients", "3"])) is not None

    # Multi-PID tracking in MinimizedWindowWatcher & RealInputDriver
    watcher = MinimizedWindowWatcher()
    watcher.set_pids(1001, 2001, 2002)
    assert watcher._pids == [1001, 2001, 2002]
    drv = RealInputDriver(SmokeState(expected_clients=2), 42, False)
    drv.set_pids(1001, 2001, 2002)
    assert drv._pids == [1001, 2001, 2002]

    # Provisioning isolated local/test-client-2 with asset junctions + real isolated media_soviet/save
    with tempfile.TemporaryDirectory(prefix="rmp_s10_mc_") as td:
        root = Path(td)
        build_dir = root / "TesmioLoader" / "build"
        (build_dir / "plugins").mkdir(parents=True)
        (build_dir / "plugins" / "RepublicMP.dll").write_bytes(b"MZ_RMP_V74")
        (build_dir / "plugins" / "republicmp_updater.ini").write_text("[updater]\ncurrent_version=1.8.33\n", encoding="utf-8")
        (build_dir / "tesmioloader.dll").write_bytes(b"MZ_LOADER_V5")
        (build_dir / "dinput8.dll").write_bytes(b"MZ_DINPUT8")

        h_dir = root / "local" / "test-host"
        c1_dir = root / "local" / "test-client"
        c2_dir = root / "local" / "test-client-2"
        real_assets = root / "steam_game" / "media_soviet" / "buildings"
        real_assets.mkdir(parents=True)
        (real_assets / "depot.ini").write_text("$TYPE depot\n", encoding="ascii")

        h_dir.mkdir(parents=True)
        (c1_dir / "media_soviet" / "save" / "coop_client_backup").mkdir(parents=True)
        (c1_dir / "media_soviet" / "save" / "coop_client_backup" / "c1_only.bin").write_bytes(b"CLI1")
        (c1_dir / "media_soviet" / "config.ini").write_text("$RESOLUTION 1280 720\n", encoding="ascii")
        _winapi.CreateJunction(str(real_assets), str(c1_dir / "media_soviet" / "buildings"))
        (c1_dir / "SOVIET64.exe").write_bytes(b"MZ_SOVIET64")
        (c1_dir / "C3DDLL64.dll").write_bytes(b"MZ_C3D")
        (c1_dir / "RepublicMP_Diagnostics.log").write_text("old c1 log\n", encoding="utf-8")

        provision_extra_client_testbed(root, c1_dir, c2_dir, client_idx=2)
        sync_testbed_binaries(root, h_dir, c1_dir, c2_dir)

        try:
            assert (c2_dir / "SOVIET64.exe").is_file()
            assert (c2_dir / "dinput8.dll").is_file()
            assert (c2_dir / "tesmioloader.dll").is_file()
            assert (c2_dir / "TesmioLoader" / "build" / "plugins" / "RepublicMP.dll").is_file()
            assert (c2_dir / "TesmioLoader" / "build" / "plugins" / "republicmp_updater.ini").is_file()
            assert not (c2_dir / "RepublicMP_Diagnostics.log").exists()
            assert _is_win32_reparse_dir(c2_dir / "media_soviet" / "buildings")
            assert (c2_dir / "media_soviet" / "buildings" / "depot.ini").is_file()
            assert (c2_dir / "media_soviet" / "save").is_dir()
            assert not _is_win32_reparse_dir(c2_dir / "media_soviet" / "save")
            assert not (c2_dir / "media_soviet" / "save" / "coop_client_backup").exists()
        finally:
            for jp in (c2_dir / "media_soviet" / "buildings", c1_dir / "media_soviet" / "buildings"):
                if _is_win32_reparse_dir(jp):
                    os.rmdir(jp)

    # 3-way (HOST + CLI1 + CLI2) admission, conflict-clean, parity, save-delta, net-bulk, and shutdown gates
    st3 = SmokeState(expected_clients=2)
    line_h = (
        f"[INIT   ] {CONFLICT_CLEAN_MARKER}\n"
        "State=HOST_IN_GAME\n"
        "[SAVE_DELTA] host: used=0 raw=10000000 archive=3000000 reused=0 files=40 (skipped=0 patched=0 full=40) aborts80=0 blkStream=0 packMs=200 reason=cold_join\n"
        "[NET_BULK] dir=SEND transport=TCP bytes=3000000 ms=40 mbps=75.00 window=8388608 peakInFlight=3000000 winWaits=0(0ms) acks=8 chunks=48 ok=1 err=none\n"
        "[NET_BULK] dir=SEND transport=TCP bytes=3000000 ms=42 mbps=71.43 window=8388608 peakInFlight=3000000 winWaits=0(0ms) acks=8 chunks=48 ok=1 err=none\n"
        "[SMOKE_PARITY] tag=BASELINE role=HOST tick=120 all=AABBCCDD11223344 bld=50 con=0 veh=12 cit=900 lines=2 loans=0 net=1122334455667788 rub=500000 usd=200000\n"
    )
    line_cli_ok = (
        f"[INIT   ] {CONFLICT_CLEAN_MARKER}\n"
        "State=CLIENT_IN_GAME\n"
        "[SAVE_DELTA] client: used=0 verified=1 raw=10000000 archive=3000000 reused=0 files=40 (skipped=0 patched=0 full=40) applyMs=90 err=none failFile=[]\n"
        "[NET_BULK] dir=RECV transport=TCP bytes=3000000 ms=41 mbps=73.17 window=8388608 peakInFlight=0 winWaits=0(0ms) acks=8 chunks=48 ok=1 err=none\n"
        "[SMOKE_PARITY] tag=BASELINE role=CLIENT tick=120 all=AABBCCDD11223344 bld=50 con=0 veh=12 cit=900 lines=2 loans=0 net=1122334455667788 rub=500000 usd=200000\n"
    )
    assert process_log_chunk(st3, "HOST_DIAG", "HOST", line_h, True) is None
    assert process_log_chunk(st3, "CLI1_DIAG", "CLI1", line_cli_ok, True) is None
    # CLI2 not yet reported -> not all in game, conflict clean missing CLI2, BASELINE parity not yet verified!
    assert not st3.client_in_game
    err_cc_partial = evaluate_conflict_clean_gate(st3)
    assert err_cc_partial is not None and "CLI2" in err_cc_partial
    assert "BASELINE" not in st3.parity_verified_tags

    assert process_log_chunk(st3, "CLI2_DIAG", "CLI2", line_cli_ok, True) is None
    assert st3.client_in_game and st3.clients_in_game == {"CLI1": True, "CLI2": True}
    assert evaluate_conflict_clean_gate(st3) is None
    assert "BASELINE" in st3.parity_verified_tags

    d_fails, d_sum = evaluate_save_delta_gate(st3, expected_warm_count=0, cold_first_join=True)
    assert not d_fails and "Status=PASS" in d_sum, (d_fails, d_sum)
    b_fails, b_sum = evaluate_net_bulk_gate(st3, expected_transfers=1)
    assert not b_fails and "Status=PASS" in b_sum, (b_fails, b_sum)

    # CLI2 parity divergence from HOST+CLI1 must fail immediately naming CLI2
    st3_bad = SmokeState(expected_clients=2)
    assert process_log_chunk(st3_bad, "HOST_DIAG", "HOST", line_h, True) is None
    assert process_log_chunk(st3_bad, "CLI1_DIAG", "CLI1", line_cli_ok, True) is None
    bad_cli2 = line_cli_ok.replace("veh=12", "veh=13")
    par_err = process_log_chunk(st3_bad, "CLI2_DIAG", "CLI2", bad_cli2, True)
    assert par_err is not None and "CLI2" in par_err and "veh(HOST=12 vs CLI2=13)" in par_err

    # 3-way shutdown evaluation
    assert evaluate_shutdown_result(
        {"CLI1": (0, False), "CLI2": (0, False), "HOST": (0, False)},
        [],
        {"HOST_DIAG": "", "CLI1_DIAG": "", "CLI2_DIAG": ""},
    ) is None
    sh_err = evaluate_shutdown_result(
        {"CLI1": (0, False), "CLI2": (1, False), "HOST": (0, False)},
        [],
        {"HOST_DIAG": "", "CLI1_DIAG": "", "CLI2_DIAG": ""},
    )
    assert sh_err is not None and "[CLI2] non-zero exit code" in sh_err


def apply_profile_cli_defaults(args: argparse.Namespace, argv_list: Sequence[str]) -> None:
    has_explicit_profile = any(a == "--profile" or a.startswith("--profile=") for a in argv_list)
    has_explicit_ticks = any(a == "--ticks" or a.startswith("--ticks=") for a in argv_list)
    has_explicit_timeout = any(a == "--timeout" or a.startswith("--timeout=") for a in argv_list)

    if args.frontline_e2e:
        if not has_explicit_profile:
            args.profile = "lifecycle"
        args.resync = True
        args.strict_actions = True
        if not has_explicit_ticks and args.ticks < 590:
            args.ticks = 590
        if not has_explicit_timeout and args.timeout < 480:
            args.timeout = 480

    if args.resync_count > 1 and not args.resync:
        args.resync = True

    if args.profile == "one_state":
        min_ticks = 990 if args.resync else 900
        if not has_explicit_ticks and args.ticks < min_ticks:
            args.ticks = min_ticks
        if not has_explicit_timeout and args.timeout < 420:
            args.timeout = 420
    elif args.profile == "full":
        min_ticks = 1280 if args.resync else 1185
        if not has_explicit_ticks and args.ticks < min_ticks:
            args.ticks = min_ticks
        if not has_explicit_timeout and args.timeout < 540:
            args.timeout = 540


def _self_test_profile_cli_defaults() -> None:
    parser = build_parser()

    def parse_with_defaults(raw_argv: List[str]) -> argparse.Namespace:
        ns = parser.parse_args(raw_argv)
        apply_profile_cli_defaults(ns, raw_argv)
        return ns

    a_quick = parse_with_defaults(["--profile", "quick"])
    assert a_quick.ticks == 360 and a_quick.timeout == 240

    a_os = parse_with_defaults(["--profile", "one_state", "--mode", "0", "--actions", "--strict-actions"])
    assert a_os.ticks == 900 and a_os.timeout == 420

    a_os_resync = parse_with_defaults(["--profile=one_state", "--resync"])
    assert a_os_resync.ticks == 990 and a_os_resync.timeout == 420

    a_full = parse_with_defaults(["--profile", "full", "--mode", "1", "--actions", "--strict-actions"])
    assert a_full.ticks == 1185 and a_full.timeout == 540

    a_full_resync = parse_with_defaults(["--profile=full", "--resync"])
    assert a_full_resync.ticks == 1280 and a_full_resync.timeout == 540

    a_fl = parse_with_defaults(["--frontline-e2e"])
    assert a_fl.profile == "lifecycle" and a_fl.resync and a_fl.strict_actions
    assert a_fl.ticks == 590 and a_fl.timeout == 480

    a_exp_space = parse_with_defaults(["--profile", "full", "--ticks", "400", "--timeout", "180"])
    assert a_exp_space.ticks == 400 and a_exp_space.timeout == 180

    a_exp_eq = parse_with_defaults(["--profile=one_state", "--resync", "--ticks=400", "--timeout=180"])
    assert a_exp_eq.ticks == 400 and a_exp_eq.timeout == 180


def run_self_test() -> int:
    buf = io.StringIO()
    with contextlib.redirect_stdout(buf):
        _self_test_forbidden_and_act()
        _self_test_parity_and_profiles()
        _self_test_delta_perf_and_shutdown()
        _self_test_v1818_gates()
        _self_test_lockstep_net_and_prev_crash_gates()
        _self_test_minimized_mode()
        _self_test_resolve_auto_heavy()
        _self_test_dll_plugin_sync_probe()
        _self_test_frontline_e2e()
        _self_test_dual_testbed_workshop_bridge()
        _self_test_border_orient_override()
        _self_test_multi_client_harness()
        _self_test_profile_cli_defaults()
    print("[SELF-TEST] run_live_smoke.py: all regex, delta, perf, parity, lockstep_net, prev_crash, minimized, save-filter & shutdown gate checks PASSED.", flush=True)
    return 0


def main(argv: Optional[List[str]] = None) -> int:
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass

    argv_list = list(sys.argv[1:] if argv is None else argv)
    args = build_parser().parse_args(argv_list)
    if args.self_test:
        return run_self_test()

    cli_err = validate_cli_args(args)
    if cli_err is not None:
        print(f"[FAIL] Invalid CLI arguments: {cli_err}", flush=True)
        return 2

    apply_profile_cli_defaults(args, argv_list)

    actions_enabled = bool(args.actions or args.resync or args.frontline_e2e or args.profile != "quick")
    minimize_windows = bool(args.minimize and not args.foreground_ui)
    effective_seed = args.seed if args.seed > 0 else (int(time.time()) & 0x7FFFFFFF)
    expected_warm_count = (args.resync_count if args.resync else 0) + (1 if args.reconnect_at > 0 else 0)
    cold_first_join = not args.keep_client_backup

    repo_root = Path(__file__).resolve().parent.parent
    host_dir = repo_root / "local" / "test-host"
    client_dir = repo_root / "local" / "test-client"
    extra_client_dirs: List[Path] = [
        repo_root / "local" / f"test-client-{idx}"
        for idx in range(2, args.clients + 1)
    ]
    all_client_dirs: List[Path] = [client_dir, *extra_client_dirs]
    cli_roles = client_roles_for_count(args.clients)

    existing = check_no_existing_soviet64(wait_seconds=5.0)
    if existing:
        print(f"[FAIL] SOVIET64.exe is already running: {existing}", flush=True)
        return 1

    for idx, extra_cdir in enumerate(extra_client_dirs, 2):
        provision_extra_client_testbed(repo_root, client_dir, extra_cdir, client_idx=idx)

    normalize_coop_save_bank(host_dir, clear_client_backup=False)
    for cdir in all_client_dirs:
        normalize_coop_save_bank(cdir, clear_client_backup=cold_first_join)

    cleanup_stale_conflict_probe_dlls(host_dir / "plugins")
    if not args.conflict_probe:
        cleanup_stale_conflict_probe_dlls(*(cdir / "plugins" for cdir in all_client_dirs))
    cleanup_stale_test_probe_artifacts(host_dir, *all_client_dirs)

    if not args.no_sync:
        sync_testbed_binaries(repo_root, host_dir, client_dir, *extra_client_dirs)

    eff_save_mode = 0 if (args.clients > 1 and args.mode is None) else args.mode
    src_save_name, src_save_dir = resolve_smoke_save(host_dir, args.save, actions_enabled)
    ephemeral_dir: Optional[Path] = None
    launch_save_name = src_save_name
    if (actions_enabled or eff_save_mode is not None or args.border_orient is not None or args.save) and not args.no_ephemeral_copy:
        ephemeral_dir = prepare_ephemeral_save_copy(host_dir, src_save_dir, eff_save_mode, args.border_orient)
        launch_save_name = ephemeral_dir.name
    csv_path = resolve_csv_path(repo_root, args.report_csv, actions_enabled, args.ticks)
    print(
        f"[INFO] Selected save: [{src_save_name}] (launch={launch_save_name}) | Clients={args.clients} | Profile={args.profile} | "
        f"Mode={eff_save_mode if eff_save_mode is not None else 'save'} | "
        f"BorderOrient={args.border_orient if args.border_orient is not None else 'save'} | Seed={effective_seed} | "
        f"Poison={int(args.poison)} | RealInput={int(args.real_input)} | FgUI={int(args.foreground_ui)} | "
        f"Minimize={int(minimize_windows)} | "
        f"LAN={int(args.lan_discovery)} | ReconnectAt={args.reconnect_at} | "
        f"Resync={int(args.resync)}x{args.resync_count if args.resync else 0} | Target=+{args.ticks} | Timeout={args.timeout}s",
        flush=True,
    )
    if csv_path is not None:
        print(f"[INFO] Soak CSV telemetry: {csv_path}", flush=True)

    cleanup_stale_crash_markers(host_dir, *all_client_dirs)

    logs: Dict[str, Path] = {
        "HOST_DIAG": host_dir / "RepublicMP_Diagnostics.log",
        "HOST_LOAD": resolve_loader_log_path(host_dir),
    }
    if args.clients == 1:
        logs["CLI_DIAG"] = client_dir / "RepublicMP_Diagnostics.log"
        logs["CLI_LOAD"] = resolve_loader_log_path(client_dir)
    else:
        for idx, cdir in enumerate(all_client_dirs, 1):
            logs[f"CLI{idx}_DIAG"] = cdir / "RepublicMP_Diagnostics.log"
            logs[f"CLI{idx}_LOAD"] = resolve_loader_log_path(cdir)
    for p in logs.values():
        pre_rec = p.with_name(p.name + ".pre_reconnect")
        if pre_rec.is_file():
            try:
                pre_rec.unlink()
            except OSError:
                pass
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
    if eff_save_mode is not None:
        host_env["REPUBLICMP_AUTO_MODE"] = str(eff_save_mode)
    if args.clients >= 2:
        host_env["REPUBLICMP_AUTO_EXPECTED_CLIENTS"] = str(args.clients)
    if args.border_orient is not None:
        host_env["REPUBLICMP_AUTO_BORDER_ORIENT"] = str(args.border_orient)
    if args.pack_mode is not None:
        host_env["REPUBLICMP_AUTO_PACK_MODE"] = str(args.pack_mode)
        client_env["REPUBLICMP_AUTO_PACK_MODE"] = str(args.pack_mode)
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
    if args.dll_plugin_sync_probe:
        host_env["REPUBLICMP_SMOKE_DLL_PROBE"] = "1"
        client_env["REPUBLICMP_SMOKE_DLL_PROBE"] = "1"
    if args.frontline_e2e:
        host_env["REPUBLICMP_SMOKE_FRONTLINE"] = "1"
        client_env["REPUBLICMP_SMOKE_FRONTLINE"] = "1"

    t0 = time.monotonic()
    host_pi: Optional[PROCESS_INFORMATION] = None
    client_pis: List[Optional[PROCESS_INFORMATION]] = [None] * args.clients
    state = SmokeState(expected_clients=args.clients, last_speed=args.speed, last_progress_time=t0)
    input_driver: Optional[RealInputDriver] = None
    if args.real_input or args.foreground_ui:
        input_driver = RealInputDriver(state, effective_seed, args.foreground_ui)
    min_watcher: Optional[MinimizedWindowWatcher] = None
    if minimize_windows:
        min_watcher = MinimizedWindowWatcher()
        min_watcher.start()
    last_sample_time = t0
    failure_reason: Optional[str] = None
    dump_diag_tails = False

    def _active_client_pids() -> List[Optional[int]]:
        return [pi.dwProcessId if pi is not None else None for pi in client_pis]

    tesmio_dir = Path(__file__).resolve().parent
    if args.conflict_probe:
        stage_ctx: Any = stage_conflict_probe_dlls(client_dir / "plugins")
    elif args.dll_plugin_sync_probe:
        stage_ctx = stage_dll_plugin_sync_probe(tesmio_dir, host_dir, client_dir)
    elif args.frontline_e2e:
        stage_ctx = stage_frontline_e2e(tesmio_dir, host_dir, client_dir)
    else:
        stage_ctx = contextlib.nullcontext()
    ws_bridge_ctx: Any = (
        contextlib.nullcontext()
        if args.frontline_e2e
        else stage_dual_testbed_workshop_bridge(host_dir, client_dir, *extra_client_dirs)
    )
    with ws_bridge_ctx, stage_ctx:
        try:
            show_cmd = window_show_command(minimize_windows)
            host_pi = launch_game_process(host_dir / "SOVIET64.exe", host_dir, host_env, show_cmd=show_cmd)
            if min_watcher is not None:
                min_watcher.set_pids(host_pi.dwProcessId, *_active_client_pids())
            time.sleep(1.5)
            for idx, cdir in enumerate(all_client_dirs):
                c_env = dict(client_env)
                c_cli_args: Tuple[str, ...] = ()
                c_show_cmd = show_cmd
                if args.clients >= 2:
                    c_env["REPUBLICMP_CLIENT_IDX"] = str(idx + 1)
                    c_cli_args = (f"--mp-client={idx + 1}",)
                    c_show_cmd = SW_SHOWMINNOACTIVE
                client_pis[idx] = launch_game_process(
                    cdir / "SOVIET64.exe", cdir, c_env, show_cmd=c_show_cmd, extra_cli_args=c_cli_args
                )
                if min_watcher is not None:
                    min_watcher.set_pids(host_pi.dwProcessId, *_active_client_pids())
                if idx + 1 < len(all_client_dirs):
                    time.sleep(0.75)
            if args.clients == 1 and client_pis[0] is not None:
                print(f"[PROC] Launched HOST pid={host_pi.dwProcessId} and CLIENT pid={client_pis[0].dwProcessId}", flush=True)
            else:
                cli_pid_str = ", ".join(
                    f"{cli_roles[i]}={pi.dwProcessId if pi is not None else 'n/a'}"
                    for i, pi in enumerate(client_pis)
                )
                print(f"[PROC] Launched HOST pid={host_pi.dwProcessId} and Clients [{cli_pid_str}]", flush=True)
            if input_driver is not None:
                input_driver.set_pids(host_pi.dwProcessId, *_active_client_pids())
                input_driver.start()
            deadline = t0 + float(args.timeout)
            while time.monotonic() < deadline:
                h_rc = get_process_exit_code(host_pi.hProcess)
                if h_rc is not None:
                    failure_reason = f"HOST exited prematurely with code {h_rc}"
                    break
                for idx, c_pi in enumerate(client_pis):
                    c_rc = get_process_exit_code(c_pi.hProcess) if c_pi is not None else None
                    if c_rc is not None and not (idx == 0 and state.reconnect_in_progress):
                        failure_reason = f"{cli_roles[idx]} exited prematurely with code {c_rc}"
                        break
                if failure_reason:
                    break

                for d, role in [(host_dir, "HOST"), *zip(all_client_dirs, cli_roles)]:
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

                    role = _role_for_log_key(key, args.clients)
                    err = process_log_chunk(
                        state, key, role, complete, args.strict_actions,
                        allow_conflict=(args.conflict_probe and role != "HOST"),
                    )
                    if err:
                        failure_reason = err
                        break
                if failure_reason:
                    break

                now_mono = time.monotonic()
                if state.host_in_game and state.client_in_game and not state.base_stats_captured and client_pis[0] is not None:
                    state.base_stats_captured = True
                    state.in_game_t0 = now_mono
                    state.join_elapsed_s = now_mono - t0
                    state.last_progress_time = now_mono
                    last_sample_time = now_mono
                    state.host_base = sample_process_stats(host_pi.hProcess)
                    state.client_base = sample_process_stats(client_pis[0].hProcess)
                    for idx, c_pi in enumerate(client_pis):
                        if c_pi is not None:
                            state.clients_base[cli_roles[idx]] = sample_process_stats(c_pi.hProcess)
                    if state.start_tick is None:
                        state.start_tick = state.max_host_tick
                    print(
                        f"[JOIN] Host & {args.clients} Client(s) IN_GAME in {state.join_elapsed_s:.1f}s "
                        f"(startTick={state.start_tick}, hostHandles={_fmt_stat_int(state.host_base[0])}, "
                        f"cliHandles={_fmt_stat_int(state.client_base[0])})",
                        flush=True,
                    )
                    if csv_writer is not None and csv_file is not None:
                        write_csv_sample(csv_writer, csv_file, state.join_elapsed_s, state, state.host_base, state.client_base)

                if (
                    args.reconnect_at > 0
                    and args.clients == 1
                    and state.base_stats_captured
                    and not state.reconnect_done
                    and not state.reconnect_in_progress
                    and not state.resync_in_progress
                    and state.cumulative_ticks() >= args.reconnect_at
                    and client_pis[0] is not None
                ):
                    print(f"[RECONNECT] Dropping CLIENT at cumTick={state.cumulative_ticks()} ...", flush=True)
                    state.reconnect_in_progress = True
                    state.client_in_game = False
                    state.clients_in_game["CLIENT"] = False
                    state.client_conflict_clean_seen = False
                    state.clients_conflict_clean_seen["CLIENT"] = False
                    if input_driver is not None:
                        input_driver.set_pids(host_pi.dwProcessId, None)
                    if min_watcher is not None:
                        min_watcher.set_pids(host_pi.dwProcessId, None)
                    new_cli_pi, reconn_err = perform_client_reconnect(
                        client_dir, client_pis[0], client_env, logs, offsets, partials, minimize=minimize_windows
                    )
                    client_pis[0] = new_cli_pi
                    if reconn_err or client_pis[0] is None:
                        failure_reason = reconn_err or "Reconnect failed to relaunch CLIENT"
                        break
                    if min_watcher is not None:
                        min_watcher.set_pids(host_pi.dwProcessId, client_pis[0].dwProcessId)
                    if input_driver is not None:
                        input_driver.set_pids(host_pi.dwProcessId, client_pis[0].dwProcessId)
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
                    and all(pi is not None for pi in client_pis)
                    and state.in_game_t0 is not None
                    and (now_mono - state.in_game_t0) >= 60.0
                ):
                    state.warmed_host = sample_process_stats(host_pi.hProcess)
                    assert client_pis[0] is not None
                    state.warmed_client = sample_process_stats(client_pis[0].hProcess)
                    for idx, c_pi in enumerate(client_pis):
                        if c_pi is not None:
                            state.warmed_clients[cli_roles[idx]] = sample_process_stats(c_pi.hProcess)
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
                    and all(pi is not None for pi in client_pis)
                    and args.sample_interval > 0.0
                    and (now_mono - last_sample_time) >= args.sample_interval
                ):
                    last_sample_time = now_mono
                    assert client_pis[0] is not None
                    h_cur = state.warmed_host if just_warmed else sample_process_stats(host_pi.hProcess)
                    c_cur = state.warmed_client if just_warmed else sample_process_stats(client_pis[0].hProcess)
                    if csv_writer is not None and csv_file is not None:
                        write_csv_sample(csv_writer, csv_file, now_mono - t0, state, h_cur, c_cur)
                    if state.warmed_captured and not just_warmed:
                        leak = check_all_leaks(state, h_cur, c_cur, args.max_handle_drift, args.max_ram_drift_mb)
                        if not leak and args.clients >= 2:
                            for idx in range(1, args.clients):
                                c_pi_x = client_pis[idx]
                                r_x = cli_roles[idx]
                                if c_pi_x is not None and r_x in state.warmed_clients:
                                    leak = _check_role_leak(
                                        r_x,
                                        sample_process_stats(c_pi_x.hProcess),
                                        state.warmed_clients[r_x],
                                        args.max_handle_drift,
                                        args.max_ram_drift_mb,
                                    )
                                    if leak:
                                        break
                        if leak:
                            failure_reason = leak
                            break

                if all_completion_criteria_met(state, args, actions_enabled) and all(pi is not None for pi in client_pis):
                    assert client_pis[0] is not None
                    state.host_end = sample_process_stats(host_pi.hProcess)
                    state.client_end = sample_process_stats(client_pis[0].hProcess)
                    for idx, c_pi in enumerate(client_pis):
                        if c_pi is not None:
                            state.clients_end[cli_roles[idx]] = sample_process_stats(c_pi.hProcess)
                    if csv_writer is not None and csv_file is not None:
                        write_csv_sample(csv_writer, csv_file, now_mono - t0, state, state.host_end, state.client_end)
                    leak = check_all_leaks(state, state.host_end, state.client_end, args.max_handle_drift, args.max_ram_drift_mb)
                    if leak:
                        failure_reason = leak
                        break
                    in_game_s = (now_mono - state.in_game_t0) if state.in_game_t0 is not None else 0.0
                    perf_failures, _perf_summary = evaluate_perf_gates(state, in_game_s=in_game_s)
                    if args.strict_perf and perf_failures:
                        failure_reason = "[PERF_GATES] " + "; ".join(perf_failures)
                        dump_diag_tails = True
                        break
                    delta_failures, _delta_summary = evaluate_delta_gate(
                        state,
                        expected_warm_count=expected_warm_count,
                        cold_first_join=cold_first_join,
                        is_chaos=(args.profile == "chaos"),
                        is_full_gen0=(args.profile == "full"),
                        is_one_state_gen0=(args.profile == "one_state"),
                    )
                    if delta_failures:
                        failure_reason = "[SAVE_DELTA_GATE] " + "; ".join(delta_failures)
                        dump_diag_tails = True
                        break
                    bulk_failures, _bulk_summary = evaluate_net_bulk_gate(
                        state, expected_transfers=1 + max(0, expected_warm_count)
                    )
                    if bulk_failures:
                        failure_reason = "[NET_BULK_GATE] " + "; ".join(bulk_failures)
                        dump_diag_tails = True
                        break
                    lockstep_net_failures, _lockstep_net_summary = evaluate_lockstep_net_gate(
                        state, expect_disconnect=(args.reconnect_at > 0)
                    )
                    if lockstep_net_failures:
                        failure_reason = "[LOCKSTEP_NET_GATE] " + "; ".join(lockstep_net_failures)
                        dump_diag_tails = True
                        break
                    prev_crash_failures, _prev_crash_summary = evaluate_prev_crash_dedup_gate(state)
                    if prev_crash_failures:
                        failure_reason = "[PREV_CRASH_DEDUP_GATE] " + "; ".join(prev_crash_failures)
                        dump_diag_tails = True
                        break
                    conflict_err = evaluate_conflict_clean_gate(state, allow_client_conflict=args.conflict_probe)
                    if conflict_err:
                        failure_reason = conflict_err
                        dump_diag_tails = True
                        break

                    def _read_diag_combined(p: Path) -> str:
                        parts: List[str] = []
                        pre = p.with_name(p.name + ".pre_reconnect")
                        if pre.is_file():
                            parts.append(pre.read_text(encoding="utf-8", errors="replace"))
                        if p.is_file():
                            parts.append(p.read_text(encoding="utf-8", errors="replace"))
                        return "\n".join(parts)

                    host_diag_txt = _read_diag_combined(logs["HOST_DIAG"])
                    host_tl_txt = logs["HOST_LOAD"].read_text(encoding="utf-8", errors="replace") if logs["HOST_LOAD"].is_file() else ""
                    first_cli_diag_key = "CLI_DIAG" if args.clients == 1 else "CLI1_DIAG"
                    first_cli_load_key = "CLI_LOAD" if args.clients == 1 else "CLI1_LOAD"
                    cli_diag_txt = _read_diag_combined(logs[first_cli_diag_key])
                    cli_tl_txt = _read_diag_combined(logs[first_cli_load_key])
                    cli_disk_ini_txt = ""
                    cli_has_srwar_ini = False
                    host_srwar_txt = ""
                    cli_srwar_txt = ""
                    if args.dll_plugin_sync_probe:
                        cli_ini_p = client_dir / "plugins" / "coop_probe.ini"
                        if cli_ini_p.is_file():
                            cli_disk_ini_txt = cli_ini_p.read_text(encoding="utf-8", errors="replace")
                    elif args.frontline_e2e:
                        cli_ini_p = client_dir / "FrontlineLoader" / "plugins" / "FrontlineResources.ini"
                        if cli_ini_p.is_file():
                            cli_disk_ini_txt = cli_ini_p.read_text(encoding="utf-8", errors="replace")
                        cli_has_srwar_ini = find_client_synced_srwar_ini(client_dir) is not None
                        h_sr_p = host_dir / "SRWar.log"
                        c_sr_p = client_dir / "SRWar.log"
                        if h_sr_p.is_file():
                            host_srwar_txt = h_sr_p.read_text(encoding="utf-8", errors="replace")
                        if c_sr_p.is_file():
                            cli_srwar_txt = c_sr_p.read_text(encoding="utf-8", errors="replace")
                    marker_failures = evaluate_v1818_markers(
                        args.profile,
                        args.conflict_probe,
                        host_diag_txt,
                        cli_diag_txt,
                        cli_tl_txt,
                        require_state_hash=(args.ticks >= 60 or args.profile in ("full", "one_state")),
                        host_tl=host_tl_txt,
                        resync=args.resync,
                        reconnect_enabled=(args.reconnect_at > 0),
                        dll_plugin_sync_probe=args.dll_plugin_sync_probe,
                        client_disk_ini_text=cli_disk_ini_txt,
                        frontline_e2e=args.frontline_e2e,
                        client_has_synced_srwar_ini=cli_has_srwar_ini,
                        host_srwar_log=host_srwar_txt,
                        client_srwar_log=cli_srwar_txt,
                    )
                    if marker_failures:
                        failure_reason = "[V1818_MARKERS] " + "; ".join(marker_failures)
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
                    eff_mode = state.runtime_mode if state.runtime_mode is not None else args.mode
                    req_steps = required_steps_for_profile(
                        args.profile, args.resync, args.lan_discovery, args.reconnect_at > 0, eff_mode,
                        args.dll_plugin_sync_probe, args.frontline_e2e,
                    )
                    req_tags = required_parity_tags_for_profile(
                        args.profile, args.resync, args.resync_count, args.reconnect_at > 0,
                        args.dll_plugin_sync_probe, args.frontline_e2e,
                    )
                    missing_acts = [f"{s}({r})" for s, r in req_steps if state.act_states.get((s, r)) != "VERIFIED"]
                    missing_parity = [t for t in req_tags if t not in state.parity_verified_tags]
                failure_reason = (
                    f"Timed out after {args.timeout}s "
                    f"(hostInGame={state.host_in_game}, clientInGame={state.client_in_game}, "
                    f"mode={state.runtime_mode}, cumTicks={state.cumulative_ticks()}, startTick={state.start_tick}, "
                    f"maxHostTick={state.max_host_tick}, matchedTick={state.max_matched_tick}, "
                    f"resyncs={state.resync_completed_count}/{args.resync_count if args.resync else 0}, "
                    f"reconnDone={state.reconnect_done}, pendingActs={pending_acts}, "
                    f"missingActs={missing_acts}, missingParity={missing_parity})"
                )
                dump_diag_tails = True
        finally:
            if min_watcher is not None:
                min_watcher.stop()
            if input_driver is not None:
                input_driver.stop()
            if csv_file is not None:
                csv_file.close()
            for c_pi in client_pis:
                if c_pi is not None:
                    post_wm_close_to_pid(c_pi.dwProcessId)
            if host_pi is not None:
                post_wm_close_to_pid(host_pi.dwProcessId)
            close_deadline = time.monotonic() + 20.0
            shutdown_results: Dict[str, Tuple[Optional[int], bool]] = {}
            shutdown_targets: List[Tuple[str, Optional[PROCESS_INFORMATION]]] = [
                *zip(cli_roles, client_pis),
                ("HOST", host_pi),
            ]
            for label, pi in shutdown_targets:
                if pi is None:
                    continue
                rc_found: Optional[int] = None
                timed_out = False
                while time.monotonic() < close_deadline:
                    rc = get_process_exit_code(pi.hProcess)
                    if rc is not None:
                        kernel32.WaitForSingleObject(pi.hProcess, 5000)
                        rc_found = rc
                        if rc == 0:
                            print(f"[EXIT] {label} pid={pi.dwProcessId} closed cleanly (rc=0)", flush=True)
                        else:
                            print(f"[EXIT] {label} pid={pi.dwProcessId} exited with error (rc={rc}, 0x{rc & 0xFFFFFFFF:08X})", flush=True)
                        break
                    time.sleep(0.25)
                else:
                    timed_out = True
                    kernel32.TerminateProcess(pi.hProcess, 1)
                    print(f"[WARN] {label} pid={pi.dwProcessId} did not exit cleanly within 20s after WM_CLOSE; terminated", flush=True)
                shutdown_results[label] = (rc_found, timed_out)
                kernel32.CloseHandle(pi.hProcess)

            drained_texts: Dict[str, str] = {}
            for key, path in logs.items():
                chunk, offsets[key] = read_appended_text(path, offsets[key])
                drained_texts[key] = partials[key] + chunk
                partials[key] = ""
            post_exit_crash_roles = [
                role for d, role in [(host_dir, "HOST"), *zip(all_client_dirs, cli_roles)]
                if (d / "RepublicMP_LastCrash.log").is_file()
            ]
            shutdown_err = evaluate_shutdown_result(
                shutdown_results, post_exit_crash_roles, drained_texts, timeout_s=20.0,
                allow_client_conflict=args.conflict_probe,
            )
            if shutdown_err:
                if failure_reason:
                    failure_reason = f"{failure_reason} | Shutdown: {shutdown_err}"
                else:
                    failure_reason = f"[SHUTDOWN] {shutdown_err}"

            final_in_game_s = (time.monotonic() - state.in_game_t0) if state.in_game_t0 is not None else 0.0
            _, perf_summary = evaluate_perf_gates(state, in_game_s=final_in_game_s)
            _, delta_summary = evaluate_delta_gate(
                state,
                expected_warm_count=expected_warm_count,
                cold_first_join=cold_first_join,
                is_chaos=(args.profile == "chaos"),
                is_full_gen0=(args.profile == "full"),
                is_one_state_gen0=(args.profile == "one_state"),
            )
            _, bulk_summary = evaluate_net_bulk_gate(
                state, expected_transfers=1 + max(0, expected_warm_count)
            )
            _, lockstep_net_summary = evaluate_lockstep_net_gate(
                state, expect_disconnect=(args.reconnect_at > 0)
            )
            _, prev_crash_summary = evaluate_prev_crash_dedup_gate(state)
            if failure_reason:
                dump_diag_tails = True
                archive_failure_bundle(
                    repo_root,
                    host_dir,
                    client_dir,
                    csv_path,
                    argv_list,
                    effective_seed,
                    failure_reason,
                    state=state,
                    perf_summary=perf_summary,
                    delta_summary=delta_summary,
                    lockstep_net_summary=lockstep_net_summary,
                    prev_crash_summary=prev_crash_summary,
                )
            if args.frontline_e2e:
                try:
                    archive_frontline_e2e_artifacts(repo_root, host_dir, client_dir, csv_path)
                except Exception as exc:
                    print(f"[WARN] Failed to archive Frontline E2E artifacts: {exc}", flush=True)
            if ephemeral_dir is not None and ephemeral_dir.exists():
                shutil.rmtree(ephemeral_dir, ignore_errors=True)

    if dump_diag_tails:
        print_diag_tail(logs["HOST_DIAG"], "HOST_DIAG", 40)
        for diag_k in sorted(k for k in logs if _is_client_diag_key(k)):
            print_diag_tail(logs[diag_k], diag_k, 40)

    if failure_reason:
        print(f"[FAIL] Live smoke test failed: {failure_reason}", flush=True)
        print_act_summary(state.act_states)
        print(f"[PERF_GATES] {perf_summary}", flush=True)
        print(f"[SAVE_DELTA_GATE] {delta_summary}", flush=True)
        print(f"[NET_BULK_GATE] {bulk_summary}", flush=True)
        print(f"[LOCKSTEP_NET_GATE] {lockstep_net_summary}", flush=True)
        print(f"[PREV_CRASH_DEDUP_GATE] {prev_crash_summary}", flush=True)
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
    print(f"[SAVE_DELTA_GATE] {delta_summary}", flush=True)
    print(f"[NET_BULK_GATE] {bulk_summary}", flush=True)
    print(f"[LOCKSTEP_NET_GATE] {lockstep_net_summary}", flush=True)
    print(f"[PREV_CRASH_DEDUP_GATE] {prev_crash_summary}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
