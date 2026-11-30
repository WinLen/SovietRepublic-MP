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
import re
import shutil
import subprocess
import sys
import threading
import time
from pathlib import Path
from typing import Any, Dict, List, Optional, TextIO, Tuple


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
DESKTOP_WM_CLOSE_ACCESS = 0x00C1  # DESKTOP_READOBJECTS | DESKTOP_ENUMERATE | DESKTOP_WRITEOBJECTS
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


def post_wm_close_to_pid(pid: int) -> int:
    sent = 0

    def enum_on_current_desktop() -> int:
        count = 0

        def cb(hwnd: int, _lparam: int) -> bool:
            nonlocal count
            win_pid = wintypes.DWORD(0)
            user32.GetWindowThreadProcessId(hwnd, ctypes.byref(win_pid))
            if win_pid.value == pid and (user32.IsWindowVisible(hwnd) or user32.IsIconic(hwnd)):
                user32.PostMessageW(hwnd, WM_CLOSE, 0, 0)
                count += 1
            return True

        cb_ref = WNDENUMPROC(cb)
        user32.EnumWindows(cb_ref, 0)
        return count

    def worker() -> None:
        nonlocal sent
        h_desk = user32.OpenDesktopW("Default", 0, False, DESKTOP_WM_CLOSE_ACCESS)
        if h_desk:
            try:
                user32.SetThreadDesktop(h_desk)
                sent = enum_on_current_desktop()
            finally:
                user32.CloseDesktop(h_desk)
        else:
            sent = enum_on_current_desktop()

    t = threading.Thread(target=worker, daemon=True)
    t.start()
    t.join(timeout=5.0)
    return sent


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


def resolve_smoke_save(host_dir: Path, explicit: Optional[str], actions_enabled: bool = False) -> str:
    save_coop = host_dir / "media_soviet" / "save_coop"
    if explicit:
        if not (save_coop / explicit).is_dir():
            raise FileNotFoundError(f"Requested smoke save not found: {save_coop / explicit}")
        return explicit
    preferred_order = (
        ("coop_e2e_master", "coop_2states_2026-10-30_11-37-44", "coop_smoke_test", "coop_autosave")
        if actions_enabled
        else ("coop_smoke_test", "coop_autosave")
    )
    for preferred in preferred_order:
        if (save_coop / preferred).is_dir():
            return preferred
    dirs = [d for d in save_coop.iterdir() if d.is_dir() and d.name != "_e2e_run_tmp"] if save_coop.is_dir() else []
    if not dirs:
        raise FileNotFoundError(f"No co-op saves found in {save_coop}")
    dirs.sort(key=lambda d: d.stat().st_mtime, reverse=True)
    return dirs[0].name


def prepare_ephemeral_save_copy(host_dir: Path, src_save: str, mode_override: Optional[int]) -> Path:
    save_coop = host_dir / "media_soviet" / "save_coop"
    src_dir = save_coop / src_save
    dst_dir = save_coop / "_e2e_run_tmp"
    if dst_dir.exists():
        shutil.rmtree(dst_dir, ignore_errors=True)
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
STATE_RE = re.compile(r"\bState=([A-Z0-9_]+)")
SMOKE_DISC_RE = re.compile(r"\[SMOKE_DISCOVERY\]\s*(.*)")
SMOKE_ACT_RE = re.compile(
    r"\[SMOKE_ACT\]\s*step=(\S+)\s+role=(\S+)\s+status=(SUBMITTED|VERIFIED|SKIPPED|FAILED)(?:\s+detail=(.*))?"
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
        if state.resync_in_progress and not state.resync_saw_reset:
            state.resync_saw_reset = True
            state.max_host_tick = 0
            state.max_matched_tick = 0
            state.start_tick = None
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

        if key == "HOST_DIAG":
            m_ls = LOCKSTEP_LINE_RE.search(line)
            if m_ls:
                err = _handle_lockstep_match(state, m_ls)
                if err:
                    return err

        _maybe_complete_resync(state)

    return None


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
    return (
        _check_role_leak("HOST", host_cur, state.warmed_host, max_handle_drift, max_ram_drift_mb)
        or _check_role_leak("CLIENT", client_cur, state.warmed_client, max_handle_drift, max_ram_drift_mb)
    )


def required_steps_for_profile(profile: str, resync: bool) -> Tuple[Tuple[str, str], ...]:
    if profile == "soak":
        return ()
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
    return tuple(common)


def required_parity_tags_for_profile(profile: str, resync: bool) -> Tuple[str, ...]:
    if profile == "soak":
        return ()
    tags = ["BASELINE", "AFTER_BLOCK1", "AFTER_BLOCK3", "AFTER_BLOCK4"]
    if profile in ("full", "one_state"):
        tags.append("AFTER_BLOCK2")
    if profile == "full":
        tags.append("AFTER_BURST")
    if resync:
        tags.extend(["PRE_RESYNC", "POST_RESYNC"])
    return tuple(tags)


def all_completion_criteria_met(state: SmokeState, args: argparse.Namespace, actions_enabled: bool) -> bool:
    if not state.base_stats_captured or state.start_tick is None or state.resync_in_progress:
        return False
    if state.cumulative_ticks() < args.ticks or state.max_matched_tick <= 0:
        return False
    if actions_enabled:
        if any(st == "SUBMITTED" for st in state.act_states.values()):
            return False
        if not any(st == "VERIFIED" for st in state.act_states.values()):
            return False
        if args.strict_actions:
            for key in required_steps_for_profile(args.profile, args.resync):
                if state.act_states.get(key) != "VERIFIED":
                    return False
            for tag in required_parity_tags_for_profile(args.profile, args.resync):
                if tag not in state.parity_verified_tags:
                    return False
    if args.resync:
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
    parser.add_argument("--save", default=None, help="Explicit save_coop folder name (default: coop_e2e_master/coop_2states -> latest)")
    parser.add_argument("--timeout", type=int, default=240, help="Overall timeout in seconds (default: 240)")
    parser.add_argument("--speed", type=int, default=2, choices=(1, 2), help="Target Lockstep speed for Host auto-resume (default: 2)")
    parser.add_argument("--no-sync", action="store_true", help="Skip syncing DLLs from TesmioLoader/build before launch")
    parser.add_argument("--actions", action="store_true", help="Enable active smoke scenario (REPUBLICMP_SMOKE_ACTIONS=1)")
    parser.add_argument("--profile", default="quick", choices=("quick", "full", "one_state", "soak"),
                        help="Active smoke scenario profile (default: quick)")
    parser.add_argument("--mode", type=int, default=None, choices=(0, 1),
                        help="Override co-op mode in ephemeral save & REPUBLICMP_AUTO_MODE (0=OneState, 1=TwoStates)")
    parser.add_argument("--no-ephemeral-copy", action="store_true",
                        help="Mutate the selected save directly instead of cloning to _e2e_run_tmp")
    parser.add_argument("--resync", action="store_true", help="Enable live resync test (REPUBLICMP_SMOKE_RESYNC=1; implies --actions)")
    parser.add_argument("--strict-actions", action="store_true",
                        help="Fail on any SKIPPED step, missing required profile step, or missing [SMOKE_PARITY]")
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


def main(argv: Optional[List[str]] = None) -> int:
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass

    args = build_parser().parse_args(argv)
    actions_enabled = bool(args.actions or args.resync or args.profile != "quick")

    repo_root = Path(__file__).resolve().parent.parent
    host_dir = repo_root / "local" / "test-host"
    client_dir = repo_root / "local" / "test-client"

    existing = check_no_existing_soviet64(wait_seconds=5.0)
    if existing:
        print(f"[FAIL] SOVIET64.exe is already running: {existing}", flush=True)
        return 1

    if not args.no_sync:
        sync_testbed_binaries(repo_root, host_dir, client_dir)

    src_save_name = resolve_smoke_save(host_dir, args.save, actions_enabled)
    ephemeral_dir: Optional[Path] = None
    launch_save_name = src_save_name
    if (actions_enabled or args.mode is not None) and not args.no_ephemeral_copy:
        ephemeral_dir = prepare_ephemeral_save_copy(host_dir, src_save_name, args.mode)
        launch_save_name = ephemeral_dir.name
    csv_path = resolve_csv_path(repo_root, args.report_csv, actions_enabled, args.ticks)
    print(
        f"[INFO] Selected co-op save: [{src_save_name}] (launch={launch_save_name}) | Profile={args.profile} | "
        f"Mode={args.mode if args.mode is not None else 'save'} | Target ticks: +{args.ticks} | "
        f"Timeout: {args.timeout}s | Actions={int(actions_enabled)} | Resync={int(args.resync)} | Strict={int(args.strict_actions)}",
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
    }
    client_env = {
        "REPUBLICMP_ROLE": "CLIENT",
        "REPUBLICMP_AUTO_JOIN": "1",
        "REPUBLICMP_SMOKE_PROFILE": args.profile,
    }
    if args.mode is not None:
        host_env["REPUBLICMP_AUTO_MODE"] = str(args.mode)
    if actions_enabled:
        host_env["REPUBLICMP_SMOKE_ACTIONS"] = "1"
        client_env["REPUBLICMP_SMOKE_ACTIONS"] = "1"
    if args.resync:
        host_env["REPUBLICMP_SMOKE_RESYNC"] = "1"
        client_env["REPUBLICMP_SMOKE_RESYNC"] = "1"

    t0 = time.monotonic()
    host_pi: Optional[PROCESS_INFORMATION] = None
    client_pi: Optional[PROCESS_INFORMATION] = None
    state = SmokeState(last_speed=args.speed, last_progress_time=t0)
    last_sample_time = t0
    failure_reason: Optional[str] = None
    dump_diag_tails = False

    try:
        host_pi = launch_game_process(host_dir / "SOVIET64.exe", host_dir, host_env)
        time.sleep(1.5)
        client_pi = launch_game_process(client_dir / "SOVIET64.exe", client_dir, client_env)
        print(f"[PROC] Launched HOST pid={host_pi.dwProcessId} and CLIENT pid={client_pi.dwProcessId}", flush=True)
        deadline = t0 + float(args.timeout)
        while time.monotonic() < deadline:
            h_rc = get_process_exit_code(host_pi.hProcess)
            c_rc = get_process_exit_code(client_pi.hProcess)
            if h_rc is not None:
                failure_reason = f"HOST exited prematurely with code {h_rc}"
                break
            if c_rc is not None:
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

            if state.base_stats_captured and args.stall_timeout > 0.0:
                if state.resync_in_progress or state.last_paused != 0:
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

            if state.base_stats_captured and args.sample_interval > 0.0 and (now_mono - last_sample_time) >= args.sample_interval:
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

            if all_completion_criteria_met(state, args, actions_enabled):
                state.host_end = sample_process_stats(host_pi.hProcess)
                state.client_end = sample_process_stats(client_pi.hProcess)
                if csv_writer is not None and csv_file is not None:
                    write_csv_sample(csv_writer, csv_file, now_mono - t0, state, state.host_end, state.client_end)
                leak = check_all_leaks(state, state.host_end, state.client_end, args.max_handle_drift, args.max_ram_drift_mb)
                if leak:
                    failure_reason = leak
                    break
                print(
                    f"[PASS] Smoke target reached: cumTicks={state.cumulative_ticks()} "
                    f"(phaseStart={state.start_tick} -> end={state.max_host_tick}, "
                    f"matchedTick={state.max_matched_tick}, postResyncTicks={state.post_resync_ticks()})",
                    flush=True,
                )
                break

            time.sleep(0.4)
        else:
            pending_acts = [f"{s}({r})" for (s, r), st in sorted(state.act_states.items()) if st == "SUBMITTED"]
            missing_acts = []
            missing_parity = []
            if actions_enabled and args.strict_actions:
                missing_acts = [f"{s}({r})" for s, r in required_steps_for_profile(args.profile, args.resync)
                                if state.act_states.get((s, r)) != "VERIFIED"]
                missing_parity = [t for t in required_parity_tags_for_profile(args.profile, args.resync)
                                  if t not in state.parity_verified_tags]
            failure_reason = (
                f"Timed out after {args.timeout}s "
                f"(hostInGame={state.host_in_game}, clientInGame={state.client_in_game}, "
                f"cumTicks={state.cumulative_ticks()}, startTick={state.start_tick}, "
                f"maxHostTick={state.max_host_tick}, matchedTick={state.max_matched_tick}, "
                f"resyncInProgress={state.resync_in_progress}, postResyncTicks={state.post_resync_ticks()}, "
                f"pendingActs={pending_acts}, missingActs={missing_acts}, missingParity={missing_parity}, "
                f"autosaveSeen={state.autosave_seen}, autosaveVerified={state.autosave_verified})"
            )
            dump_diag_tails = True
    finally:
        if csv_file is not None:
            csv_file.close()
        # Clean teardown via WM_CLOSE on WinSta0\Default -> wait -> TerminateProcess fallback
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

    if failure_reason:
        print(f"[FAIL] Live smoke test failed: {failure_reason}", flush=True)
        print_act_summary(state.act_states)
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
    return 0


if __name__ == "__main__":
    sys.exit(main())
