#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""
verify_binary_contracts.py — Binary, IAT, Hook-Collision, Register-Contract,
and Citizen-Init Call-Coverage Verifier for RepublicMP / SOVIET64.exe (pure stdlib).

Checks:
  1. PE TimeDateStamp vs kSupportedVersions in TesmioLoader/src/tesmiolauncher.cpp
  2. Cross-module write-site & TsmRoutineSig collision check + duplicate inline hooks
     (runs unconditionally even without SOVIET64.exe)
  3. 100% .text byte verification of all Expect/Prologue arrays, TsmRoutineSig tables,
     sim_patches, session_patches, kStepCalls, kPickRaySites, kPresentationSites,
     kToolCalls, game_calls kSites, kTestbedPatches, brush_tools, hover_tools,
     two_states_research, road_sync, and tesmioloader P_MENU_VERSION_SITE
  4. 100% IAT 0x8Bxxxx resolution against PE Import Directory
  5. Exact x64 register/stack/displacement contracts (BUY_PRESS_SITE + 0x422E60,
     DEPOT_MARK_RETURN + 0x2CE7F0, CountPopulation, FillingrStart)
  6. Exhaustive .text scan for E8/E9 calls to CITIZEN_INIT_RVA (0x865C00)
  7. MSVC x64 decorated IAT ABI validator across all C3DDLL64.dll PatchIat & IMPORT_*_RVA bindings
  8. Struct-offset anchor checks (41 WORLD/BLD/VEH/ORBIT offsets vs .text opcodes & displacements)
"""

from __future__ import annotations

import argparse
import ast
import os
import re
import struct
import sys
from dataclasses import dataclass, field
from pathlib import Path
from typing import Dict, List, Optional, Set, Tuple


# ---------------------------------------------------------------------------
# PE32+ Parser
# ---------------------------------------------------------------------------

@dataclass
class PeSection:
    name: str
    virtual_size: int
    virtual_address: int
    raw_size: int
    raw_offset: int
    characteristics: int


class PeFile:
    def __init__(self, path: Path) -> None:
        self.path = path
        self.data = path.read_bytes()
        if len(self.data) < 0x100 or self.data[:2] != b"MZ":
            raise ValueError(f"Not a valid MZ executable: {path}")
        pe_off = struct.unpack_from("<I", self.data, 0x3C)[0]
        if pe_off + 24 > len(self.data) or self.data[pe_off:pe_off + 4] != b"PE\0\0":
            raise ValueError(f"Invalid PE header in {path}")
        self.pe_offset = pe_off
        self.machine = struct.unpack_from("<H", self.data, pe_off + 4)[0]
        self.num_sections = struct.unpack_from("<H", self.data, pe_off + 6)[0]
        self.time_date_stamp = struct.unpack_from("<I", self.data, pe_off + 8)[0]
        opt_size = struct.unpack_from("<H", self.data, pe_off + 20)[0]
        opt_off = pe_off + 24
        if opt_off + 112 > len(self.data) or opt_off + opt_size > len(self.data):
            raise ValueError(f"Truncated PE optional header in {path}")
        magic = struct.unpack_from("<H", self.data, opt_off)[0]
        if magic != 0x20B:
            raise ValueError(f"Expected PE32+ (0x20B), got 0x{magic:X}")
        self.image_base = struct.unpack_from("<Q", self.data, opt_off + 24)[0]
        num_dirs = struct.unpack_from("<I", self.data, opt_off + 108)[0]
        dirs_off = opt_off + 112
        dir_count = min(num_dirs, 16)
        if dirs_off + dir_count * 8 > opt_off + opt_size or dirs_off + dir_count * 8 > len(self.data):
            raise ValueError(f"Truncated PE data directories in {path}")
        self.data_dirs: List[Tuple[int, int]] = []
        for i in range(dir_count):
            rva, sz = struct.unpack_from("<II", self.data, dirs_off + i * 8)
            self.data_dirs.append((rva, sz))

        sec_off = opt_off + opt_size
        if sec_off + self.num_sections * 40 > len(self.data):
            raise ValueError(f"Truncated PE section table in {path}")
        self.sections: List[PeSection] = []
        for i in range(self.num_sections):
            o = sec_off + i * 40
            raw_name = self.data[o:o + 8].split(b"\0", 1)[0].decode("ascii", errors="replace")
            vsize, va, rsize, roff = struct.unpack_from("<4I", self.data, o + 8)
            chars = struct.unpack_from("<I", self.data, o + 36)[0]
            self.sections.append(PeSection(raw_name, vsize, va, rsize, roff, chars))

        self.iat_rva, self.iat_size = self.data_dirs[12] if len(self.data_dirs) > 12 else (0, 0)
        self.iat_map: Dict[int, str] = {}
        self._parse_imports()

    def _find_backed_section(self, rva: int) -> Optional[PeSection]:
        for s in self.sections:
            if s.raw_size == 0:
                continue
            delta = rva - s.virtual_address
            if 0 <= delta < s.raw_size and (s.raw_offset + delta) < len(self.data):
                return s
        return None

    def rva_to_offset(self, rva: int) -> Optional[int]:
        s = self._find_backed_section(rva)
        if s is None:
            return None
        return s.raw_offset + (rva - s.virtual_address)

    def read_rva(self, rva: int, length: int) -> Optional[bytes]:
        if length < 0:
            return None
        s = self._find_backed_section(rva)
        if s is None:
            return None
        delta = rva - s.virtual_address
        if delta + length > s.raw_size:
            return None
        off = s.raw_offset + delta
        if off + length > len(self.data):
            return None
        return self.data[off:off + length]

    def read_u32_rva(self, rva: int) -> Optional[int]:
        b = self.read_rva(rva, 4)
        return struct.unpack_from("<I", b, 0)[0] if b else None

    def read_i32_rva(self, rva: int) -> Optional[int]:
        b = self.read_rva(rva, 4)
        return struct.unpack_from("<i", b, 0)[0] if b else None

    def read_cstr_rva(self, rva: int, max_len: int = 256) -> str:
        s = self._find_backed_section(rva)
        if s is None:
            return ""
        delta = rva - s.virtual_address
        off = s.raw_offset + delta
        sec_end = min(len(self.data), s.raw_offset + s.raw_size, off + max_len)
        end = self.data.find(b"\0", off, sec_end)
        if end < 0:
            end = sec_end
        return self.data[off:end].decode("ascii", errors="replace")

    def read_wstr_rva(self, rva: int, max_chars: int = 128) -> str:
        raw = self.read_rva(rva, max_chars * 2)
        if raw is None:
            raw_sec = self._find_backed_section(rva)
            if raw_sec is None:
                return ""
            delta = rva - raw_sec.virtual_address
            avail = min(max_chars * 2, raw_sec.raw_size - delta, len(self.data) - (raw_sec.raw_offset + delta))
            raw = self.data[raw_sec.raw_offset + delta:raw_sec.raw_offset + delta + max(0, avail)]
        chars = []
        for i in range(0, len(raw) - 1, 2):
            val = struct.unpack_from("<H", raw, i)[0]
            if val == 0:
                break
            chars.append(chr(val))
        return "".join(chars)

    def section_by_name(self, name: str) -> Optional[PeSection]:
        for s in self.sections:
            if s.name == name:
                return s
        return None

    def _parse_imports(self) -> None:
        if len(self.data_dirs) <= 1:
            return
        imp_rva, imp_size = self.data_dirs[1]
        if imp_rva == 0 or imp_size == 0:
            return
        max_descs = imp_size // 20
        for idx in range(max_descs):
            desc_bytes = self.read_rva(imp_rva + idx * 20, 20)
            if desc_bytes is None:
                break
            ilt_rva, ts, _fwd, name_rva, iat_rva = struct.unpack_from("<5I", desc_bytes, 0)
            if ilt_rva == 0 and name_rva == 0 and iat_rva == 0:
                break
            if iat_rva == 0 or name_rva == 0:
                continue
            dll_name = self.read_cstr_rva(name_rva)
            if ilt_rva == 0 and ts != 0:
                continue  # Bound IAT without ILT stores raw timestamps/addresses, not Hint/Name RVAs
            thunk_rva = ilt_rva if ilt_rva != 0 else iat_rva
            slot_idx = 0
            while True:
                t_bytes = self.read_rva(thunk_rva + slot_idx * 8, 8)
                if t_bytes is None:
                    break
                val = struct.unpack_from("<Q", t_bytes, 0)[0]
                if val == 0:
                    break
                slot_rva = iat_rva + slot_idx * 8
                if val & (1 << 63):
                    sym = f"Ordinal#{val & 0xFFFF}"
                else:
                    hint_rva = val & 0x7FFFFFFF
                    sym = self.read_cstr_rva(hint_rva + 2, 512)
                self.iat_map[slot_rva] = f"{dll_name}!{sym}"
                slot_idx += 1


# ---------------------------------------------------------------------------
# C++ Source Preprocessor & Integer Expression Evaluator
# ---------------------------------------------------------------------------

def strip_cpp_comments(src: str) -> str:
    out: List[str] = []
    i = 0
    n = len(src)
    while i < n:
        c = src[i]
        if c == "/" and i + 1 < n and src[i + 1] == "/":
            out.append("  ")
            i += 2
            while i < n and src[i] != "\n":
                out.append(" ")
                i += 1
        elif c == "/" and i + 1 < n and src[i + 1] == "*":
            out.append("  ")
            i += 2
            while i < n and not (src[i] == "*" and i + 1 < n and src[i + 1] == "/"):
                out.append("\n" if src[i] == "\n" else " ")
                i += 1
            if i < n:
                out.append("  ")
                i += 2
        elif c in ('"', "'"):
            q = c
            out.append(c)
            i += 1
            while i < n and src[i] != q:
                if src[i] == "\\" and i + 1 < n:
                    out.append(src[i:i + 2])
                    i += 2
                    continue
                out.append(src[i])
                i += 1
            if i < n:
                out.append(src[i])
                i += 1
        else:
            out.append(c)
            i += 1
    return "".join(out)


def join_line_continuations(src: str) -> str:
    return re.sub(r"\\\r?\n", " ", src)


INT_SUFFIX_RE = re.compile(r"\b(0[xX][0-9A-Fa-f]+|\d+)[uUlL]+\b")
CAST_RE = re.compile(r"\(\s*(?:unsigned(?:\s+int|\s+long|\s+__int64)?|int|uint32_t|uint64_t|int32_t|size_t|uintptr_t|BYTE)\s*\)")


def _eval_ast(node: ast.AST, env: Dict[str, int]) -> int:
    if isinstance(node, ast.Expression):
        return _eval_ast(node.body, env)
    if isinstance(node, ast.Constant) and isinstance(node.value, int) and not isinstance(node.value, bool):
        return int(node.value)
    if isinstance(node, ast.Name):
        if node.id in env:
            return env[node.id]
        raise KeyError(node.id)
    if isinstance(node, ast.UnaryOp):
        v = _eval_ast(node.operand, env)
        if isinstance(node.op, ast.UAdd):
            return +v
        if isinstance(node.op, ast.USub):
            return -v
        if isinstance(node.op, ast.Invert):
            return ~v
        raise ValueError(f"Unsupported unary op: {node.op}")
    if isinstance(node, ast.BinOp):
        l = _eval_ast(node.left, env)
        r = _eval_ast(node.right, env)
        if isinstance(node.op, ast.Add):
            return l + r
        if isinstance(node.op, ast.Sub):
            return l - r
        if isinstance(node.op, ast.Mult):
            return l * r
        if isinstance(node.op, ast.FloorDiv) or isinstance(node.op, ast.Div):
            return l // r
        if isinstance(node.op, ast.LShift):
            return l << r
        if isinstance(node.op, ast.RShift):
            return l >> r
        if isinstance(node.op, ast.BitOr):
            return l | r
        if isinstance(node.op, ast.BitAnd):
            return l & r
        if isinstance(node.op, ast.BitXor):
            return l ^ r
    raise ValueError(f"Unsupported AST node: {ast.dump(node)}")


def eval_int_expr(expr: str, env: Dict[str, int]) -> Optional[int]:
    s = expr.strip()
    if not s or '"' in s or "'" in s or "." in s:
        return None
    s = CAST_RE.sub("", s)
    s = INT_SUFFIX_RE.sub(r"\1", s)
    try:
        tree = ast.parse(s, mode="eval")
        return _eval_ast(tree, env)
    except Exception:
        return None


DEFINE_RE = re.compile(r"^\s*#\s*define\s+([A-Za-z_][A-Za-z0-9_]*)(?:\(([^)]*)\))?\s+(.*)$", re.MULTILINE)
CONST_INT_RE = re.compile(
    r"\b(?:static\s+)?(?:constexpr|const)\s+(?:unsigned(?:\s+int|\s+long)?|int|uint32_t|int32_t|size_t|uintptr_t|DWORD|BYTE)\s+([A-Za-z_][A-Za-z0-9_]*)\s*=\s*([^;{}]+);"
)


def collect_constants(clean_src: str, base_env: Optional[Dict[str, int]] = None) -> Dict[str, int]:
    local_env: Dict[str, int] = {}
    pending: List[Tuple[str, str]] = []
    for m in DEFINE_RE.finditer(clean_src):
        if m.group(2) is not None:
            continue
        name, val = m.group(1), m.group(3).strip()
        if val:
            pending.append((name, val))
    for m in CONST_INT_RE.finditer(clean_src):
        pending.append((m.group(1), m.group(2).strip()))

    combined_base: Dict[str, int] = dict(base_env) if base_env else {}
    for _ in range(8):
        progressed = False
        eval_env = dict(combined_base)
        eval_env.update(local_env)
        for name, expr in pending:
            if name in local_env:
                continue
            val = eval_int_expr(expr, eval_env)
            if val is not None:
                local_env[name] = val
                progressed = True
        if not progressed:
            break
    merged = dict(combined_base)
    merged.update(local_env)
    return merged


def expand_nop_macros(inner: str, env: Dict[str, int]) -> Optional[bytes]:
    nop_map = {
        "NOP2": [0x66, 0x90],
        "NOP5": [0x0F, 0x1F, 0x44, 0x00, 0x00],
        "NOP6": [0x66, 0x0F, 0x1F, 0x44, 0x00, 0x00],
        "NOP8": [0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00],
        "NOP21": [0x90] * 21,
        "NOP23": [0x90] * 23,
    }
    out: List[int] = []
    for tok in inner.split(","):
        t = tok.strip()
        if not t:
            continue
        if t in nop_map:
            out.extend(nop_map[t])
        else:
            v = eval_int_expr(t, env)
            if v is None or not (0 <= v <= 0xFF):
                return None
            out.append(v)
    return bytes(out)


def split_top_level_braced_entries(block: str) -> List[str]:
    entries: List[str] = []
    depth = 0
    start = -1
    in_str = False
    i = 0
    while i < len(block):
        ch = block[i]
        if ch == '"' and (i == 0 or block[i - 1] != "\\"):
            in_str = not in_str
        elif not in_str:
            if ch == "{":
                if depth == 0:
                    start = i
                depth += 1
            elif ch == "}":
                depth -= 1
                if depth == 0 and start >= 0:
                    entries.append(block[start + 1:i])
                    start = -1
        i += 1
    return entries


def split_top_level_commas(text: str) -> List[str]:
    parts: List[str] = []
    depth_brace = 0
    depth_paren = 0
    in_str = False
    start = 0
    i = 0
    while i < len(text):
        ch = text[i]
        if ch == '"' and (i == 0 or text[i - 1] != "\\"):
            in_str = not in_str
        elif not in_str:
            if ch == "{":
                depth_brace += 1
            elif ch == "}":
                depth_brace -= 1
            elif ch == "(":
                depth_paren += 1
            elif ch == ")":
                depth_paren -= 1
            elif ch == "," and depth_brace == 0 and depth_paren == 0:
                parts.append(text[start:i].strip())
                start = i + 1
        i += 1
    tail = text[start:].strip()
    if tail:
        parts.append(tail)
    return parts


def find_matching_brace(text: str, open_idx: int) -> int:
    depth = 0
    in_str = False
    i = open_idx
    while i < len(text):
        ch = text[i]
        if ch == '"' and (i == 0 or text[i - 1] != "\\"):
            in_str = not in_str
        elif not in_str:
            if ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
                if depth == 0:
                    return i
        i += 1
    return -1


def find_matching_paren(text: str, open_idx: int) -> int:
    depth = 0
    in_str = False
    i = open_idx
    while i < len(text):
        ch = text[i]
        if ch == '"' and (i == 0 or text[i - 1] != "\\"):
            in_str = not in_str
        elif not in_str:
            if ch == "(":
                depth += 1
            elif ch == ")":
                depth -= 1
                if depth == 0:
                    return i
        i += 1
    return -1


# ---------------------------------------------------------------------------
# C++ Contract Extraction Data Structures
# ---------------------------------------------------------------------------

@dataclass
class WriteInterval:
    rva: int
    size: int
    kind: str  # "inline_hook", "patch", "call_relay", "iat_call_relay"
    label: str
    file: str

    @property
    def end(self) -> int:
        return self.rva + self.size


@dataclass
class ByteCheck:
    rva: int
    expected: bytes
    label: str
    file: str


@dataclass
class SigEntry:
    rva: int
    expected: bytes
    label: str
    file: str

    @property
    def end(self) -> int:
        return self.rva + len(self.expected)


@dataclass
class CallTargetCheck:
    site_rva: int
    target_rva: int
    label: str
    file: str


@dataclass
class PickRayCheck:
    site_rva: int
    expected: bytes
    file: str


@dataclass
class ExtractedContracts:
    supported_stamps: List[Tuple[str, int]]
    write_intervals: List[WriteInterval]
    byte_checks: List[ByteCheck]
    routine_sigs: List[SigEntry]
    call_checks: List[CallTargetCheck]
    iat_call_checks: List[CallTargetCheck]
    pick_ray_checks: List[PickRayCheck]
    presentation_sites: List[Tuple[int, str]]
    iat_literals: List[Tuple[int, str, int]]  # (rva, rel_file, line_no)
    session_citizen_init_sites: Set[int]
    c3d_write_intervals: List[WriteInterval] = field(default_factory=list)
    c3d_byte_checks: List[ByteCheck] = field(default_factory=list)
    global_env: Dict[str, int] = field(default_factory=dict)


def extract_byte_arrays(clean_src: str, env: Dict[str, int], include_static: bool = True) -> Dict[str, bytes]:
    arrays: Dict[str, bytes] = {}
    pat = re.compile(
        r"\b(?P<static>static\s+)?(?:const\s+)?(?:unsigned\s+char|BYTE|uint8_t)\s+(?P<name>k[A-Za-z0-9_]+)\s*\[\s*\d*\s*\]\s*=\s*\{"
    )
    for m in pat.finditer(clean_src):
        if not include_static and m.group("static"):
            continue
        name = m.group("name")
        open_idx = m.end() - 1
        close_idx = find_matching_brace(clean_src, open_idx)
        if close_idx < 0:
            continue
        inner = clean_src[open_idx + 1:close_idx]
        bs = expand_nop_macros(inner, env)
        if bs is not None and len(bs) > 0:
            arrays[name] = bs
    return arrays


def resolve_rva_arg(arg: str, env: Dict[str, int], clean_prefix: str = "",
                    base_prefixes: Tuple[str, ...] = ("g_exeBase", "base")) -> Optional[int]:
    s = arg.strip()
    pfx_alt = "|".join(re.escape(p) for p in base_prefixes)
    m = re.match(rf"^(?:{pfx_alt})\s*\+\s*(.+)$", s)
    if m:
        return eval_int_expr(m.group(1), env)
    direct = eval_int_expr(s, env)
    if direct is not None:
        return direct
    if clean_prefix and re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", s):
        pat = re.compile(
            rf"\b(?:const\s+)?(?:BYTE|unsigned\s+char|uint8_t|void)\s*\*\s*{re.escape(s)}\s*=\s*(?:{pfx_alt})\s*\+\s*([^;]+);"
        )
        matches = list(pat.finditer(clean_prefix))
        if matches:
            return eval_int_expr(matches[-1].group(1), env)
    return None


def resolve_expect_len(arg: str, arr_bytes: bytes, env: Dict[str, int]) -> int:
    s = arg.strip()
    if s.startswith("sizeof(") and s.endswith(")"):
        return len(arr_bytes)
    v = eval_int_expr(s, env)
    return v if v is not None else len(arr_bytes)


def extract_supported_versions(tesmio_dir: Path) -> List[Tuple[str, int]]:
    launcher = tesmio_dir / "src" / "tesmiolauncher.cpp"
    raw = launcher.read_text(encoding="utf-8", errors="replace")
    clean = strip_cpp_comments(join_line_continuations(raw))
    m = re.search(r"kSupportedVersions\s*\[\s*\]\s*=\s*\{", clean)
    if not m:
        return []
    close_idx = find_matching_brace(clean, m.end() - 1)
    block = clean[m.end():close_idx]
    out: List[Tuple[str, int]] = []
    for entry in split_top_level_braced_entries(block):
        fields = split_top_level_commas(entry)
        if len(fields) >= 3:
            stamp = eval_int_expr(fields[1], {})
            ver = fields[2].strip().lstrip("L").strip('"')
            if stamp is not None:
                out.append((ver, stamp))
    return out


def extract_all_contracts(tesmio_dir: Path) -> ExtractedContracts:
    rep_dir = tesmio_dir / "RepublicMP"
    src_dir = tesmio_dir / "src"

    # Pass 1: Collect global header constants across RepublicMP + src
    header_files: List[Path] = []
    for root in (rep_dir, src_dir):
        for p in sorted(root.rglob("*.h")):
            if any(x in p.parts for x in ("tests", "third_party", "build", "obj", "plugins")):
                continue
            header_files.append(p)

    global_env: Dict[str, int] = {}
    header_texts = [strip_cpp_comments(join_line_continuations(p.read_text(encoding="utf-8", errors="replace")))
                    for p in header_files]
    for _ in range(4):
        for txt in header_texts:
            global_env = collect_constants(txt, global_env)

    # Collect source files (.cpp + .h)
    cpp_files: List[Path] = []
    for root in (rep_dir, src_dir):
        for p in sorted(root.rglob("*")):
            if p.suffix not in (".cpp", ".h"):
                continue
            if any(x in p.parts for x in ("tests", "third_party", "build", "obj", "plugins")):
                continue
            cpp_files.append(p)

    res = ExtractedContracts(
        supported_stamps=extract_supported_versions(tesmio_dir),
        write_intervals=[],
        byte_checks=[],
        routine_sigs=[],
        call_checks=[],
        iat_call_checks=[],
        pick_ray_checks=[],
        presentation_sites=[],
        iat_literals=[],
        session_citizen_init_sites=set(),
        global_env=global_env,
    )

    # Shared byte arrays: headers + non-static external-linkage arrays in .cpp (e.g. local_builds.cpp kRoadCommitExpect)
    shared_arrays: Dict[str, bytes] = {}
    for p in cpp_files:
        raw = p.read_text(encoding="utf-8", errors="replace")
        clean = strip_cpp_comments(join_line_continuations(raw))
        env = collect_constants(clean, global_env)
        shared_arrays.update(extract_byte_arrays(clean, env, include_static=(p.suffix == ".h")))

    iat_lit_re = re.compile(r"\b(0[xX]0*8[bB][0-9A-Fa-f]{4})(?:[uUlL]*)\b")

    for p in cpp_files:
        rel = str(p.relative_to(tesmio_dir))
        raw = p.read_text(encoding="utf-8", errors="replace")
        clean_lines_preserved = strip_cpp_comments(raw)
        clean = strip_cpp_comments(join_line_continuations(raw))
        env = collect_constants(clean, global_env)
        arrays = dict(shared_arrays)
        arrays.update(extract_byte_arrays(clean, env))

        # Collect 0x8Bxxxx literals (with line numbers from comment-stripped lines)
        for line_no, line in enumerate(clean_lines_preserved.splitlines(), 1):
            for lm in iat_lit_re.finditer(line):
                res.iat_literals.append((int(lm.group(1), 16), rel, line_no))

        if p.suffix != ".cpp":
            continue

        # 1) InstallInlineHook(...) calls
        for m in re.finditer(r"\bInstallInlineHook\s*\(", clean):
            paren_end = find_matching_paren(clean, m.end() - 1)
            if paren_end < 0:
                continue
            args = split_top_level_commas(clean[m.end():paren_end])
            if len(args) < 6:
                continue
            exp_name = args[3].strip()
            if exp_name not in arrays:
                continue
            arr = arrays[exp_name]
            slen = resolve_expect_len(args[4], arr, env)
            lbl = args[5].strip().strip('"')
            if args[0].strip().startswith("c3dBase"):
                c3d_rva = resolve_rva_arg(args[0], env, clean[:m.start()], base_prefixes=("c3dBase",))
                if c3d_rva is not None:
                    res.c3d_write_intervals.append(WriteInterval(c3d_rva, slen, "inline_hook", lbl, rel))
                    res.c3d_byte_checks.append(ByteCheck(c3d_rva, arr[:slen], lbl, rel))
            else:
                rva = resolve_rva_arg(args[0], env, clean[:m.start()])
                if rva is not None:
                    res.write_intervals.append(WriteInterval(rva, slen, "inline_hook", lbl, rel))
                    res.byte_checks.append(ByteCheck(rva, arr[:slen], lbl, rel))

        # 2) TwoStatesInlineHookSpec tables (kSpecs[])
        for m in re.finditer(r"\bTwoStatesInlineHookSpec\s+[A-Za-z0-9_]+\s*\[\s*\d*\s*\]\s*=\s*\{", clean):
            close_idx = find_matching_brace(clean, m.end() - 1)
            if close_idx < 0:
                continue
            for entry in split_top_level_braced_entries(clean[m.end():close_idx]):
                fields = split_top_level_commas(entry)
                if len(fields) < 6:
                    continue
                rva = eval_int_expr(fields[0], env)
                exp_name = fields[3].strip()
                if rva is not None and exp_name in arrays:
                    arr = arrays[exp_name]
                    slen = resolve_expect_len(fields[4], arr, env)
                    lbl = fields[5].strip().strip('"')
                    res.write_intervals.append(WriteInterval(rva, slen, "inline_hook", lbl, rel))
                    res.byte_checks.append(ByteCheck(rva, arr[:slen], lbl, rel))

        # 3) PatchJmp14WithNops(...) calls
        for m in re.finditer(r"\bPatchJmp14WithNops\s*\(", clean):
            paren_end = find_matching_paren(clean, m.end() - 1)
            if paren_end < 0:
                continue
            args = split_top_level_commas(clean[m.end():paren_end])
            if len(args) < 5:
                continue
            rva = resolve_rva_arg(args[0], env, clean[:m.start()])
            exp_name = args[2].strip()
            if rva is not None and exp_name in arrays:
                arr = arrays[exp_name]
                slen = resolve_expect_len(args[1], arr, env)
                lbl = args[4].strip().strip('"')
                res.write_intervals.append(WriteInterval(rva, slen, "patch", lbl, rel))
                res.byte_checks.append(ByteCheck(rva, arr[:slen], lbl, rel))

        # 4) ValidateSpaceActionSite(siteRva, expect, ...)
        for m in re.finditer(r"\bValidateSpaceActionSite\s*\(", clean):
            paren_end = find_matching_paren(clean, m.end() - 1)
            if paren_end < 0:
                continue
            args = split_top_level_commas(clean[m.end():paren_end])
            if len(args) < 4:
                continue
            rva = eval_int_expr(args[0], env)
            exp_name = args[1].strip()
            if rva is not None and exp_name in arrays:
                arr = arrays[exp_name]
                lbl = args[3].strip().strip('"')
                res.write_intervals.append(WriteInterval(rva, len(arr), "patch", lbl, rel))
                res.byte_checks.append(ByteCheck(rva, arr, lbl, rel))

        # 5) SafeBytesMatch / SafeOriginalBytesMatch(g_exeBase + rva, k*Expect, sizeof(...)) — read-only .text check
        for m in re.finditer(r"\bSafe(?:Original)?BytesMatch\s*\(", clean):
            paren_end = find_matching_paren(clean, m.end() - 1)
            if paren_end < 0:
                continue
            args = split_top_level_commas(clean[m.end():paren_end])
            if len(args) < 3:
                continue
            rva = resolve_rva_arg(args[0], env, clean[:m.start()])
            exp_name = args[1].strip()
            if rva is not None and exp_name in arrays:
                arr = arrays[exp_name]
                slen = resolve_expect_len(args[2], arr, env)
                res.byte_checks.append(ByteCheck(rva, arr[:slen], exp_name, rel))

        # 5b) TerrainHook_IsCallableEngineRva(rva, k*Prologue) — read-only .text check
        for m in re.finditer(r"\bTerrainHook_IsCallableEngineRva\s*\(", clean):
            paren_end = find_matching_paren(clean, m.end() - 1)
            if paren_end < 0:
                continue
            args = split_top_level_commas(clean[m.end():paren_end])
            if len(args) < 2:
                continue
            rva = eval_int_expr(args[0], env)
            exp_name = args[1].strip()
            if rva is not None and exp_name in arrays:
                arr = arrays[exp_name]
                res.byte_checks.append(ByteCheck(rva, arr[:16], exp_name, rel))

        # 6) TsmRoutineSig tables
        for m in re.finditer(r"\bTsmRoutineSig\s+[A-Za-z0-9_]+\s*\[\s*\d*\s*\]\s*=\s*\{", clean):
            close_idx = find_matching_brace(clean, m.end() - 1)
            if close_idx < 0:
                continue
            for entry in split_top_level_braced_entries(clean[m.end():close_idx]):
                fields = split_top_level_commas(entry)
                if len(fields) < 3:
                    continue
                rva = eval_int_expr(fields[0], env)
                btext = fields[1].strip()
                if btext.startswith("{") and btext.endswith("}"):
                    bs = expand_nop_macros(btext[1:-1], env)
                else:
                    bs = None
                sz = eval_int_expr(fields[2], env)
                if rva is not None and bs is not None:
                    use_sz = sz if (sz is not None and sz > 0) else 16
                    res.routine_sigs.append(SigEntry(rva, bs[:use_sz], f"sig@0x{rva:X}", rel))

        # 7) File-specific tables
        if p.name == "sim_patches.cpp":
            _extract_sim_patches(clean, env, arrays, rel, res)
        elif p.name == "session_patches.cpp":
            _extract_session_patches(clean, env, rel, res)
        elif p.name == "determinism.cpp":
            _extract_determinism(clean, env, rel, res)
        elif p.name == "game_calls.cpp":
            _extract_game_calls(clean, env, rel, res)
        elif p.name == "imgui_hook.cpp":
            _extract_testbed_patches(clean, env, rel, res)
        elif p.name == "brush_tools.cpp":
            _extract_brush_tools(clean, env, rel, res)
        elif p.name == "hover_tools.cpp":
            _extract_routine_entries(clean, env, rel, res, "hoverRoutine")
        elif p.name == "two_states_research.cpp":
            _extract_two_states_research(clean, env, arrays, rel, res)
        elif p.name == "road_sync.cpp":
            _extract_road_sync(clean, env, rel, res)
        elif p.name == "tesmioloader.cpp":
            _extract_tesmioloader(clean, env, arrays, rel, res)
        elif p.name == "native_menu.cpp":
            _extract_native_menu(clean, env, rel, res)
        elif p.name == "two_states_persistence.cpp":
            _extract_two_states_persistence(clean, env, rel, res)
        elif p.name == "c3d_guards.cpp":
            _extract_c3d_guards(clean, env, arrays, rel, res)

    return res


def _extract_sim_patches(clean: str, env: Dict[str, int], arrays: Dict[str, bytes],
                         rel: str, res: ExtractedContracts) -> None:
    # kPatches[] (DetPatch)
    m = re.search(r"\bDetPatch\s+kPatches\s*\[\s*\]\s*=\s*\{", clean)
    if m:
        close_idx = find_matching_brace(clean, m.end() - 1)
        for entry in split_top_level_braced_entries(clean[m.end():close_idx]):
            fields = split_top_level_commas(entry)
            if len(fields) < 5:
                continue
            rva = eval_int_expr(fields[0], env)
            sz = eval_int_expr(fields[1], env)
            orig_s = fields[2].strip()
            lbl = fields[4].strip().strip('"')
            if rva is not None and sz is not None and orig_s.startswith("{"):
                bs = expand_nop_macros(orig_s[1:-1], env)
                if bs is not None:
                    res.write_intervals.append(WriteInterval(rva, sz, "patch", lbl, rel))
                    res.byte_checks.append(ByteCheck(rva, bs[:sz], lbl, rel))

    # kStepCalls[] + kStepTargets[]
    mc = re.search(r"\bkStepCalls\s*\[\s*[^\]]*\]\s*=\s*\{", clean)
    mt = re.search(r"\bkStepTargets\s*\[\s*[^\]]*\]\s*=\s*\{", clean)
    if mc and mt:
        cc = find_matching_brace(clean, mc.end() - 1)
        ct = find_matching_brace(clean, mt.end() - 1)
        calls = [eval_int_expr(x, env) for x in split_top_level_commas(clean[mc.end():cc])]
        targs = [eval_int_expr(x, env) for x in split_top_level_commas(clean[mt.end():ct])]
        for s_rva, t_rva in zip(calls, targs):
            if s_rva is not None and t_rva is not None:
                res.write_intervals.append(WriteInterval(s_rva, 5, "call_relay", f"stepCall@0x{s_rva:X}", rel))
                res.call_checks.append(CallTargetCheck(s_rva, t_rva, f"stepCall@0x{s_rva:X}", rel))

    # kToolCalls[][2]
    mtc = re.search(r"\bkToolCalls\s*\[\s*\]\s*\[\s*2\s*\]\s*=\s*\{", clean)
    if mtc:
        close_idx = find_matching_brace(clean, mtc.end() - 1)
        for entry in split_top_level_braced_entries(clean[mtc.end():close_idx]):
            fields = split_top_level_commas(entry)
            if len(fields) == 2:
                s_rva = eval_int_expr(fields[0], env)
                t_rva = eval_int_expr(fields[1], env)
                if s_rva is not None and t_rva is not None:
                    res.write_intervals.append(WriteInterval(s_rva, 5, "call_relay", f"toolCall@0x{s_rva:X}", rel))
                    res.call_checks.append(CallTargetCheck(s_rva, t_rva, f"toolCall@0x{s_rva:X}", rel))

    # kPickRaySites[] + kPickRayOriginal[]
    mp_sites = re.search(r"\bkPickRaySites\s*\[\s*[^\]]*\]\s*=\s*\{", clean)
    mp_orig = re.search(r"\bkPickRayOriginal\s*\[\s*[^\]]*\]\s*\[\s*\d+\s*\]\s*=\s*\{", clean)
    if mp_sites and mp_orig:
        cs = find_matching_brace(clean, mp_sites.end() - 1)
        co = find_matching_brace(clean, mp_orig.end() - 1)
        sites = [eval_int_expr(x, env) for x in split_top_level_commas(clean[mp_sites.end():cs])]
        origs = split_top_level_braced_entries(clean[mp_orig.end():co])
        for s_rva, o_txt in zip(sites, origs):
            bs = expand_nop_macros(o_txt, env)
            if s_rva is not None and bs is not None:
                res.write_intervals.append(WriteInterval(s_rva, len(bs), "iat_call_relay", f"pickRay@0x{s_rva:X}", rel))
                res.pick_ray_checks.append(PickRayCheck(s_rva, bs, rel))

    # 9 single relay sites
    relay_pairs = [
        ("GETNODE_SITE", "kGetNodeOriginal", "iat_call_relay"),
        ("SAPLING_RENDER_CALL", "kSaplingRenderOriginal", "call_relay"),
        ("SAPLING_LATE_CALL", "kSaplingLateOriginal", "call_relay"),
        ("FRAME_LOCK_SITE", "kFrameLockOriginal", "iat_call_relay"),
        ("UI_ROUTINE_CALL", "kUiCallOriginal", "call_relay"),
        ("PREPARE_CALL", "kPrepareCallOriginal", "call_relay"),
        ("PLACE_PRESS_SITE", "kPlacePressOriginal", "iat_call_relay"),
        ("BUY_PRESS_SITE", "kBuyPressOriginal", "iat_call_relay"),
        ("RENDER_WORLD_CALL_RVA", "kRenderWorldCallOriginal", "call_relay"),
    ]
    for site_sym, arr_sym, kind in relay_pairs:
        if site_sym in env and arr_sym in arrays:
            rva = env[site_sym]
            bs = arrays[arr_sym]
            res.write_intervals.append(WriteInterval(rva, len(bs), kind, site_sym, rel))
            res.byte_checks.append(ByteCheck(rva, bs, site_sym, rel))


def _extract_session_patches(clean: str, env: Dict[str, int], rel: str, res: ExtractedContracts) -> None:
    m = re.search(r"\bSessionPatch\s+kPatches\s*\[\s*\]\s*=\s*\{", clean)
    if not m:
        return
    close_idx = find_matching_brace(clean, m.end() - 1)
    for entry in split_top_level_braced_entries(clean[m.end():close_idx]):
        fields = split_top_level_commas(entry)
        if len(fields) < 5:
            continue
        rva = eval_int_expr(fields[0], env)
        sz = eval_int_expr(fields[1], env)
        orig_s = fields[2].strip()
        lbl = fields[4].strip().strip('"')
        if rva is not None and sz is not None and orig_s.startswith("{"):
            bs = expand_nop_macros(orig_s[1:-1], env)
            if bs is not None:
                res.write_intervals.append(WriteInterval(rva, sz, "patch", lbl, rel))
                res.byte_checks.append(ByteCheck(rva, bs[:sz], lbl, rel))
                if "citizen init" in lbl.lower():
                    res.session_citizen_init_sites.add(rva)


def _extract_determinism(clean: str, env: Dict[str, int], rel: str, res: ExtractedContracts) -> None:
    if "STOP_LOADING_SCREEN_RVA" in env:
        stop_rva = env["STOP_LOADING_SCREEN_RVA"]
        for sym in ("STOP_LOADING_SCREEN_CALL1_RVA", "STOP_LOADING_SCREEN_CALL2_RVA", "STOP_LOADING_SCREEN_CALL3_RVA"):
            if sym in env:
                s_rva = env[sym]
                res.write_intervals.append(WriteInterval(s_rva, 5, "call_relay", sym, rel))
                res.call_checks.append(CallTargetCheck(s_rva, stop_rva, sym, rel))
    if "LOADING_LOOP_TIMER_START_CALL_RVA" in env and "IMPORT_C3D_TIMER_START_RVA" in env:
        ts_rva = env["LOADING_LOOP_TIMER_START_CALL_RVA"]
        ts_iat = env["IMPORT_C3D_TIMER_START_RVA"]
        res.write_intervals.append(WriteInterval(ts_rva, 6, "iat_call_relay", "LOADING_LOOP_TIMER_START_CALL_RVA", rel))
        res.iat_call_checks.append(CallTargetCheck(ts_rva, ts_iat, "LOADING_LOOP_TIMER_START_CALL_RVA", rel))
    m = re.search(r"\bkPresentationSites\s*\[\s*\]\s*=\s*\{", clean)
    if not m:
        return
    close_idx = find_matching_brace(clean, m.end() - 1)
    for tok in split_top_level_commas(clean[m.end():close_idx]):
        v = eval_int_expr(tok, env)
        if v is not None:
            res.presentation_sites.append((v, rel))


def _extract_game_calls(clean: str, env: Dict[str, int], rel: str, res: ExtractedContracts) -> None:
    m = re.search(r"\bGameCallSite\s+kSites\s*\[\s*\]\s*=\s*\{", clean)
    if not m:
        return
    close_idx = find_matching_brace(clean, m.end() - 1)
    for entry in split_top_level_braced_entries(clean[m.end():close_idx]):
        fields = split_top_level_commas(entry)
        if len(fields) < 3:
            continue
        site_rva = eval_int_expr(fields[0], env)
        target_rva = eval_int_expr(fields[1], env)
        lbl = fields[2].strip().strip('"')
        if site_rva is not None and target_rva is not None:
            res.write_intervals.append(WriteInterval(site_rva, 5, "call_relay", lbl, rel))
            res.call_checks.append(CallTargetCheck(site_rva, target_rva, lbl, rel))


def _extract_testbed_patches(clean: str, env: Dict[str, int], rel: str, res: ExtractedContracts) -> None:
    m = re.search(r"\bTestbedCodePatch\s+kTestbedPatches\s*\[\s*\]\s*=\s*\{", clean)
    if not m:
        return
    close_idx = find_matching_brace(clean, m.end() - 1)
    for entry in split_top_level_braced_entries(clean[m.end():close_idx]):
        fields = split_top_level_commas(entry)
        if len(fields) < 4:
            continue
        rva = eval_int_expr(fields[0], env)
        sz = eval_int_expr(fields[1], env)
        orig_s = fields[2].strip()
        if rva is not None and sz is not None and orig_s.startswith("{"):
            bs = expand_nop_macros(orig_s[1:-1], env)
            if bs is not None:
                res.write_intervals.append(WriteInterval(rva, sz, "patch", f"testbed@0x{rva:X}", rel))
                res.byte_checks.append(ByteCheck(rva, bs[:sz], f"testbed@0x{rva:X}", rel))


def _extract_routine_entries(clean: str, env: Dict[str, int], rel: str,
                             res: ExtractedContracts, label_prefix: str) -> None:
    mr = re.search(r"\bkRoutines\s*\[\s*[^\]]*\]\s*=\s*\{", clean)
    me = re.search(r"\bkEntries\s*\[\s*[^\]]*\]\s*\[\s*\d+\s*\]\s*=\s*\{", clean)
    if mr and me:
        cr = find_matching_brace(clean, mr.end() - 1)
        ce = find_matching_brace(clean, me.end() - 1)
        rvas = [eval_int_expr(x, env) for x in split_top_level_commas(clean[mr.end():cr])]
        entries = split_top_level_braced_entries(clean[me.end():ce])
        for rva, e_txt in zip(rvas, entries):
            bs = expand_nop_macros(e_txt, env)
            if rva is not None and bs is not None:
                res.byte_checks.append(ByteCheck(rva, bs, f"{label_prefix}@0x{rva:X}", rel))


def _extract_brush_tools(clean: str, env: Dict[str, int], rel: str, res: ExtractedContracts) -> None:
    _extract_routine_entries(clean, env, rel, res, "brushRoutine")

    mi = re.search(r"\bInputSite\s+kInputSites\s*\[\s*[^\]]*\]\s*=\s*\{", clean)
    ms = re.search(r"\bkInputSlots\s*\[\s*[^\]]*\]\s*=\s*\{", clean)
    if mi and ms:
        ci = find_matching_brace(clean, mi.end() - 1)
        cs = find_matching_brace(clean, ms.end() - 1)
        slots = [eval_int_expr(x, env) for x in split_top_level_commas(clean[ms.end():cs])]
        for entry in split_top_level_braced_entries(clean[mi.end():ci]):
            fields = split_top_level_commas(entry)
            if len(fields) == 2:
                s_rva = eval_int_expr(fields[0], env)
                g_idx = eval_int_expr(fields[1], env)
                if s_rva is not None and g_idx is not None and 0 <= g_idx < len(slots) and slots[g_idx] is not None:
                    res.write_intervals.append(WriteInterval(s_rva, 6, "iat_call_relay", f"brushInput@0x{s_rva:X}", rel))
                    res.iat_call_checks.append(CallTargetCheck(s_rva, slots[g_idx], f"brushInput@0x{s_rva:X}", rel))

    ml = re.search(r"\bkLedgerCalls\s*\[\s*[^\]]*\]\s*=\s*\{", clean)
    if ml and "LEDGER_RVA" in env:
        cl = find_matching_brace(clean, ml.end() - 1)
        for tok in split_top_level_commas(clean[ml.end():cl]):
            s_rva = eval_int_expr(tok, env)
            if s_rva is not None:
                res.write_intervals.append(WriteInterval(s_rva, 5, "call_relay", f"brushLedger@0x{s_rva:X}", rel))
                res.call_checks.append(CallTargetCheck(s_rva, env["LEDGER_RVA"], f"brushLedger@0x{s_rva:X}", rel))

    md = re.search(r"\bkDemGroundSites\s*\[\s*2\s*\]\s*\[\s*2\s*\]\s*=\s*\{", clean)
    if md:
        cd = find_matching_brace(clean, md.end() - 1)
        for entry in split_top_level_braced_entries(clean[md.end():cd]):
            fields = split_top_level_commas(entry)
            if len(fields) == 2:
                s_rva = eval_int_expr(fields[0], env)
                t_rva = eval_int_expr(fields[1], env)
                if s_rva is not None and t_rva is not None:
                    res.write_intervals.append(WriteInterval(s_rva, 5, "call_relay", f"demGround@0x{s_rva:X}", rel))
                    res.call_checks.append(CallTargetCheck(s_rva, t_rva, f"demGround@0x{s_rva:X}", rel))


def _extract_road_sync(clean: str, env: Dict[str, int], rel: str, res: ExtractedContracts) -> None:
    if "CANCEL_SEG_RVA" in env:
        cancel_rva = env["CANCEL_SEG_RVA"]
        for m in re.finditer(r"\bPatchCallToCancelSeg\s*\(\s*([^)]+)\)", clean):
            s_rva = eval_int_expr(m.group(1), env)
            if s_rva is not None:
                res.write_intervals.append(WriteInterval(s_rva, 5, "call_relay", f"cancelSeg@0x{s_rva:X}", rel))
                res.call_checks.append(CallTargetCheck(s_rva, cancel_rva, f"cancelSeg@0x{s_rva:X}", rel))
    # 0x3EEAA8 SECOND_ROAD empty-segments guard (2-byte je offset patch)
    if "0x3EEAA8" in clean:
        res.write_intervals.append(WriteInterval(0x3EEAA8, 2, "patch", "SECOND_ROAD je +0x0B", rel))
        res.byte_checks.append(ByteCheck(0x3EEAA8, bytes([0x74, 0x11]), "SECOND_ROAD je +0x11", rel))


def _extract_two_states_research(clean: str, env: Dict[str, int], arrays: Dict[str, bytes],
                                 rel: str, res: ExtractedContracts) -> None:
    if "kResearchRecomputeExpect" not in arrays:
        return
    if not re.search(r"\bSafeBytesMatch\s*\([^,]+,\s*kResearchRecomputeExpect\b", clean):
        return
    arr = arrays["kResearchRecomputeExpect"]
    for m in re.finditer(r"\bTwoStates_MatchesResearchRecomputePrologueForTest\s*\(", clean):
        paren_end = find_matching_paren(clean, m.end() - 1)
        if paren_end < 0:
            continue
        args = split_top_level_commas(clean[m.end():paren_end])
        if len(args) < 2:
            continue
        rva = resolve_rva_arg(args[0], env, clean[:m.start()])
        if rva is not None:
            slen = resolve_expect_len(args[1], arr, env)
            res.byte_checks.append(ByteCheck(rva, arr[:slen], "kResearchRecomputeExpect", rel))


def _extract_tesmioloader(clean: str, env: Dict[str, int], arrays: Dict[str, bytes],
                          rel: str, res: ExtractedContracts) -> None:
    if "P_MENU_VERSION_SITE" in env and "kMenuLeaOrig" in arrays:
        rva = env["P_MENU_VERSION_SITE"]
        lea_len = env.get("MENU_LEA_LEN", 7)
        bs = arrays["kMenuLeaOrig"]
        res.write_intervals.append(WriteInterval(rva, lea_len, "patch", "P_MENU_VERSION_SITE", rel))
        res.byte_checks.append(ByteCheck(rva, bs, "P_MENU_VERSION_SITE", rel))


def _extract_native_menu(clean: str, env: Dict[str, int], rel: str, res: ExtractedContracts) -> None:
    if "MENU_CALL_SITE_RVA" in env and "MENU_BUILD_FN_RVA" in env:
        s_rva = env["MENU_CALL_SITE_RVA"]
        t_rva = env["MENU_BUILD_FN_RVA"]
        res.write_intervals.append(WriteInterval(s_rva, 5, "call_relay", "MENU_CALL_SITE_RVA", rel))
        res.call_checks.append(CallTargetCheck(s_rva, t_rva, "MENU_CALL_SITE_RVA", rel))
    if "SYSTAB_CALL_SITE_RVA" in env and "SYSTAB_BUILD_FN_RVA" in env:
        s_rva = env["SYSTAB_CALL_SITE_RVA"]
        t_rva = env["SYSTAB_BUILD_FN_RVA"]
        res.write_intervals.append(WriteInterval(s_rva, 5, "call_relay", "SYSTAB_CALL_SITE_RVA", rel))
        res.call_checks.append(CallTargetCheck(s_rva, t_rva, "SYSTAB_CALL_SITE_RVA", rel))
    if "SYSTAB_ROOT_TITLE_RVA" in env and "IMPORT_DRAW_TEXT_RVA" in env:
        s_rva = env["SYSTAB_ROOT_TITLE_RVA"]
        iat_rva = env["IMPORT_DRAW_TEXT_RVA"]
        res.write_intervals.append(WriteInterval(s_rva, 6, "iat_call_relay", "SYSTAB_ROOT_TITLE_RVA", rel))
        res.iat_call_checks.append(CallTargetCheck(s_rva, iat_rva, "SYSTAB_ROOT_TITLE_RVA", rel))


def _extract_two_states_persistence(clean: str, env: Dict[str, int], rel: str, res: ExtractedContracts) -> None:
    if "RVA_MASTER_SAVE_AUTOSAVE_JE" in env:
        rva = env["RVA_MASTER_SAVE_AUTOSAVE_JE"]
        res.write_intervals.append(WriteInterval(rva, 2, "patch", "RVA_MASTER_SAVE_AUTOSAVE_JE", rel))
        res.byte_checks.append(ByteCheck(rva, bytes([0x74, 0x1F]), "RVA_MASTER_SAVE_AUTOSAVE_JE", rel))


def _extract_c3d_guards(clean: str, env: Dict[str, int], arrays: Dict[str, bytes],
                        rel: str, res: ExtractedContracts) -> None:
    if "RVA_EXE_BLD_PICK_LOAD_TYPE" in env and "kExeBldPickLoadTypeExpect" in arrays:
        anchor_rva = env["RVA_EXE_BLD_PICK_LOAD_TYPE"]
        anchor_bs = arrays["kExeBldPickLoadTypeExpect"]
        res.byte_checks.append(ByteCheck(anchor_rva, anchor_bs, "RVA_EXE_BLD_PICK_LOAD_TYPE", rel))
    if "RVA_EXE_BLD_PICK_NULL_GUARD_PATCH" in env and "kExeBldPickNullGuardOrig" in arrays:
        patch_rva = env["RVA_EXE_BLD_PICK_NULL_GUARD_PATCH"]
        orig_bs = arrays["kExeBldPickNullGuardOrig"]
        res.write_intervals.append(WriteInterval(patch_rva, len(orig_bs), "patch", "RVA_EXE_BLD_PICK_NULL_GUARD_PATCH", rel))
        res.byte_checks.append(ByteCheck(patch_rva, orig_bs, "RVA_EXE_BLD_PICK_NULL_GUARD_PATCH", rel))


# ---------------------------------------------------------------------------
# Verification Checks 1 .. 6
# ---------------------------------------------------------------------------

def check_1_pe_version(pe: PeFile, contracts: ExtractedContracts) -> Tuple[bool, str]:
    stamps = {s for _, s in contracts.supported_stamps}
    if pe.time_date_stamp not in stamps:
        exp = ", ".join(f"{v}(0x{s:08X})" for v, s in contracts.supported_stamps)
        return False, f"PE TimeDateStamp 0x{pe.time_date_stamp:08X} not in kSupportedVersions [{exp}]"
    return True, f"PE TimeDateStamp 0x{pe.time_date_stamp:08X} matches kSupportedVersions"


def check_2_collisions(contracts: ExtractedContracts) -> Tuple[bool, str]:
    errors: List[str] = []

    # A. Duplicate inline hook RVAs
    seen_hooks: Dict[int, WriteInterval] = {}
    inline_hooks = [w for w in contracts.write_intervals if w.kind == "inline_hook"]
    for w in inline_hooks:
        if w.rva in seen_hooks:
            prev = seen_hooks[w.rva]
            errors.append(f"Duplicate inline hook at 0x{w.rva:X}: {prev.file}({prev.label}) vs {w.file}({w.label})")
        else:
            seen_hooks[w.rva] = w

    # B. Pairwise write-interval overlaps & valid sizes
    valid_w = []
    for w in contracts.write_intervals:
        if w.size <= 0:
            errors.append(f"Invalid write interval size ({w.size}) at 0x{w.rva:X}: {w.file}({w.label})")
        else:
            valid_w.append(w)

    sorted_w = sorted(valid_w, key=lambda x: (x.rva, x.end))
    for i in range(len(sorted_w)):
        a = sorted_w[i]
        for j in range(i + 1, len(sorted_w)):
            b = sorted_w[j]
            if b.rva >= a.end:
                break
            errors.append(
                f"Write overlap [0x{a.rva:X}..0x{a.end:X}) {a.file}({a.label}) "
                f"vs [0x{b.rva:X}..0x{b.end:X}) {b.file}({b.label})"
            )

    # C. Write intervals vs TsmRoutineSig intervals
    for w in valid_w:
        for s in contracts.routine_sigs:
            if w.rva < s.end and s.rva < w.end:
                errors.append(
                    f"Write [0x{w.rva:X}..0x{w.end:X}) {w.file}({w.label}) "
                    f"overlaps TsmRoutineSig [0x{s.rva:X}..0x{s.end:X}) {s.file}"
                )

    # D. Write intervals vs standalone read-only byte checks
    write_keys = {(w.rva, w.file) for w in valid_w}
    ro_checks = [bc for bc in contracts.byte_checks if (bc.rva, bc.file) not in write_keys and len(bc.expected) > 0]
    for w in valid_w:
        for bc in ro_checks:
            bc_end = bc.rva + len(bc.expected)
            if w.rva < bc_end and bc.rva < w.end:
                errors.append(
                    f"Write [0x{w.rva:X}..0x{w.end:X}) {w.file}({w.label}) "
                    f"overlaps read-only check [0x{bc.rva:X}..0x{bc_end:X}) {bc.file}({bc.label})"
                )

    # E. C3DDLL64.dll inline hooks & interval collisions
    seen_c3d_hooks: Dict[int, WriteInterval] = {}
    for w in contracts.c3d_write_intervals:
        if w.size <= 0:
            errors.append(f"Invalid C3D write interval size ({w.size}) at 0x{w.rva:X}: {w.file}({w.label})")
        if w.rva in seen_c3d_hooks:
            prev = seen_c3d_hooks[w.rva]
            errors.append(f"Duplicate C3D inline hook at 0x{w.rva:X}: {prev.file}({prev.label}) vs {w.file}({w.label})")
        else:
            seen_c3d_hooks[w.rva] = w
    sorted_c3d = sorted(contracts.c3d_write_intervals, key=lambda x: (x.rva, x.end))
    for i in range(len(sorted_c3d)):
        a = sorted_c3d[i]
        for j in range(i + 1, len(sorted_c3d)):
            b = sorted_c3d[j]
            if b.rva >= a.end:
                break
            errors.append(
                f"C3D write overlap [0x{a.rva:X}..0x{a.end:X}) {a.file}({a.label}) "
                f"vs [0x{b.rva:X}..0x{b.end:X}) {b.file}({b.label})"
            )

    if errors:
        return False, "; ".join(errors[:5]) + (f" (+{len(errors) - 5} more)" if len(errors) > 5 else "")
    return True, (
        f"0 collisions across {len(contracts.write_intervals)} write sites "
        f"({len(inline_hooks)} inline hooks), {len(contracts.c3d_write_intervals)} C3DDLL64 hooks, "
        f"and {len(contracts.routine_sigs)} TsmRoutineSig entries"
    )


def check_3_text_bytes(pe: PeFile, contracts: ExtractedContracts) -> Tuple[bool, str]:
    errors: List[str] = []
    checked = 0

    for bc in contracts.byte_checks:
        actual = pe.read_rva(bc.rva, len(bc.expected))
        checked += 1
        if actual != bc.expected:
            got = actual.hex() if actual else "<OOB>"
            errors.append(f"{bc.file} {bc.label} @0x{bc.rva:X}: expected {bc.expected.hex()}, got {got}")

    for sig in contracts.routine_sigs:
        actual = pe.read_rva(sig.rva, len(sig.expected))
        checked += 1
        if actual != sig.expected:
            got = actual.hex() if actual else "<OOB>"
            errors.append(f"{sig.file} TsmRoutineSig @0x{sig.rva:X}: expected {sig.expected.hex()}, got {got}")

    for cc in contracts.call_checks:
        insn = pe.read_rva(cc.site_rva, 5)
        checked += 1
        if not insn or insn[0] != 0xE8:
            got = insn.hex() if insn else "<OOB>"
            errors.append(f"{cc.file} {cc.label} @0x{cc.site_rva:X}: not E8 call ({got})")
            continue
        rel32 = struct.unpack_from("<i", insn, 1)[0]
        target = cc.site_rva + 5 + rel32
        if target != cc.target_rva:
            errors.append(f"{cc.file} {cc.label} @0x{cc.site_rva:X}: targets 0x{target:X}, expected 0x{cc.target_rva:X}")

    for pr in contracts.pick_ray_checks:
        actual = pe.read_rva(pr.site_rva, len(pr.expected))
        checked += 1
        if actual != pr.expected:
            got = actual.hex() if actual else "<OOB>"
            errors.append(f"{pr.file} pickRay @0x{pr.site_rva:X}: expected {pr.expected.hex()}, got {got}")

    for ic in contracts.iat_call_checks:
        checked += 1
        _verify_ff15_iat(pe, ic.site_rva, ic.target_rva, f"{ic.file} {ic.label}", errors)

    for site_rva, rel in contracts.presentation_sites:
        call_rva = site_rva - 6
        insn = pe.read_rva(call_rva, 6)
        checked += 1
        if not insn or insn[:2] != b"\xFF\x15":
            got = insn.hex() if insn else "<OOB>"
            errors.append(f"{rel} presentationSite @0x{site_rva:X}: preceding bytes not FF 15 ({got})")
            continue
        disp = struct.unpack_from("<i", insn, 2)[0]
        iat_slot = site_rva + disp
        sym = pe.iat_map.get(iat_slot, "")
        if "rand" not in sym.lower():
            errors.append(f"{rel} presentationSite @0x{site_rva:X}: IAT 0x{iat_slot:X} is '{sym}' (not rand/C3DRandom)")

    if len(contracts.c3d_byte_checks) != 13:
        errors.append(f"Expected 13 C3DDLL64.dll inline hook contracts (2 Wave/BMF + 11 Sound3D/2D), got {len(contracts.c3d_byte_checks)}")
    if contracts.c3d_byte_checks:
        c3d_path = pe.path.parent / "C3DDLL64.dll"
        if not c3d_path.is_file():
            errors.append(f"Missing C3DDLL64.dll next to {pe.path} for {len(contracts.c3d_byte_checks)} C3D byte check(s)")
        else:
            c3d_pe = PeFile(c3d_path)
            if c3d_pe.time_date_stamp != 0x6B05A4A4:
                errors.append(f"C3DDLL64.dll TimeDateStamp 0x{c3d_pe.time_date_stamp:08X} != expected 0x6B05A4A4")
            for bc in contracts.c3d_byte_checks:
                actual = c3d_pe.read_rva(bc.rva, len(bc.expected))
                checked += 1
                if actual != bc.expected:
                    got = actual.hex() if actual else "<OOB>"
                    errors.append(f"C3D {bc.file} {bc.label} @0x{bc.rva:X}: expected {bc.expected.hex()}, got {got}")
            # Also verify C3DDLL64.dll+0x167B3C operator new thunk used by WaveFile::ReadMMIO guard
            c3d_new_bytes = c3d_pe.read_rva(0x167B3C, 5)
            checked += 1
            if c3d_new_bytes != bytes.fromhex("E92F000000"):
                errors.append(f"C3DDLL64.dll C3D_RVA_OPERATOR_NEW @0x167B3C mismatch: got {c3d_new_bytes.hex() if c3d_new_bytes else '<OOB>'}")
            # Verify RIP-relative displacement targets in BuildRelocatedC3dRipStub hooks:
            c3d_xaudio_init = contracts.global_env.get("C3D_RVA_XAUDIO_INIT_FLAG", 0x1DDB78)
            c3d_sec_cookie = contracts.global_env.get("C3D_RVA_SECURITY_COOKIE", 0x1CEB98)
            for insn_rva, pfx_hex, insn_len, disp_off, exp_target, desc in (
                (0x0E96B6, "803d", 7, 2, c3d_xaudio_init, "SOUND3D::Play XAUDIO_INIT_FLAG"),
                (0x0E986C, "488b05", 7, 3, c3d_sec_cookie, "SOUND3D::Refresh SECURITY_COOKIE"),
                (0x0E9F86, "803d", 7, 2, c3d_xaudio_init, "SOUND2D::Play XAUDIO_INIT_FLAG"),
            ):
                insn = c3d_pe.read_rva(insn_rva, insn_len)
                checked += 1
                if not insn or not insn.startswith(bytes.fromhex(pfx_hex)):
                    errors.append(f"C3DDLL64.dll {desc} @0x{insn_rva:X}: prefix mismatch ({insn.hex() if insn else '<OOB>'})")
                else:
                    disp = struct.unpack_from("<i", insn, disp_off)[0]
                    target = insn_rva + insn_len + disp
                    if target != exp_target:
                        errors.append(f"C3DDLL64.dll {desc} @0x{insn_rva:X}: target 0x{target:X} != 0x{exp_target:X}")

    # Verify companion test probe & Frontline 0.6.3 (3835680832) third-party hook/splice .text contracts
    for probe_rva, probe_hex, probe_desc in (
        (0x32AEB0, "488BC4574883EC60488958104889681848897020", "coop_probe SimStep shared RVA"),
        (0x1D6680, "4053574881ECB800000083B9D805000000", "coop_probe BldStepPrePost shared RVA"),
        (0x1D5360, "488BC448895810488970184889782055", "blackbox_probe LivingTick shared RVA"),
        (0x0221F0, "C3CCCCCCCCCCCCCCCC", "blackbox_probe RET + 8B 0xCC .text alignment pad"),
        (0x2C6380, "4055574156488BEC4883EC4048C745E0FEFFFFFF", "FrontlineResources ResourceGet 20B prologue"),
        (0x2C4E90, "48896C241857415641574883EC30", "FrontlineResources resource price pass 14B prologue"),
        (0x19E190, "488BC448895818564881EC90000000", "FrontlineResources+RMP shared customhouse tick 15B prologue"),
        (0x419EC0, "488BC45541564157488BEC4883EC70", "frontline.dll vehicle_materials 15B prologue"),
        (0x418830, "40565741574883EC10410FB6F9410FB6F0", "frontline.dll vehicle_price 17B prologue"),
        (0x32B0A3, "E80873E2FF", "frontline.dll SimStep+0x1F3 CALL 0x1523B0 splice site"),
    ):
        exp_b = bytes.fromhex(probe_hex)
        act_b = pe.read_rva(probe_rva, len(exp_b))
        checked += 1
        if act_b != exp_b:
            errors.append(
                f"test_probes {probe_desc} @0x{probe_rva:X}: expected {exp_b.hex()}, got {act_b.hex() if act_b else '<OOB>'}"
            )

    if errors:
        return False, "; ".join(errors[:5]) + (f" (+{len(errors) - 5} more)" if len(errors) > 5 else "")
    return True, f"All {checked} .text byte/call/signature/presentation sites matched (0 mismatches)"


KNOWN_NON_IAT_8B_RVAS: Set[int] = {
    0x8B708C,  # RVA of .rdata string/table literal in engine_rva.h
    0x8BB3C8,  # SND_CLICK_NAME_RVA ("click" / config key string in .rdata)
}


def check_4_iat_resolution(pe: PeFile, contracts: ExtractedContracts) -> Tuple[bool, str]:
    iat_begin = pe.iat_rva
    iat_end = pe.iat_rva + pe.iat_size
    errors: List[str] = []

    non_iat_rvas = sorted({(rva, f, ln) for rva, f, ln in contracts.iat_literals
                           if not (iat_begin <= rva < iat_end) and rva not in KNOWN_NON_IAT_8B_RVAS})
    for rva, f, ln in non_iat_rvas:
        errors.append(f"Unexpected 0x8Bxxxx literal outside IAT [0x{iat_begin:X}..0x{iat_end:X}): 0x{rva:X} at {f}:{ln}")

    unique_rvas = sorted({rva for rva, _, _ in contracts.iat_literals if iat_begin <= rva < iat_end})
    for rva in unique_rvas:
        if rva not in pe.iat_map:
            errors.append(f"Unresolved IAT RVA 0x{rva:X}")

    expected_substrings = {
        0x8B1010: "C3DVECTOR3",
        0x8B1090: "GetPosition@C3D_TERRAIN",
        0x8B1098: "SetPosition@C3D_TERRAIN",
        0x8B1118: "C3DVec3Normalize",
        0x8B13D0: "C3DPath_GetFullPath",
        0x8B1518: "CreateManagedTexture",
        0x8B1528: "CalculateFinal",
        0x8B1538: "CalculateView",
        0x8B15D0: "GetNode@C3D_QUADTREE",
        0x8B1858: "GetPosition",
        0x8B1878: "CommonInterfaceGetButtonDown",
        0x8B18C8: "GetEntireMeshBoudingBox",
        0x8B18F0: "Collision@C3D_PANEL2D",
        0x8B18F8: "DrawFrom9Patch",
        0x8B1900: "Draw@C3D_PANEL2D",
        0x8B1908: "GetMouseSolid",
        0x8B1910: "PrintAllTexts",
        0x8B1920: "PrintLeftUnicode",
        0x8B1950: "GetMouseLeftPressAOff",
        0x8B1958: "GetMouseLeftPress",
        0x8B1998: "EndDraw@C3D_PANEL2D",
        0x8B19B8: "BeginDraw@C3D_PANEL2D",
        0x8B1AD0: "C3DRandom_Int",
        0x8B1AD8: "C3DRandom_Float",
        0x8B1C20: "PlaySound3D",
        0x8B1CC8: "GetControllerButtonPress",
        0x8B1D08: "Start@C3D_TIMER",
        0x8B1CA8: "GetClipHeightOffsetRealWithZoom",
        0x8B1D58: "GetValueExist",
        0x8B1D60: "GetValueString",
        0x8B1EC8: "CreateDevice@C3D_MIDDLEPOINT",
        0x8B1F80: "MaskTextureClose@C3D_TERRAIN",
        0x8B1F88: "MaskTextureOpen@C3D_TERRAIN",
        0x8B2008: "GetFragment",
        0x8B2058: "GetZDistance",
        0x8B22B0: "EditorAddCursorTreesSoviet",
        0x8B22E8: "PlaySound2D",
        0x8B2598: "ChangeValuesTo",
        0x8B25A0: "RestoreOriginalValues",
        0x8B25A8: "SaveOriginalValues",
        0x8B2830: "EnterCriticalSection",
        0x8B2858: "CreateEventW",
        0x8B30E8: "rand",
        0x8B3140: "SteamAPI_Shutdown",
    }
    for rva in unique_rvas:
        if rva not in expected_substrings:
            errors.append(f"Undeclared IAT slot 0x{rva:X} (sym='{pe.iat_map.get(rva, '')}') in expected_substrings")
    for rva, sub in expected_substrings.items():
        sym = pe.iat_map.get(rva, "")
        if sub not in sym:
            errors.append(f"IAT 0x{rva:X} expected '{sub}', got '{sym}'")

    if errors:
        return False, "; ".join(errors[:5]) + (f" (+{len(errors) - 5} more)" if len(errors) > 5 else "")
    return True, f"All {len(unique_rvas)} unique IAT 0x8Bxxxx slots in [0x{iat_begin:X}..0x{iat_end:X}) verified ({len(expected_substrings)} exact symbols)"


def _verify_ff15_iat(pe: PeFile, site_rva: int, expected_iat: int, desc: str, errs: List[str]) -> None:
    b = pe.read_rva(site_rva, 6)
    if not b or b[:2] != b"\xFF\x15":
        errs.append(f"{desc} @0x{site_rva:X}: not FF 15")
        return
    disp = struct.unpack_from("<i", b, 2)[0]
    target = site_rva + 6 + disp
    if target != expected_iat:
        errs.append(f"{desc} @0x{site_rva:X}: IAT 0x{target:X} != 0x{expected_iat:X}")


def _verify_rip_target(pe: PeFile, insn_rva: int, insn_len: int, prefix: bytes,
                       expected_rva: int, desc: str, errs: List[str]) -> None:
    b = pe.read_rva(insn_rva, insn_len)
    if not b or not b.startswith(prefix):
        errs.append(f"{desc} @0x{insn_rva:X}: prefix mismatch")
        return
    disp = struct.unpack_from("<i", b, len(prefix))[0]
    target = insn_rva + insn_len + disp
    if target != expected_rva:
        errs.append(f"{desc} @0x{insn_rva:X}: RIP target 0x{target:X} != 0x{expected_rva:X}")


def _has_forbidden_wrong_cargo_dtor(src_text: str) -> bool:
    return re.search(r"\b0x0*[fF]6520[uU]?\b", strip_cpp_comments(src_text)) is not None


def _has_border_stop_r14_dispatch(gc_src_text: str) -> bool:
    return re.search(
        r"CALL_ADD_BORDER_STOP\s*\)\s*\?\s*0x[fF]1[uU]?\s*:\s*0x[eE]1[uU]?",
        strip_cpp_comments(gc_src_text),
    ) is not None


def _has_depot_uncouple_r15_r14_prefix(gc_src_text: str) -> bool:
    return re.search(
        r"kDepotUncouplePrefix\s*\[\s*6\s*\]\s*=\s*\{\s*0x4[dD]\s*,\s*0x89\s*,\s*0x[fF]8\s*,\s*0x4[dD]\s*,\s*0x89\s*,\s*0x[fF]1\s*\}",
        strip_cpp_comments(gc_src_text),
    ) is not None


def verify_check5_negative_self_test() -> Tuple[bool, str]:
    if not _has_forbidden_wrong_cargo_dtor("const unsigned bad = 0x0F6520u;"):
        return False, "Check 5 negative self-test FAILED to catch forbidden 0x0F6520 reference"
    if _has_forbidden_wrong_cargo_dtor("// old wrong dtor was 0x0F6520\nconst unsigned ok = 0x124C10u;"):
        return False, "Check 5 negative self-test falsely flagged 0x0F6520 inside a comment"
    if _has_border_stop_r14_dispatch("r[2] = 0xE1;"):
        return False, "Check 5 negative self-test FAILED to catch missing CALL_ADD_BORDER_STOP -> 0xF1 dispatch"
    if _has_depot_uncouple_r15_r14_prefix("static const BYTE kDepotUncouplePrefix[6] = { 0x4D, 0x89, 0xE0, 0x4D, 0x89, 0xF1 };"):
        return False, "Check 5 negative self-test FAILED to catch wrong kDepotUncouplePrefix registers"
    return True, "Check 5 negative self-test caught simulated 0x0F6520, missing 0xF1 dispatch, and wrong depot prefix cleanly"


def check_5_register_contracts(pe: PeFile, tesmio_dir: Path) -> Tuple[bool, str]:
    errs: List[str] = []

    # 1. BUY_PRESS_SITE (0x852B02)..0x85302E + 0x422E60
    _verify_ff15_iat(pe, 0x852B02, 0x8B1958, "BUY_PRESS_SITE", errs)
    exact_bytes = [
        (0x852B10, bytes.fromhex("488B4C246880792000"), "BUY window mov rcx,[rsp+0x68]; cmp byte ptr [rcx+0x20],0"),
        (0x852B1F, bytes.fromhex("84DB"),               "BUY test bl,bl"),
        (0x852B39, bytes.fromhex("488B7C2470"),         "BUY type Capture mov rdi,[rsp+0x70]"),
        (0x852C6A, bytes.fromhex("440F2F8774860000"),   "BUY avail comiss xmm8,[rdi+0x8674]"),
        (0x852D07, bytes.fromhex("66450F2F96A8050000"), "BUY dollars comisd xmm10,[r14+0x5A8]"),
        (0x852D19, bytes.fromhex("66450F2F8EB0050000"), "BUY rubles comisd xmm9,[r14+0x5B0]"),
        (0x852DF1, bytes.fromhex("4C6344247C"),         "BUY container movsxd r8,[rsp+0x7C]"),
        (0x852EE5, bytes.fromhex("488B5C2470"),         "BUY type mov rbx,[rsp+0x70]"),
        (0x852F3F, bytes.fromhex("488D8B087B0000E855EA7DFF"), "BUY plane props lea rcx,[rbx+0x7B08]; call 0x0319A0"),
        (0x852F76, bytes.fromhex("4038B3D0860000"),     "BUY rail electric cmp byte ptr [rbx+0x86D0],sil"),
        (0x852FB8, bytes.fromhex("488B8310970000482B8308970000"), "BUY tags 0x9708/0x9710"),
        (0x852FD2, bytes.fromhex("488D15E32C0F00488D0D40BF1C00E86B49A2FF"), "BUY tram tag lea rdx,[tram]; lea rcx,[WORLD_RVA]; call 0x277950"),
        (0x85302E, bytes.fromhex("E82DFEBCFF"),         "BUY call 0x422E60"),
        (0x422E6F, bytes.fromhex("80793C00"),           "0x422E60 cmp [rcx+0x3C],0"),
        (0x422E7F, bytes.fromhex("4881C1B0FD0000"),     "0x422E60 add rcx,0xFDB0"),
        (0x422E98, bytes.fromhex("488D8BB0FD0000"),     "0x422E60 lea rcx,[rbx+0xFDB0]"),
        (0x422EB1, bytes.fromhex("488B8BA8FD0000"),     "0x422E60 mov rcx,[rbx+0xFDA8]"),
        (0x422EBB, bytes.fromhex("48C744242000000000"), "0x422E60 mov qword ptr [rsp+0x20],0"),
        (0x86F083, bytes.fromhex("4C8B4758"),           "CIT cur building mov r8,[rdi+0x58]"),
        (0x86F0A6, bytes.fromhex("4C8B8F90060000"),     "CIT dest building mov r9,[rdi+0x690]"),
        (0x86F0F5, bytes.fromhex("4C3B4F20"),           "CIT dest vs home cmp r9,[rdi+0x20]"),
        (0x27795A, bytes.fromhex("4C8B81A8280100488BDA4C2B81A0280100"), "FindTagId world+0x128A0/0x128A8"),
        (0x2779A0, bytes.fromhex("4D6BC044"),           "FindTagId stride 0x44"),
        (0x69BF2E, bytes.fromhex("4038BB181400007427"), "Farm vehicle camera-distance gate cmp [rbx+0x1418],dil; je +0x27"),
        (0x69C2CA, bytes.fromhex("F30F11BB440D0000"),   "Farm vehicle speed write movss [rbx+0x0D44],xmm7"),
        (0x32C1CA, bytes.fromhex("F3410F108600D30000"), "DetDisasters pre-check movss xmm0,[r14+0xD300]"),
    ]
    for rva, exp, desc in exact_bytes:
        got = pe.read_rva(rva, len(exp))
        if got != exp:
            errs.append(f"{desc} @0x{rva:X}: got {got.hex() if got else '<OOB>'}, expected {exp.hex()}")
    _verify_ff15_iat(pe, 0x422EC4, 0x8B22E8, "0x422E60 PlaySound2D", errs)
    if pe.read_cstr_rva(0x945CBC) != "tram":
        errs.append(f"0x945CBC sound tag literal != 'tram' (got {pe.read_cstr_rva(0x945CBC)!r})")
    if pe.read_cstr_rva(0x945CF0) != "purchase_vehicle":
        errs.append(f"0x945CF0 sound key literal != 'purchase_vehicle' (got {pe.read_cstr_rva(0x945CF0)!r})")

    # 2. DEPOT_MARK_RETURN (0x2CF213) + prolog 0x2CE7F0 (rbp - rsp == 0x100)
    prolog = pe.read_rva(0x2CE7F0, 26)
    if not prolog or prolog[:12] != bytes.fromhex("488BC4554154415541564157") or prolog[12:15] != b"\x48\x8D\xA8" or prolog[19:22] != b"\x48\x81\xEC":
        errs.append("0x2CE7F0 prolog frame mismatch")
    else:
        rbp_disp = struct.unpack_from("<i", prolog, 15)[0]
        sub_imm = struct.unpack_from("<I", prolog, 22)[0]
        # 5 pushes (0x28) + sub rsp, sub_imm => rsp = rax - 0x28 - sub_imm
        if rbp_disp - (-0x28 - sub_imm) != 0x100:
            errs.append(f"0x2CE7F0 rbp-rsp frame delta != 0x100 (rbp={rbp_disp}, sub=0x{sub_imm:X})")
    call_2cf20e = pe.read_rva(0x2CF20E, 5)
    if not call_2cf20e or call_2cf20e[0] != 0xE8 or (0x2CF20E + 5 + struct.unpack_from("<i", call_2cf20e, 1)[0]) != 0x42FC30:
        errs.append("0x2CF20E does not call 0x42FC30")
    if pe.read_rva(0x2CF216, 4) != bytes.fromhex("488B5DA8"):
        errs.append("0x2CF216 is not mov rbx,[rbp-0x58]")

    # 3. CountPopulation (0x339943..0x339BE3)
    pop_checks = [
        (0x339943, bytes.fromhex("4D2B9E60270100"), "CountPopulation CITIZENS_OFFSET 0x12760"),
        (0x339981, bytes.fromhex("448B921C070000"), "CountPopulation +0x71C"),
        (0x339991, bytes.fromhex("399A48070000"),   "CountPopulation +0x748"),
        (0x339999, bytes.fromhex("4C8B82C8000000"), "CountPopulation +0xC8"),
        (0x3399AF, bytes.fromhex("488B8818030000"), "CountPopulation +0x318"),
        (0x3399BB, bytes.fromhex("3899F80A0000"),   "CountPopulation +0xAF8"),
        (0x3399C7, bytes.fromhex("385A2D"),         "CountPopulation +0x2D"),
        (0x339BDC, bytes.fromhex("41FF86C0C70000"), "CountPopulation POPULATION_OFFSET 0xC7C0"),
    ]
    for rva, exp, desc in pop_checks:
        if pe.read_rva(rva, len(exp)) != exp:
            errs.append(f"{desc} @0x{rva:X} mismatch")

    # 4. FillingrStart (0x274416..0x274454)
    _verify_rip_target(pe, 0x274416, 7, bytes.fromhex("488B1D"), 0x9DDC80, "FillingrStart FILLING_OBJ_RVA", errs)
    b_lea = pe.read_rva(0x27443D, 7)
    if not b_lea or b_lea[:3] != bytes.fromhex("4C8D0D"):
        errs.append("FillingrStart @0x27443D not lea r9,[rip+disp]")
    else:
        str_rva = 0x27443D + 7 + struct.unpack_from("<i", b_lea, 3)[0]
        if pe.read_wstr_rva(str_rva) != "FillingrStart":
            errs.append(f"FillingrStart @0x27443D string mismatch at 0x{str_rva:X}")
    _verify_ff15_iat(pe, 0x27444A, 0x8B2858, "FillingrStart CreateEventW", errs)
    if pe.read_rva(0x274450, 4) != bytes.fromhex("48894360"):
        errs.append("FillingrStart @0x274450 is not mov [rbx+0x60],rax")

    # 5. CargoHalf dtor (0x124C10), RVA_STD_DEALLOCATE (0x001A90), AddStation zero-init (0x2D3DF1..0x2D3E16),
    #    HOOK_UNIVERSAL_RVA 0xC838 check (0x2F4E71), VehicleCopyTool (0x2CD486..0x2CDA56),
    #    GoThereTool (0x3E976D..0x3E9777), and JoinEdges (0x5672BF / 0x2F70EA)
    cargo_dtor_body = bytes.fromhex("488B89B00000004885C9742C")
    if pe.read_rva(0x124C1F, len(cargo_dtor_body)) != cargo_dtor_body:
        errs.append("CargoHalf dtor @0x124C1F (+0x0F) body signature mismatch")
    if pe.read_rva(0x001A90, 21) != bytes.fromhex("4883EC284C8BCA4883C8FF33D249F7F04C3BC87607"):
        errs.append("RVA_STD_DEALLOCATE @0x001A90 prologue/overflow-check mismatch")
    if pe.read_rva(0x001AAC, 4) != bytes.fromhex("4D0FAFC8"):
        errs.append("RVA_STD_DEALLOCATE @0x001AAC is not imul r9,r8")
    if pe.read_rva(0x2D3DF1, 5) != bytes.fromhex("B998010000"):
        errs.append("AddStation @0x2D3DF1 is not mov ecx,0x198")
    if pe.read_rva(0x2D3E03, 11) != bytes.fromhex("33D241B898010000488BC8"):
        errs.append("AddStation @0x2D3E03 zero-init setup (xor edx,edx; mov r8d,0x198; mov rcx,rax) mismatch")
    if pe.read_rva(0x2F4E71, 10) != bytes.fromhex("4180BD38C8000000753D"):
        errs.append("HOOK_UNIVERSAL_RVA @0x2F4E71 is not cmp byte ptr [r13+0xC838],0; jne +0x3D")
    if pe.read_rva(0x2CD486, 7) != bytes.fromhex("493BB638D30000"):
        errs.append("VehicleCopyTool @0x2CD486 is not cmp rsi,[r14+0xD338] (self-copy skip)")
    if pe.read_rva(0x5672D2, 7) != bytes.fromhex("488B9738010000"):
        errs.append("JoinEdges @0x5672D2 is not mov rdx,[rdi+0x138]")
    _verify_rip_target(pe, 0x2F70EA, 7, bytes.fromhex("44383D"), 0xA1EF20 + 0xC838,
                       "JoinEdges callee WORLD+0xC838 autoSearchOffices", errs)
    _verify_rip_target(pe, 0x28598C, 7, bytes.fromhex("488B0D"), 0x9E03F8,
                       "WORKSHOP_SELECTED_ITEM_RVA", errs)
    ws_act_cmp = pe.read_rva(0x28597F, 7)
    if not ws_act_cmp or ws_act_cmp[:2] != bytes.fromhex("803D") or ws_act_cmp[6] != 0 or \
       (0x28597F + 7 + struct.unpack_from("<i", ws_act_cmp, 2)[0]) != 0xA9EF51:
        errs.append("WORKSHOP_SELECTED_ACTIVE_RVA cmp @0x28597F mismatch")
    ws_act_clr = pe.read_rva(0x2859A1, 7)
    if not ws_act_clr or ws_act_clr[:2] != bytes.fromhex("C605") or ws_act_clr[6] != 0 or \
       (0x2859A1 + 7 + struct.unpack_from("<i", ws_act_clr, 2)[0]) != 0xA9EF51:
        errs.append("WORKSHOP_SELECTED_ACTIVE_RVA clr @0x2859A1 mismatch")
    load_stop_set = pe.read_rva(0x4D22DA, 7)
    if not load_stop_set or load_stop_set[:2] != bytes.fromhex("C605") or load_stop_set[6] != 1 or \
       (0x4D22DA + 7 + struct.unpack_from("<i", load_stop_set, 2)[0]) != 0xAA05B8:
        errs.append("LOADING_STOP_FLAG_RVA set @0x4D22DA mismatch")
    if pe.read_rva(0x17BF5B, 7) != bytes.fromhex("4839BB40020000"):
        errs.append("DestroyBuilding WND_BUILDING_PTR_OFFSET @0x17BF5B mismatch")
    if pe.read_rva(0x17BF8D, 7) != bytes.fromhex("83BB4802000008"):
        errs.append("DestroyBuilding WND_KIND_OFFSET @0x17BF8D mismatch")
    if pe.read_rva(0x17BF9A, 7) != bytes.fromhex("488B9B70020000"):
        errs.append("DestroyBuilding WND_SUB_PTR_OFFSET @0x17BF9A mismatch")
    if pe.read_rva(0x17BFB0, 7) != bytes.fromhex("482B8310020000"):
        errs.append("DestroyBuilding WND_SUB_BLDS_BEGIN_OFF @0x17BFB0 mismatch")
    if pe.read_rva(0x17BFA9, 7) != bytes.fromhex("488B8318020000"):
        errs.append("DestroyBuilding WND_SUB_BLDS_END_OFF @0x17BFA9 mismatch")
    direct_calls = [
        (0x2D3DF6, 0x890C14, "AddStation -> RVA_OPERATOR_NEW"),
        (0x2D3E0E, 0x8920D0, "AddStation -> memset(rec, 0, 0x198)"),
        (0x2D3E16, 0x169D80, "AddStation -> RVA_CARGO_RECORD_CTOR"),
        (0x5672BF, 0x2F68C0, "JoinEdges -> CreateMergedSite"),
        (0x2CD854, 0x219C00, "VehicleCopyTool -> vector<void*>::resize"),
        (0x2CD863, 0x46ED00, "VehicleCopyTool -> vector<CargoRec>::resize"),
        (0x2CD8AA, 0x6AF210, "VehicleCopyTool -> InitStopDefaults"),
        (0x2CD8C3, 0x1FBA40, "VehicleCopyTool -> CargoHalf::operator= (lower)"),
        (0x2CD8EA, 0x1FBA40, "VehicleCopyTool -> CargoHalf::operator= (upper)"),
        (0x2CDA2F, 0x124C10, "VehicleCopyTool -> CargoHalf::~CargoHalf (upper)"),
        (0x2CDA38, 0x124C10, "VehicleCopyTool -> CargoHalf::~CargoHalf (lower)"),
        (0x2CDA56, 0x4BDF90, "VehicleCopyTool -> LINE_PUT"),
        (0x3E976D, 0x124C10, "GoThereTool -> CargoHalf::~CargoHalf (upper)"),
        (0x3E9777, 0x124C10, "GoThereTool -> CargoHalf::~CargoHalf (lower)"),
        (0x8064D7, 0x421280, "CALL_DEPOT_ROW_UNCOUPLE -> 0x421280"),
        (0x806528, 0x420960, "CALL_DEPOT_ROW_COUPLE -> 0x420960"),
        (0x4A8D15, 0x0000D7B0, "RENDER_WORLD_CALL_RVA -> RENDER_WORLD_FN_RVA"),
        (0x32BEF0, 0x150420, "Late -> RVA_REFRESH_SYNC_BUILDINGS"),
        (0x31818F, 0x60F980, "BrushTools_Tree -> REFRESH_FOLIAGE_GRID_TREES_RVA"),
        (0x1CD91A, 0x60F980, "WoodcuttingPost -> REFRESH_FOLIAGE_GRID_TREES_RVA"),
        (0x41D9E3, 0x053860, "OrbitManagerStep SpaceSpy -> RVA_ACH_CTRL_CHECK_OR_TRIGGER"),
        (0x2D9A3A, 0x568EF0, "UniversalPlacement -> PREVIEW_ROUTE_RELEASE_RVA"),
        (0x2D9A5B, 0x46C270, "UniversalPlacement -> AUTO_CONN_VEC_CLEAR_RVA"),
        (0x6AF112, 0x6B4330, "VehicleClearSchedule -> RVA_VEH_CLEAR_PATH_NODES"),
    ]
    _verify_ff15_iat(pe, 0x11CE0C, 0x8B3140, "WinMain SteamAPI_Shutdown", errs)
    _verify_rip_target(pe, 0x2D9A54, 7, bytes.fromhex("488D0D"), 0x9E1588, "UniversalPlacement AUTO_CONN_CANDIDATES_VEC_RVA", errs)
    _verify_rip_target(pe, 0x2D9B73, 7, bytes.fromhex("488D15"), 0x8EF150, "UniversalPlacement BUILDING_SLOW_ROTATE str", errs)
    _verify_rip_target(pe, 0x2D9B7A, 7, bytes.fromhex("488D0D"), 0xA9EC50, "UniversalPlacement HUD_MOUSE_STATE_RVA", errs)
    _verify_ff15_iat(pe, 0x2D9B81, 0x8B1878, "UniversalPlacement CommonInterfaceGetButtonDown", errs)
    _verify_rip_target(pe, 0x526C9B, 7, bytes.fromhex("488B0D"), 0xA2E698, "fcaf0 SNAP_TARGET_PTR 0xA2E698", errs)
    if pe.read_cstr_rva(0x8EF150) != "BUILDING_SLOW_ROTATE":
        errs.append(f"0x8EF150 input binding literal != 'BUILDING_SLOW_ROTATE' (got {pe.read_cstr_rva(0x8EF150)!r})")
    wave1_v37_bytes = [
        (0x568EF0, bytes.fromhex("4056415441574883ec20"), "PREVIEW_ROUTE_RELEASE_RVA @0x568EF0 prologue"),
        (0x46C270, bytes.fromhex("48895c24084889742410574883ec20"), "AUTO_CONN_VEC_CLEAR_RVA @0x46C270 prologue"),
        (0x2D9A30, bytes.fromhex("8d5020498b8d40f80000"), "UniversalPlacement cand+0x20 & roadMgr+0xF840"),
        (0x58FF30, bytes.fromhex("40535641564883ec70488b81080b00004d8bf0482b81000b"), "FN_NET_COLLISION_A_RVA @0x58FF30 +0xB00 shortlist"),
        (0x58F870, bytes.fromhex("488bc4554154415541564157488d68a94881ecc0000000"), "FN_NET_COLLISION_POWER_RVA @0x58F870 prologue"),
        (0x2F4308, bytes.fromhex("49898540f70000"), "Phase3 HOVER_PORT_BUILDING_RVA (0xA2E660 = WORLD+0xF740)"),
        (0x2F4324, bytes.fromhex("41898d48f70000"), "Phase3 HOVER_PORT_INDEX_RVA (0xA2E668 = WORLD+0xF748)"),
        (0x3EFE02, bytes.fromhex("48899f70f70000"), "HoverSlot1 HOVER_SLOT1_NODE_RVA (0xA2E690 = WORLD+0xF770)"),
        (0x3EFE10, bytes.fromhex("48898768f70000"), "HoverSlot1 HOVER_SLOT1_EDGE_RVA (0xA2E688 = WORLD+0xF768)"),
        (0x3F1D1A, bytes.fromhex("4889b778f70000"), "DragSnap SNAP_TARGET_PTR_OFFSET (0xA2E698 = WORLD+0xF778)"),
        (0x6B4330, bytes.fromhex("48895c241048896c2418488974242057415441564883ec20"), "RVA_VEH_CLEAR_PATH_NODES @0x6B4330 prologue"),
        (0x6CEB20, bytes.fromhex("498b87800600004c3904d0741d"), "RoadVehicleStep @0x6CEB20 stop-building scan (+0x680 vs +0x610)"),
        (0x2CFE2F, bytes.fromhex("83b96803000014"), "BldPick fallthrough @0x2CFE2F cmp [rcx+0x368],0x14"),
        (0x2D00D9, bytes.fromhex("488b86c01b0100"), "BldPick loop continue @0x2D00D9 mov rax,[rsi+0x11BC0]"),
    ]
    for rva, exp, desc in wave1_v37_bytes:
        if pe.read_rva(rva, len(exp)) != exp:
            errs.append(f"{desc} @0x{rva:X} mismatch")
    _verify_ff15_iat(pe, 0x0000E069, 0x8B1090, "RenderWorld wireframe GetPosition (pre)", errs)
    _verify_ff15_iat(pe, 0x0000E0A9, 0x8B1098, "RenderWorld wireframe SetPosition (pre)", errs)
    _verify_ff15_iat(pe, 0x0000E12E, 0x8B1090, "RenderWorld wireframe GetPosition (post)", errs)
    _verify_ff15_iat(pe, 0x0000E16E, 0x8B1098, "RenderWorld wireframe SetPosition (post)", errs)
    if pe.read_rva(0x054960, 24) != bytes.fromhex("48895c2408574883ec20488b4108488bfa488bd9483bd073"):
        errs.append("RVA_VEC_PTR_PUSH_BACK @0x054960 prologue mismatch")
    if pe.read_rva(0x150420, 23) != bytes.fromhex("488bc4554154415541564157488d68884881ec50010000"):
        errs.append("RVA_REFRESH_SYNC_BUILDINGS @0x150420 prologue mismatch")
    for site_rva, expected_target, desc in direct_calls:
        insn = pe.read_rva(site_rva, 5)
        if not insn or insn[0] != 0xE8:
            errs.append(f"{desc} @0x{site_rva:X}: not E8 call")
        else:
            actual_target = site_rva + 5 + struct.unpack_from("<i", insn, 1)[0]
            if actual_target != expected_target:
                errs.append(f"{desc} @0x{site_rva:X}: targets 0x{actual_target:X} != 0x{expected_target:X}")
    rep_dir = tesmio_dir / "RepublicMP"
    for ext in ("*.cpp", "*.h"):
        for src_path in sorted(rep_dir.rglob(ext)):
            if any(part in src_path.parts for part in ("tests", "third_party")):
                continue
            if _has_forbidden_wrong_cargo_dtor(src_path.read_text(encoding="utf-8", errors="replace")):
                rel_src = src_path.relative_to(rep_dir).as_posix()
                errs.append(f"Forbidden wrong destructor RVA 0x0F6520 referenced in {rel_src}")

    # 6. Return-skip & depot-row relay register contracts: CALL_ADD_BORDER_STOP (0x81873A / 0x818A2C -> r14),
    #    CALL_DELETE_STOP (0x818D5D -> skip 0x50 to [r14+0x264]=-1), CALL_INVITE_CITIZENS (0x734FDE..0x735C0E -> r12),
    #    and CALL_DEPOT_ROW_UNCOUPLE (0x8064D7 -> r15/r14 hoveredResolved/hoveredRaw)
    border_checks = [
        (0x806318, bytes.fromhex("4D8BFE4C8975B0"),         "DepotRowUncouple mov r15,r14 + spill [rbp-0x50]"),
        (0x80632B, bytes.fromhex("4D8B8698030000"),         "DepotRowUncouple mov r8,[r14+0x398] (parent)"),
        (0x818726, bytes.fromhex("4533C9458B8664020000"), "AddSovietBorderStop xor r9d + mov r8d,[r14+0x264]"),
        (0x81892E, bytes.fromhex("4983BF4817000000"),     "AddSovietBorderStop skip+0x1EF target"),
        (0x818A18, bytes.fromhex("4533C9458B8664020000"), "AddWesternBorderStop xor r9d + mov r8d,[r14+0x264]"),
        (0x818C1E, bytes.fromhex("4983BF4817000000"),     "AddWesternBorderStop skip+0x1ED target"),
        (0x818DB2, bytes.fromhex("41C78664020000FFFFFFFF"), "DeleteStop skip+0x50 target mov [r14+0x264],-1"),
        (0x7350DF, bytes.fromhex("498BD4"),               "InviteCitizens(USD) mov rdx,r12"),
        (0x73553B, bytes.fromhex("498BD4"),               "InviteCitizens(tut) mov rdx,r12"),
        (0x735757, bytes.fromhex("498BD4"),               "InviteCitizens(RUB) mov rdx,r12"),
        (0x735C85, bytes.fromhex("498BD4"),               "InviteCitizens(exp) mov rdx,r12"),
        (0x41D9E8, bytes.fromhex("488B4E2841FFC7"),       "OrbitManagerStep SpaceSpy ret + inc r15d"),
    ]
    for rva, exp, desc in border_checks:
        if pe.read_rva(rva, len(exp)) != exp:
            errs.append(f"{desc} @0x{rva:X} mismatch")
    gc_path = rep_dir / "lockstep" / "game_calls.cpp"
    if gc_path.is_file():
        gc_raw = gc_path.read_text(encoding="utf-8", errors="replace")
        if not _has_border_stop_r14_dispatch(gc_raw):
            errs.append("game_calls.cpp return-skip relay missing CALL_ADD_BORDER_STOP -> r14 (0xF1) dispatch")
        if not _has_depot_uncouple_r15_r14_prefix(gc_raw):
            errs.append("game_calls.cpp CALL_DEPOT_ROW_UNCOUPLE missing mov r8,r15; mov r9,r14 prefix")

    if errs:
        return False, "; ".join(errs[:5]) + (f" (+{len(errs) - 5} more)" if len(errs) > 5 else "")
    return True, "All 6 register/stack contracts (BUY_PRESS, DEPOT_MARK, CountPopulation, FillingrStart, CargoHalf/StdDealloc/AddStation/VehicleCopy/JoinEdges/0xC838, AddBorderStop/DepotRow/InviteCitizens) verified"


def check_6_citizen_init_coverage(pe: PeFile, contracts: ExtractedContracts) -> Tuple[bool, str]:
    text_sec = pe.section_by_name(".text")
    if not text_sec:
        return False, "Missing .text section"
    target_rva = 0x865C00
    expected_patched = {0x31BAA7, 0x4CCF16, 0x7A1AEE, 0x7F9CE3, 0x865AD2}
    sim_allowlist = {0x8766A6, 0x8766B2}

    missing_in_src = expected_patched - contracts.session_citizen_init_sites
    if missing_in_src:
        return False, f"session_patches.cpp missing citizen init sites: {[hex(x) for x in sorted(missing_in_src)]}"

    raw = pe.data[text_sec.raw_offset:text_sec.raw_offset + min(text_sec.virtual_size, text_sec.raw_size)]
    va = text_sec.virtual_address
    callers: List[int] = []
    for i in range(len(raw) - 4):
        op = raw[i]
        if op == 0xE8 or op == 0xE9:
            site_rva = va + i
            rel32 = struct.unpack_from("<i", raw, i + 1)[0]
            if site_rva + 5 + rel32 == target_rva:
                callers.append(site_rva)

    allowed = contracts.session_citizen_init_sites | sim_allowlist
    unexpected = [c for c in callers if c not in allowed]
    if not callers:
        return False, f"Found 0 callers of 0x{target_rva:X} in .text (unexpected)"
    if unexpected:
        return False, f"Uncovered callers of 0x{target_rva:X}: {[hex(x) for x in unexpected]}"

    return True, (
        f"All {len(callers)} callers of CITIZEN_INIT_RVA (0x{target_rva:X}) accounted for "
        f"({len(contracts.session_citizen_init_sites)} patched + {len(sim_allowlist)} sim)"
    )


# ---------------------------------------------------------------------------
# Check 7 (MSVC x64 Decorated IAT ABI) & Check 8 (Struct-Offset Anchors)
# ---------------------------------------------------------------------------

def _consume_msvc_name_or_template(s: str, pos: int) -> int:
    # Qualified name ends at @@ or at a nested scope backref @<digit>@ (e.g. FRAGMENT@1@)
    m = re.search(r"@@|@\d@", s[pos:])
    return pos + m.end() if m else len(s)


def _decode_msvc_type(s: str, pos: int, backrefs: List[str], record_backref: bool = True) -> Tuple[str, int, str]:
    """Return (abi_class, next_pos, canonical_token).
    abi_class is one of: VOID, BOOL, INT, PTR, XMM, VARARG.
    """
    if pos >= len(s):
        raise ValueError(f"Unexpected end of mangled type in '{s}'")
    ch = s[pos]
    if ch in "0123456789":
        idx = int(ch)
        if idx >= len(backrefs):
            raise ValueError(f"Backref '{ch}' out of range in '{s}' (table={backrefs})")
        ref_tok = backrefs[idx]
        # Re-classify canonical referenced token without adding a duplicate backref entry
        cls, _, _ = _decode_msvc_type(ref_tok, 0, backrefs, record_backref=False)
        return cls, pos + 1, ref_tok

    if ch == "X":
        return "VOID", pos + 1, "X"
    if ch in "HIJK":
        return "INT", pos + 1, ch
    if ch == "M" or ch == "N":
        return "XMM", pos + 1, ch
    if ch == "_":
        if pos + 1 >= len(s):
            raise ValueError(f"Truncated '_' type in '{s}'")
        sub = s[pos:pos + 2]
        if sub == "_N":
            if record_backref and sub not in backrefs:
                backrefs.append(sub)
            return "BOOL", pos + 2, sub
        if sub in ("_J", "_K", "_W"):
            if record_backref and sub not in backrefs:
                backrefs.append(sub)
            return "INT", pos + 2, sub
        raise ValueError(f"Unsupported '_' type '{sub}' in '{s}'")
    if ch == "Z":
        return "VARARG", pos + 1, "Z"

    if s[pos:pos + 2] == "W4":  # enum (underlying int)
        end = _consume_msvc_name_or_template(s, pos + 2)
        tok = s[pos:end]
        if record_backref and tok not in backrefs:
            backrefs.append(tok)
        return "INT", end, tok

    # Multi-char types recorded in MSVC parameter backref table
    if ch in ("V", "U", "T"):  # struct/class/union passed by value
        end = _consume_msvc_name_or_template(s, pos + 1)
        tok = s[pos:end]
        if record_backref and tok not in backrefs:
            backrefs.append(tok)
        # In x64 ABI, structs != 1/2/4/8 bytes (e.g. C3DVECTOR3=12B, C3DVECTOR4=16B, C3DRECT=16B) pass via pointer in GPR.
        return "PTR", end, tok

    if ch == "?":
        # Return-value ?A[VUT]<Name>@@ or CV-qualified ?A...
        if s[pos:pos + 2] == "?A" and pos + 2 < len(s) and s[pos + 2] in "VUT":
            end = _consume_msvc_name_or_template(s, pos + 3)
            tok = s[pos:end]
            return "UDT_RET", end, tok
        raise ValueError(f"Unsupported '?' type at {pos} in '{s}'")

    if s[pos:pos + 2] in ("PE", "PA", "AE", "QE"):
        # Pointer / reference: P E [A|B|C|D] <pointee> or Q E ...
        p = pos + 2
        if p < len(s) and s[p] in "ABCD":
            p += 1
        # Decode pointee without polluting parameter backrefs on primitives inside pointer
        if p < len(s) and s[p] in "0123456789":
            p += 1
        elif p < len(s) and s[p] == "_":
            p += 2
        elif p < len(s) and s[p] in "VUT":
            p = _consume_msvc_name_or_template(s, p + 1)
        elif p < len(s) and s[p] in "XHIJKMNDF":
            p += 1
        elif p < len(s) and s[p:p + 2] == "AV" or s[p:p + 2] == "BV":
            p = _consume_msvc_name_or_template(s, p + 2)
        else:
            p += 1
        tok = s[pos:p]
        if record_backref and tok not in backrefs:
            backrefs.append(tok)
        return "PTR", p, tok

    if ch in "AE" and pos + 1 < len(s):
        p = pos + 1
        if s[p] in "VUT":
            p = _consume_msvc_name_or_template(s, p + 1)
        else:
            p += 1
        tok = s[pos:p]
        if record_backref and tok not in backrefs:
            backrefs.append(tok)
        return "PTR", p, tok

    raise ValueError(f"Unsupported mangled type token at '{s[pos:]}' in '{s}'")


def decode_msvc_x64_mangled(sym: str) -> Tuple[str, List[str], bool]:
    """Decode MSVC x64 C++ mangled symbol into (ret_abi_class, param_abi_classes, is_variadic)."""
    idx = sym.find("@@")
    if not sym.startswith("?") or idx < 0:
        raise ValueError(f"Not an MSVC C++ mangled symbol: {sym}")
    rest = sym[idx + 2:]
    if rest.startswith(("QEAA", "UEAA", "AEAA", "QEBA", "AEBA")):
        has_this = True
        sig = rest[4:]
    elif rest.startswith(("YA", "SA")):
        has_this = False
        sig = rest[2:]
    else:
        raise ValueError(f"Unsupported calling/method qualifier '{rest}' in '{sym}'")

    backrefs: List[str] = []
    ret_cls, pos, _ = _decode_msvc_type(sig, 0, backrefs, record_backref=False)
    params: List[str] = []
    if has_this:
        params.append("PTR")  # this in RCX
    if ret_cls == "UDT_RET":
        # Non-scalar UDT return: hidden out-ptr in RDX, returns out-ptr in RAX (PTR)
        params.append("PTR")
        ret_cls = "PTR"

    is_variadic = False
    if pos < len(sig) and sig[pos] == "X":
        # Member or free function taking (void)
        pos += 1
    else:
        while pos < len(sig):
            ch = sig[pos]
            if ch == "@":
                pos += 1
                break
            if ch == "Z":
                pos += 1
                if pos == len(sig):
                    break
            p_cls, pos, _ = _decode_msvc_type(sig, pos, backrefs, record_backref=True)
            if p_cls == "VARARG":
                is_variadic = True
                break
            params.append(p_cls)
    return ret_cls, params, is_variadic


def _classify_cpp_type(t: str) -> str:
    s = re.sub(r"\s+", " ", t.strip())
    if s == "...":
        return "VARARG"
    if s == "void":
        return "VOID"
    if "*" in s or "[" in s:
        return "PTR"
    # Strip qualifiers
    base = re.sub(r"\b(?:const|volatile|struct|enum|class)\b", "", s)
    base = re.sub(r"\s+", " ", base).strip()
    if base in ("bool", "unsigned char", "signed char", "char", "uint8_t", "int8_t", "BYTE", "BOOLEAN"):
        return "BOOL"
    if base in ("int", "unsigned", "unsigned int", "long", "unsigned long", "int32_t", "uint32_t",
                "short", "unsigned short", "int16_t", "uint16_t", "size_t", "uintptr_t", "__int64",
                "unsigned __int64", "long long", "unsigned long long", "int64_t", "uint64_t", "DWORD", "ULONG"):
        return "INT"
    if base in ("float", "double"):
        return "XMM"
    if re.search(r"\(\s*\*\s*\)", s):
        return "PTR"
    raise ValueError(f"Unrecognized C++ ABI type '{t}'")


def _parse_cpp_typedef_or_fn(src: str, name: str, kind: str) -> Tuple[str, List[str], bool]:
    if kind == "typedef":
        pat = re.compile(
            rf"typedef\s+([A-Za-z0-9_\s\*]+?)\s*\(\s*(?:__[A-Za-z0-9_]+\s*)?\*\s*{re.escape(name)}\s*\)\s*\(([^;]*)\)\s*;"
        )
    else:
        pat = re.compile(
            rf"\b(?:static\s+)?([A-Za-z0-9_\s\*]+?)\s+(?:__[A-Za-z0-9_]+\s+)?{re.escape(name)}\s*\(([^)]*)\)"
        )
    m = pat.search(src)
    if not m:
        raise ValueError(f"Could not locate C++ {kind} '{name}'")
    ret_raw = re.sub(r"\b(?:__declspec\s*\([^)]*\)|static|inline)\b", "", m.group(1)).strip()
    ret_cls = _classify_cpp_type(ret_raw)
    args_str = m.group(2).strip()
    params: List[str] = []
    is_variadic = False
    if args_str and args_str != "void":
        for a in split_top_level_commas(args_str):
            a_s = a.strip()
            if a_s == "...":
                is_variadic = True
                continue
            # Strip trailing identifier name if present (e.g. "const float* pos" vs "const float*" vs "const float pos[3]")
            a_arr = re.match(r"^(.*\S)\s+[A-Za-z_][A-Za-z0-9_]*\s*(\[[^\]]*\])?$", a_s)
            if a_arr and "*" not in a_s.split()[-1]:
                # Keep array decay "[3]" if present
                t_only = a_arr.group(1) + ("*" if a_arr.group(2) else "")
            else:
                t_only = a_s
            params.append(_classify_cpp_type(t_only))
    return ret_cls, params, is_variadic


def _check_one_abi_binding(mangled_sym: str, cpp_ret: str, cpp_params: List[str], cpp_var: bool, desc: str) -> Optional[str]:
    exp_ret, exp_params, exp_var = decode_msvc_x64_mangled(mangled_sym)
    if cpp_var != exp_var:
        return f"{desc} ({mangled_sym}): variadic mismatch (cpp={cpp_var}, mangled={exp_var})"
    if len(cpp_params) != len(exp_params):
        return f"{desc} ({mangled_sym}): param count mismatch (cpp={len(cpp_params)} {cpp_params}, mangled={len(exp_params)} {exp_params})"
    # Normalize INT/BOOL return vs PTR return strictly: pointers must match PTR; VOID matches VOID; XMM matches XMM.
    def compat(a: str, b: str, is_param: bool) -> bool:
        if a == b:
            return True
        if a in ("INT", "BOOL") and b in ("INT", "BOOL"):
            return True
        # Note: PTR vs BOOL/INT is STRICTLY rejected (catches unsigned char vs const char*!)
        if not is_param and a in ("PTR",) and b in ("PTR",):
            return True
        return False
    if not compat(cpp_ret, exp_ret, False):
        return f"{desc} ({mangled_sym}): return ABI mismatch (cpp={cpp_ret}, mangled={exp_ret})"
    for idx, (ca, ea) in enumerate(zip(cpp_params, exp_params), 1):
        if not compat(ca, ea, True):
            return f"{desc} ({mangled_sym}): param #{idx} ABI mismatch (cpp={ca}, mangled={ea})"
    return None


def verify_check7_negative_self_test() -> Tuple[bool, str]:
    bad_src = "typedef bool (__fastcall* FnPlaySound2DBad)(void* mgr, const char* name, unsigned char loop, float vol, unsigned char badTag);"
    cpp_ret, cpp_params, cpp_var = _parse_cpp_typedef_or_fn(bad_src, "FnPlaySound2DBad", "typedef")
    err = _check_one_abi_binding("?PlaySound2D@C3D_SOUNDMANAGER@@QEAA_NPEAD_NM0@Z", cpp_ret, cpp_params, cpp_var, "self_test")
    if err is None or "param #5 ABI mismatch" not in err:
        return False, f"Check 7 negative self-test FAILED to catch bad 5th param! err={err!r}"
    return True, f"Negative ABI self-test caught simulated bug cleanly ({err})"


def verify_c3d_hook_negative_self_test() -> Tuple[bool, str]:
    fake = ExtractedContracts([], [], [], [], [], [], [], [], [], set())
    fake.c3d_write_intervals = [
        WriteInterval(0x0E9C50, 15, "inline_hook", "C3D_SOUND3D::IsPlaying", "core/c3d_guards.cpp"),
        WriteInterval(0x0E9C58, 15, "inline_hook", "simulated_overlap", "core/c3d_guards.cpp"),
    ]
    ok, msg = check_2_collisions(fake)
    if ok or "C3D write overlap" not in msg:
        return False, f"C3D hook collision negative self-test FAILED to detect overlap! ok={ok} msg={msg!r}"
    return True, f"Negative C3D hook collision self-test caught simulated overlap cleanly ({msg})"


def check_7_iat_abi(pe: PeFile, tesmio_dir: Path) -> Tuple[bool, str]:
    rep_dir = tesmio_dir / "RepublicMP"
    iat_syms = {sym.split("!", 1)[1] for sym in pe.iat_map.values() if "!" in sym}
    errors: List[str] = []

    # (rel_cpp_path, mangled_symbol, kind='typedef'|'fn', identifier)
    bindings: List[Tuple[str, str, str, str]] = [
        ("core/c3d_guards.cpp", "?GetNode@C3D_QUADTREE@@QEAAPEAVC3D_QUADTREE_NODE@@H@Z", "typedef", "QuadtreeGetNodeFn"),
        ("core/c3d_guards.cpp", "?CreateDevice@C3D_MIDDLEPOINT@@QEAAPEAVC3DAPI_DEVICE@@W4_C3DAPI_DEVICE_TYPE@@@Z", "typedef", "CreateDeviceFn"),
        ("session/mod_sync.cpp", "?C3DPath_GetFullPath@@YAXPEADPEBD@Z", "typedef", "FnC3dPathGetFullPath"),
        ("lockstep/purchase.cpp", "?GetEntireMeshBoudingBox@C3D_MESH@@QEAA?AVC3DBBOX@@XZ", "typedef", "FnGetEntireMeshBoudingBox"),
        ("determinism/determinism.cpp", "?C3DRandom_Int@@YAII@Z", "typedef", "RandIntFn"),
        ("determinism/determinism.cpp", "?C3DRandom_Float@@YAMMM@Z", "typedef", "RandFloatFn"),
        ("determinism/determinism.cpp", "?C3DRandom_Double@@YANNN@Z", "typedef", "RandDoubleFn"),
        ("determinism/determinism.cpp", "?C3DRandom_Start@@YAXXZ", "typedef", "RandStartFn"),
        ("determinism/determinism.cpp", "?Stop@C3D_TIMER@@QEAAXXZ", "typedef", "TimerStopFn"),
        ("determinism/determinism.cpp", "?Start@C3D_TIMER@@QEAAXXZ", "typedef", "TimerStopFn"),
        ("determinism/determinism.cpp", "?GetKeyDown@C3D_INPUT@@QEAA_NH@Z", "typedef", "GetKeyDownFn"),
        ("determinism/sim_patches.cpp", "?SaveOriginalValues@C3D_MATERIAL@@QEAAXXZ", "typedef", "C3dSaveOriginalValuesFn"),
        ("determinism/sim_patches.cpp", "?ChangeValuesTo@C3D_MATERIAL@@QEAAXVC3DVECTOR4@@@Z", "typedef", "C3dChangeValuesToFn"),
        ("determinism/sim_patches.cpp", "?RestoreOriginalValues@C3D_MATERIAL@@QEAAXXZ", "typedef", "C3dRestoreOriginalValuesFn"),
        ("determinism/sim_patches.cpp", "?Render@C3D_MESH@@QEAAXH_N0HHPEAVC3DAPI_SHADERS@@0PEAVC3DAPI_BUFFER@@II2IIM@Z", "typedef", "C3dMeshRenderFn"),
        ("determinism/sim_patches.cpp", "?GetPosition@C3D_TERRAIN@@QEAA?AVC3DVECTOR3@@XZ", "typedef", "TerrainGetPosFn"),
        ("determinism/sim_patches.cpp", "?SetPosition@C3D_TERRAIN@@QEAAXVC3DVECTOR3@@@Z", "typedef", "TerrainSetPosFn"),
        ("determinism/held_frame.cpp", "?GetFragment@C3D_BUILDING@@QEAAPEAUFRAGMENT@1@HH@Z", "typedef", "FragmentFn"),
        ("determinism/held_frame.cpp", "?GetNode@C3D_QUADTREE@@QEAAPEAVC3D_QUADTREE_NODE@@H@Z", "typedef", "GetNodeFn"),
        ("determinism/held_frame.cpp", "?GetPosition@C3D_NODE@@QEAA?AVC3DVECTOR3@@XZ", "typedef", "PositionFn"),
        ("determinism/held_frame.cpp", "?GetZDistance@C3D_CAMERA@@QEAAMPEAVC3DVECTOR3@@@Z", "typedef", "ZDistanceFn"),
        ("game/input_block.cpp", "?GetMouseLeftPress@C3D_INPUT@@QEAA_NXZ", "typedef", "BoolNoArgFn"),
        ("game/input_block.cpp", "?GetMouseLeftPressAOff@C3D_INPUT@@QEAA_NXZ", "typedef", "BoolNoArgFn"),
        ("game/input_block.cpp", "?GetMouseLeftDown@C3D_INPUT@@QEAA_NXZ", "typedef", "BoolNoArgFn"),
        ("game/input_block.cpp", "?GetMouseRightPress@C3D_INPUT@@QEAA_NXZ", "typedef", "BoolNoArgFn"),
        ("game/input_block.cpp", "?GetMouseRightPressAOff@C3D_INPUT@@QEAA_NXZ", "typedef", "BoolNoArgFn"),
        ("game/input_block.cpp", "?GetMouseRightDown@C3D_INPUT@@QEAA_NXZ", "typedef", "BoolNoArgFn"),
        ("game/input_block.cpp", "?GetMouseMiddleDown@C3D_INPUT@@QEAA_NXZ", "typedef", "BoolNoArgFn"),
        ("game/input_block.cpp", "?GetKeyDown@C3D_INPUT@@QEAA_NH@Z", "typedef", "BoolIntFn"),
        ("game/input_block.cpp", "?GetKeyPress@C3D_INPUT@@QEAA_NH@Z", "typedef", "BoolIntFn"),
        ("game/input_block.cpp", "?CommonInterfaceGetButtonDown@C3D_INPUT@@QEAA_NPEAD@Z", "typedef", "BoolStrFn"),
        ("game/input_block.cpp", "?CommonInterfaceGetButtonPress@C3D_INPUT@@QEAA_NPEAD@Z", "typedef", "BoolStrFn"),
        ("game/input_block.cpp", "?CommonInterfaceGetAxisValue@C3D_INPUT@@QEAAMPEADPEAHMM@Z", "typedef", "AxisValueFn"),
        ("game/input_block.cpp", "?GetMouseRelative@C3D_INPUT@@QEAA?AVC3DVECTOR3@@XZ", "typedef", "VecFn"),
        ("game/input_block.cpp", "?GetMouseSolid@C3D_INPUT@@QEAA?AVC3DVECTOR3@@XZ", "typedef", "VecFn"),
        ("game/input_block.cpp", "?GetMouseSolidWithInvZoom@C3D_INPUT@@QEAA?AVC3DVECTOR3@@XZ", "typedef", "VecFn"),
        ("game/imgui_hook.cpp", "?GetMouseSolid@C3D_INPUT@@QEAA?AVC3DVECTOR3@@XZ", "typedef", "FnTestbedGetMousePos"),
        ("lockstep/commands.cpp", "?PlaySound2D@C3D_SOUNDMANAGER@@QEAA_NPEAD_NM0@Z", "fn", "Commands_OnPlaySound2D"),
        ("lockstep/commands.cpp", "?PlaySound3D@C3D_SOUNDMANAGER@@QEAA_NPEADVC3DVECTOR3@@_NM@Z", "fn", "Commands_OnPlaySound3D"),
        ("lockstep/purchase.cpp", "?GetValueExist@C3D_CONFIGURATOR@@QEAA_NPEAD@Z", "typedef", "FnHasSound"),
        ("lockstep/purchase.cpp", "?GetValueString@C3D_CONFIGURATOR@@QEAAPEADPEAD@Z", "typedef", "FnGetSound"),
        ("lockstep/purchase.cpp", "?PlaySound2D@C3D_SOUNDMANAGER@@QEAA_NPEAD_NM0@Z", "typedef", "FnPlaySound2D"),
        ("ui/native_menu.cpp", "?CreateManagedTexture@C3D_MIDDLEPOINT@@QEAAPEAVC3DAPI_TEXTURE@@PEBD@Z", "typedef", "FnCreateManagedTex"),
        ("ui/native_menu.cpp", "?PrintLeftUnicode@C3D_FONTMANAGER@@QEAAXPEAVC3D_FONT@@MMKPEB_WZZ", "typedef", "FnDrawTextFmt"),
        ("ui/native_menu.cpp", "?DrawFrom9Patch@C3D_PANEL2D@@QEAAXUC3DRECT@@MMMMMM@Z", "typedef", "FnDrawBox"),
        ("ui/native_menu.cpp", "?Draw@C3D_PANEL2D@@QEAAXMMMMM_N@Z", "typedef", "FnPanelDraw"),
        ("ui/native_menu.cpp", "?GetMouseSolid@C3D_INPUT@@QEAA?AVC3DVECTOR3@@XZ", "typedef", "FnGetMousePos"),
        ("ui/native_menu.cpp", "?GetClipHeightOffsetRealWithZoom@C3D_PANEL2D@@QEAAMXZ", "typedef", "FnGetGuiYOff"),
        ("ui/native_menu.cpp", "?GetValueExist@C3D_CONFIGURATOR@@QEAA_NPEAD@Z", "typedef", "FnHasSound"),
        ("ui/native_menu.cpp", "?GetValueString@C3D_CONFIGURATOR@@QEAAPEADPEAD@Z", "typedef", "FnGetSound"),
        ("ui/native_menu.cpp", "?PlaySound2D@C3D_SOUNDMANAGER@@QEAA_NPEAD_NM0@Z", "typedef", "FnPlaySound2D"),
        ("session/two_states/two_states_overlay.cpp", "?CalculateView@C3D_CAMERA@@QEAAXPEAVC3DMATRIX@@0@Z", "typedef", "CalcViewFn"),
        ("session/two_states/two_states_overlay.cpp", "?CalculateFinal@C3D_CAMERA@@QEAAXXZ", "typedef", "CalcFinalFn"),
        ("session/two_states/two_states_internal.h", "?CollisionTerrainHeightOverPoint@C3D_TERRAIN@@QEAAMVC3DVECTOR3@@@Z", "typedef", "CollisionTerrainHeightFn"),
        ("session/two_states/two_states_sim_hooks.cpp", "?GetTerrainBoundaryXMin@C3D_TERRAIN@@QEAAMXZ", "typedef", "TerrainBoundaryFn"),
        ("session/two_states/two_states_sim_hooks.cpp", "?GetTerrainBoundaryXMax@C3D_TERRAIN@@QEAAMXZ", "typedef", "TerrainBoundaryFn"),
        ("session/two_states/two_states_sim_hooks.cpp", "?GetTerrainBoundaryZMin@C3D_TERRAIN@@QEAAMXZ", "typedef", "TerrainBoundaryFn"),
        ("session/two_states/two_states_sim_hooks.cpp", "?GetTerrainBoundaryZMax@C3D_TERRAIN@@QEAAMXZ", "typedef", "TerrainBoundaryFn"),
        ("world_sync/terrain/terrain_hook.cpp", "?CollisionTerrainHeightOverPoint@C3D_TERRAIN@@QEAAMVC3DVECTOR3@@@Z", "typedef", "HeightOverPointFn"),
        ("world_sync/terrain/terrain_hook.cpp", "?EditRaiseLower@C3D_TERRAIN@@QEAAXVC3DVECTOR3@@MMMM_N@Z", "typedef", "RaiseLowerFn"),
        ("world_sync/terrain/terrain_hook.cpp", "?EditRaiseLowerAngleLimit@C3D_TERRAIN@@QEAAXVC3DVECTOR3@@MMMM_NM@Z", "typedef", "RaiseLowerAngleFn"),
        ("world_sync/terrain/terrain_hook.cpp", "?EditRaiseLowerAngleLimitGetCost@C3D_TERRAIN@@QEAAMVC3DVECTOR3@@MMMM_N@Z", "typedef", "RaiseLowerAngleCostFn"),
        ("world_sync/terrain/terrain_hook.cpp", "?EditSmooth@C3D_TERRAIN@@QEAAXVC3DVECTOR3@@MMM_N@Z", "typedef", "Vec3F3BoolFn"),
        ("world_sync/terrain/terrain_hook.cpp", "?EditLevel@C3D_TERRAIN@@QEAAXVC3DVECTOR3@@MMM_N@Z", "typedef", "Vec3F3BoolFn"),
        ("world_sync/terrain/terrain_hook.cpp", "?EditToHeight@C3D_TERRAIN@@QEAAXVC3DVECTOR3@@0MMM_N@Z", "typedef", "ToHeightFn"),
        ("world_sync/terrain/terrain_hook.cpp", "?EditSmoothWithLimits@C3D_TERRAIN@@QEAAXVC3DVECTOR3@@MMMMMMMMM@Z", "typedef", "SmoothLimitsFn"),
        ("world_sync/terrain/terrain_hook.cpp", "?EditMask@C3D_TERRAIN@@QEAAXVC3DVECTOR3@@HMMHH_N@Z", "typedef", "MaskFn"),
        ("world_sync/terrain/terrain_hook.cpp", "?EditMaskGen@C3D_TERRAIN@@QEAAXHMMMMMM@Z", "typedef", "MaskGenFn"),
        ("world_sync/terrain/terrain_hook.cpp", "?EditMaskGenClear@C3D_TERRAIN@@QEAAXH@Z", "typedef", "MaskGenClearFn"),
        ("world_sync/terrain/terrain_hook.cpp", "?HeightmapTextureOpen@C3D_TERRAIN@@QEAAXXZ", "typedef", "VoidFn"),
        ("world_sync/terrain/terrain_hook.cpp", "?HeightmapTextureClose@C3D_TERRAIN@@QEAAXXZ", "typedef", "VoidFn"),
        ("world_sync/terrain/terrain_hook.cpp", "?MaskTextureOpen@C3D_TERRAIN@@QEAAXXZ", "typedef", "VoidFn"),
        ("world_sync/terrain/terrain_hook.cpp", "?MaskTextureClose@C3D_TERRAIN@@QEAAXXZ", "typedef", "VoidFn"),
        ("world_sync/terrain/terrain_hook.cpp", "?RegenerateCollisionDataSoviet@C3D_TERRAIN@@QEAAXXZ", "typedef", "VoidFn"),
        ("world_sync/terrain/terrain_hook.cpp", "?RegenerateCollisionNormalDataSoviet@C3D_TERRAIN@@QEAAXXZ", "typedef", "VoidFn"),
        ("world_sync/terrain/terrain_hook.cpp", "?SetTerrainHeight@C3D_TERRAIN@@QEAAXM@Z", "typedef", "SetHeightFn"),
    ]

    src_cache: Dict[str, str] = {}
    covered_syms = {b[1] for b in bindings}

    # Ensure no C3D_ mangled string literal in PatchIat across RepublicMP is left unvalidated
    for p in sorted(rep_dir.rglob("*.cpp")):
        if any(x in p.parts for x in ("tests", "third_party")):
            continue
        txt = strip_cpp_comments(join_line_continuations(p.read_text(encoding="utf-8", errors="replace")))
        for m in re.finditer(r'"(\?[^"]+@@[^"]+)"', txt):
            sym = m.group(1)
            if sym not in covered_syms:
                errors.append(f"Unvalidated C++ mangled symbol literal {sym} in {p.relative_to(rep_dir)}")

    for rel, sym, kind, ident in bindings:
        if sym not in iat_syms:
            errors.append(f"IAT missing decorated symbol {sym} (bound at {rel}:{ident})")
            continue
        if rel not in src_cache:
            src_cache[rel] = strip_cpp_comments(join_line_continuations((rep_dir / rel).read_text(encoding="utf-8", errors="replace")))
        try:
            c_ret, c_params, c_var = _parse_cpp_typedef_or_fn(src_cache[rel], ident, kind)
            err = _check_one_abi_binding(sym, c_ret, c_params, c_var, f"{rel}:{ident}")
            if err:
                errors.append(err)
        except Exception as exc:
            errors.append(f"{rel}:{ident} ({sym}): {exc}")

    if errors:
        return False, "; ".join(errors[:5]) + (f" (+{len(errors) - 5} more)" if len(errors) > 5 else "")
    return True, f"All {len(bindings)} MSVC x64 decorated IAT bindings verified across {len(src_cache)} source files"


def check_8_struct_offset_anchors(pe: PeFile, contracts: ExtractedContracts) -> Tuple[bool, str]:
    anchors = [
        ("WORLD_ORBIT_CLOCK_OFFSET",          0x41D284, "f30f5846",   1),
        ("WORLD_ORBITS_VEC_OFFSET",           0x41D2AE, "482b4e",     1),
        ("WORLD_USD_OFFSET",                  0x852D07, "66450f2f96", 4),
        ("WORLD_RUB_OFFSET",                  0x852D19, "66450f2f8e", 4),
        ("WORLD_DAY_OFFSET",                  0x1C0F9D, "492b86",     4),
        ("WORLD_YEAR_OFFSET",                 0x1C2EB4, "8b81",       4),
        ("WORLD_RESOURCES_OFFSET",            0x84DB77, "498b86",     4),
        ("WORLD_OPEN_WINDOWS_BEGIN_OFFSET",   0x84D7CC, "488b81",     4),
        ("WORLD_LOANS_OFFSET",                0x31853F, "492b8b",     4),
        ("WORLD_MISSION_CONTROL_BLD_PTR_OFF", 0x1BA1EE, "4989be",     4),
        ("WORLD_BUILDINGS_OFFSET",            0x1C45C0, "492b87",     4),
        ("WORLD_CONSTRUCTIONS_OFFSET",        0x13B418, "492b87",     4),
        ("WORLD_CITIZENS_OFFSET",             0x175501, "492b96",     4),
        ("WORLD_LINES_OFFSET",                0x1C37DF, "488b89",     4),
        ("WORLD_VEHICLES_OFFSET",             0x158F51, "482b8f",     4),
        ("WORLD_VEHICLE_TYPES_OFFSET",        0x850BED, "492b8e",     4),
        ("BLD_TYPE_OFFSET",                   0x00AB95, "488b82",     4),
        ("OBJ_POS_OFFSET",                    0x005433, "c783",       4),
        ("BLD_TYPE_CAT_OFF",                  0x78EA94, "83b8",       4),
        ("BLD_ANIM_FRAME_OFFSET",             0x005503, "c783",       4),
        ("BLD_PROGRESS_OFFSET",               0x165B9E, "f30f1096",   4),
        ("BLD_STOPPED_OFFSET",                0x16C34F, "4038bb",     4),
        ("BLD_STORAGE_OFFSET",                0x164E46, "4d8d82",     4),
        ("BLD_WORKERS_OFFSET",                0x165210, "482b83",     4),
        ("BLD_LAUNCH_PAD_ORBIT_TYPE_OFF",     0x78F073, "83bf",       4),
        ("BLD_PRODUCED_OFFSET",               0x164525, "418b86",     4),
        ("BLD_CORRIDOR_LOCK_VEH_OFFSET",      0x698F4A, "4889b0",     4),
        ("VEH_CARGO_OFFSET",                  0x40420A, "488d9f",     4),
        ("VEH_CUR_BLD_OFFSET",                0x692E8C, "4883b9",     4),
        ("VEH_BAY_TARGET_BLD_OFFSET",         0x69A074, "488bb9",     4),
        ("VEH_FUEL_OFFSET",                   0x691DDA, "f30f1087",   4),
        ("VEH_SCHED_IDX_OFFSET",              0x6AF151, "c783",       4),
        ("VEH_SPEED_OFFSET",                  0x690176, "410f10b6",   4),
        ("VEH_POS_OFFSET",                    0x0C45E1, "f20f118d",   4),
        ("VEH_TYPE_PTR_OFFSET",               0x404305, "488b87",     4),
        ("VEH_ORBIT_INDEX_OFFSET",            0x4042FA, "48c787",     4),
        ("VEH_TARGET_ORBIT_INDEX_OFFSET",     0x695F2E, "4c638e",     4),
        ("VEH_ROCKET_PROGRESS_OFFSET",        0x403FBE, "c787",       4),
        ("VEH_TYPE_CATEGORY_OFFSET",          0x40430C, "83b8",       4),
        ("VEH_TYPE_SPACE_ORBIT_OFFSET",       0x314355, "83bb",       4),
        ("VEH_TYPE_SPACE_REENTRY_OFFSET",     0x69295D, "ff80",       4),
        ("WORLD_MOUSE_RAY_OFFSET",            0x3E39BD, "f3410f1097", 4),
        ("CURSOR_X_OFFSET",                   0x3E38F9, "f3410f1087", 4),
        ("WORLD_PICK_MODE_A_OFFSET",          0x3E390B, "4180bf",     4),
        ("WORLD_PICK_MODE_B_OFFSET",          0x3E3B36, "4138bf",     4),
        ("WORLD_AUTO_SEARCH_OFFICES_OFFSET",  0x097D41, "41388f",     4),
        ("BLD_WORKDAYS_OFFSET",               0x173656, "8b9f",       4),
        ("ENGINE_TERRAIN_OFFSET",             0x00E05D, "488b8e",     4),
        ("WORLD_SYNC_BLD_DEMOLISH_VEC_OFF",   0x1504A6, "492b9d",     4),
        ("WORLD_SYNC_BLD_AUX1_VEC_OFF",       0x151203, "492b85",     4),
        ("WORLD_SYNC_BLD_AUX2_VEC_OFF",       0x15135A, "492b85",     4),
        ("WORLD_HAS_SOVIET_BORDER_OFFSET",    0x7C3301, "410fb685",   4),
        ("WORLD_HAS_NATO_BORDER_OFFSET",      0x7C330D, "413885",     4),
        ("BLD_COLLAPSE_ACTIVE_OFFSET",        0x1505E7, "80be",       4),
        ("BLD_DEMOLISH_TIMER_OFFSET",         0x150744, "f30f5886",   4),
        ("BLD_CANCEL_DEMOLISH_OFFSET",        0x1505CE, "80be",       4),
        ("BLD_GET_CITIZENS_OFFSET",           0x7C32E9, "418986",     4),
        ("BLD_MOVEIN_RESTRICTIONS_OFFSET",    0x87DCC0, "80ba",       4),
        ("WORLD_TOOLCO_OFFSET",               0x453098, "488b8f",     4),
        ("TOOLCO_ACTIVE_LIST_BEGIN_OFF",      0x615780, "488bbe",     4),
        ("TOOLCO_ACTIVE_GROUP_PTR_OFF",       0x61A52F, "488b91",     4),
        ("TOOLCO_GROUPS_BEGIN_OFF",           0x61A56E, "482b86",     4),
        ("VEH_STOP_TIMER_CLEAR_FLAG_OFFSET",  0x274684, "80bb",       4),
        ("BLD_VISITORS_OFFSET",               0x17FECB, "482b83",     4),
        ("BLD_STUDENTS_OFFSET",               0x17FF0B, "482b83",     4),
        ("BLD_PASSENGERS_OFFSET",             0x17FF4B, "482b83",     4),
        ("BLD_RESIDENTS_OFFSET",              0x17FE8B, "482b83",     4),
        ("CIT_CUR_BLD_OFFSET",                0x872210, "4c8b47",     1),
        ("CIT_WORK_BLD_OFFSET",               0x8721F0, "4c8b47",     1),
        ("CIT_SERVICE_BLD1_OFFSET",           0x8721C8, "4c89af",     4),
        ("CIT_SERVICE_BLD2_OFFSET",           0x8721CF, "4c8b87",     4),
        ("CIT_PENDING_TASK_OFFSET",           0x871F58, "4883ba",     4),
        ("CIT_DEST_BLD_OFFSET",               0x87222B, "488bb7",     4),
        ("BLD_UTILIZATION_RATIO_OFFSET",      0x16452C, "418986",     4),
        ("VEH_RAIL_BLOCK_PREV_OFFSET",        0x23F3FA, "48899a",     4),
        ("VEH_RAIL_BLOCK_CUR_OFFSET",         0x6E4D50, "488b8b",     4),
        ("VEH_RAIL_BLOCK_FLOAT_OFFSET",       0x23F401, "c782",       4),
        ("VEH_RAIL_BLOCK_FLAG_OFFSET",        0x23F425, "389a",       4),
        ("RAIL_BLOCK_SUBBLOCKS_BEGIN_OFF",    0x23E231, "4c2b81",     4),
        ("RAIL_BLOCK_SUBBLOCKS_END_OFF",      0x23E227, "4c8b81",     4),
        ("RAIL_SUBBLOCK_STRIDE",              0x23F260, "4969f8",     4),
        ("RAIL_SUBBLOCK_VEH_REFS_BEGIN_OFF",  0x23F3C8, "492b81",     4),
        ("RAIL_SUBBLOCK_VEH_REFS_END_OFF",    0x23F3C1, "498b81",     4),
        ("BLD_SITE_OFFICES_BEGIN_OFF",        0x1B82E9, "4c8bb2",     4),
        ("BLD_SITE_OFFICES_END_OFF",          0x1B82C6, "488b82",     4),
        ("BLD_ASSIGNED_SITES_BEGIN_OFF",      0x1948F8, "482b82",     4),
        ("BLD_ASSIGNED_SITES_END_OFF",        0x1948EE, "488b82",     4),
        ("BLD_ASSIGNED_DISTS_BEGIN_OFF",      0x194A00, "488b83",     4),
        ("WORLD_WEATHER_SNOW_DAY_TIMER_OFFSET", 0x5F7A96, "4889b9",   4),
        ("WORLD_WEATHER_SEASON_OFFSET",       0x5F79D6, "c783",       4),
        ("WORLD_WEATHER_SNOWING_OFFSET",      0x5F7A74, "89bb",       4),
        ("WORLD_WEATHER_SNOW_TIMER_OFFSET",   0x5F7A80, "f30f1183",   4),
        ("WORLD_WEATHER_TEMP_OFFSET",         0x5F7A5A, "f30f1183",   4),
        ("WORLD_WEATHER_TEMP_TARGET_OFFSET",  0x5F7A62, "f30f1183",   4),
        ("WORLD_WEATHER_TEMP_TIMER_OFFSET",   0x5F7A46, "f30f1183",   4),
        ("WORLD_WEATHER_WIND_OFFSET",         0x5F7B06, "f30f1183",   4),
        ("WORLD_WEATHER_WIND_TARGET_OFFSET",  0x5F7AFE, "f30f1183",   4),
        ("WORLD_WEATHER_WIND_TIMER_OFFSET",   0x5F7AC5, "f30f1183",   4),
        ("WORLD_WEATHER_SKY_OFFSET",          0x35283C, "448bb9",     4),
        ("WORLD_WEATHER_PRECIP_OFFSET",       0x1603A8, "410f108d",   4),
        ("WORLD_DAY_START_RESET_OFFSET",      0x352B49, "4489b3",     4),
        ("SEG_SNOW_BEGIN_OFFSET",             0x44F2B0, "488b8a",     4),
        ("SEG_SNOW_END_OFFSET",               0x44F2D1, "488b8a",     4),
        ("BLD_CO_DISPATCH_COOLDOWN_OFFSET",   0x16220D, "8996",       4),
        ("WND_CACHE_PTR0_OFFSET",             0x17BF78, "4c89ab",     4),
        ("WND_CACHE_PTR1_OFFSET",             0x17BF7F, "4c89ab",     4),
        ("WND_CACHE_PTR2_OFFSET",             0x17BF86, "4c89ab",     4),
        ("MIRROR_EFFECTIVE_OFFSET",           0x2D7914, "4588bd",     4),
        ("WORLD_PRESET_CURVE_MODE_OFFSET",    0x2D791B, "4539a5",     4),
        ("WORLD_EXCAV_POINTS_BEGIN_OFFSET",   0x3C79AA, "488b81",     4),
        ("WORLD_EXCAV_POINTS_END_OFFSET",     0x3C79B3, "488981",     4),
        ("WORLD_BORROWED_EXCAV_END_OFF",      0x3C79BD, "488b81",     4),
        ("WORLD_BORROWED_EXCAV_BEGIN_OFF",    0x3C79C4, "482b81",     4),
        ("NET_SHORTLIST_END_OFFSET",          0x58FF39, "488b81",     4),
        ("NET_SHORTLIST_BEGIN_OFFSET",        0x58FF43, "482b81",     4),
        ("WORLD_FOLIAGE_GRID_OFFSET",         0x3CA3E5, "498b4d",     1),
        ("WORLD_FREE_LANDSCAPE_OFFSET",       0x3C9B86, "4538b5",     4),
        ("VEH_RENDER_DISTANCE_OFFSET",        0x6F563F, "f30f1186",   4),
        ("WORLD_SAPLING_LIST_BEGIN_OFFSET",   0x3174CD, "482b91",     4),
        ("WORLD_SAPLING_LIST_END_OFFSET",     0x3174BC, "488b91",     4),
        ("WORLD_TREE_BRUSH_ACCUM_OFFSET",     0x317B25, "f30f5887",   4),
        ("BUILD_MENU_SPECIES_BEGIN_OFF",      0x3313FD, "482b83",     4),
        ("BUILD_MENU_SPECIES_END_OFF",        0x3313F6, "488b83",     4),
        ("BUILD_MENU_BIOME_FLAGS_OFF",        0x317B4A, "4038b402",   4),
        ("C3D_TERRAIN_BIOME_INDEX_OFFSET",    0x317B43, "486391",     4),
        ("C3D_ENGINE_FOREST_OFFSET",          0x317458, "488b89",     4),
        ("ACH_CTRL_APP_ID_OFFSET",            0x05470C, "483941",     1),
        ("ACH_CTRL_STEAM_USER_PTR_OFF",       0x31FE5F, "488b48",     1),
        ("ACH_CTRL_STEAM_STATS_PTR_OFF",      0x053839, "488b49",     1),
        ("ACH_CTRL_TIMER_WASTE_OFFSET",       0x053793, "f30f1041",   1),
        ("ACH_CTRL_TIMER_NATURE_OFFSET",      0x0537CB, "f30f1043",   1),
        ("ACH_CTRL_ENTRIES_BEGIN_OFF",        0x053827, "480351",     1),
        ("ACH_CTRL_STATS_VALID_OFFSET",       0x054724, "c641",       1),
        ("ACH_ENTRY_STRIDE",                  0x053820, "4869d0",     4),
        ("VEH_BUILT_IN_FACTORY_OFFSET",       0x400214, "83bf",       4),
        ("VEH_TYPE_SOLD_AT_BORDER_OFFSET",    0x400231, "ff80",       4),
        ("LINE_STOPS_BLD_VEC_BEGIN_OFF",      0x053FD3, "482b9f",     4),
        ("LINE_VEHICLES_VEC_BEGIN_OFF",       0x054151, "492b90",     4),
        ("CIT_FIRST_NAME_ID_OFFSET",          0x87FA90, "8947",       1),
        ("CIT_SURNAME_ID_OFFSET",             0x87FA97, "8947",       1),
        ("CIT_VARIANT_ID_OFFSET",             0x87FA9E, "8947",       1),
        ("CIT_PERSONAL_RAND_OFFSET",          0x87FAA1, "f30f1147",   1),
        ("CIT_SHIFT_PROGRESS_OFFSET",         0x878166, "0f2f92",     4),
        ("CIT_WORK_SPEED_MUL_OFFSET",         0x878173, "f30f1092",   4),
        ("CIT_FOREIGN_NATION_OFFSET",         0x878155, "83ba",       4),
        ("WORLD_CABLEWAY_BLDS_OFFSET",        0x2DC04F, "498d8d",     4),
        ("WORLD_VISIBLE_BLDS_OFFSET",         0x2DAAB0, "498d85",     4),
        ("WORLD_AIRTAXI_MGR_OFFSET",          0x330DB1, "498b86",     4),
        ("VEH_TARGET_STOP_BLD_OFF",           0x6CEAF7, "4d8b87",     4),
        ("VEH_STOPS_LIST_OFFSET",             0x6AF15B, "488d8b",     4),
        ("VEH_STOP_BLD_PTR_VEC_OFF",          0x6CEB20, "498b87",     4),
        ("VEH_ASSIGNED_LINE_PTR_OFF",         0x1C37BC, "488b92",     4),
        ("PF_RESULT_NODES_BEGIN_OFF",         0x1053D3, "488b8b",     4),
        ("PF_RESULT_NODES_END_OFF",           0x105400, "4889bb",     4),
        ("PF_NODE_BLD_PTR_OFF",               0x6338C6, "498b57",     1),
    ]
    errors: List[str] = []
    for macro, insn_rva, pfx_hex, disp_sz in anchors:
        if macro not in contracts.global_env:
            errors.append(f"Missing macro {macro} in ExtractedContracts.global_env")
            continue
        expected_val = contracts.global_env[macro]
        pfx = bytes.fromhex(pfx_hex)
        b = pe.read_rva(insn_rva, len(pfx) + disp_sz)
        if not b or not b.startswith(pfx):
            errors.append(
                f"{macro} @0x{insn_rva:X}: prefix mismatch (got {b.hex() if b else '<OOB>'}, expected {pfx_hex}...)"
            )
            continue
        actual_val = struct.unpack_from("<B" if disp_sz == 1 else "<i", b, len(pfx))[0]
        if actual_val != expected_val:
            errors.append(
                f"{macro} @0x{insn_rva:X}: PE disp=0x{actual_val:X} != macro 0x{expected_val:X}"
            )
    if errors:
        return False, "; ".join(errors[:5]) + (f" (+{len(errors) - 5} more)" if len(errors) > 5 else "")
    return True, f"All {len(anchors)} core struct-offset anchors matched SOVIET64.exe .text displacements"


# ---------------------------------------------------------------------------
# Entry Point
# ---------------------------------------------------------------------------

def find_soviet64_exe(explicit: Optional[str]) -> Optional[Path]:
    if explicit:
        p = Path(explicit)
        return p if p.is_file() else None
    env_p = os.environ.get("SOVIET64_EXE", "").strip()
    if env_p:
        p = Path(env_p)
        return p if p.is_file() else None
    script_dir = Path(__file__).resolve().parent
    repo_root = script_dir.parent
    candidates = [
        Path(r"C:\Program Files (x86)\Steam\steamapps\common\SovietRepublic\SOVIET64.exe"),
        repo_root / "local" / "test-host" / "SOVIET64.exe",
        repo_root / "local" / "test-client" / "SOVIET64.exe",
    ]
    for c in candidates:
        if c.is_file():
            return c
    return None


def main(argv: Optional[List[str]] = None) -> int:
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass
    parser = argparse.ArgumentParser(description="Verify RepublicMP binary, IAT, hook, and register contracts.")
    parser.add_argument("--exe", help="Path to SOVIET64.exe (or set SOVIET64_EXE env var)")
    parser.add_argument("--require-exe", action="store_true", help="Fail if SOVIET64.exe is not found")
    parser.add_argument("--self-test", action="store_true", help="Run Check 7 negative ABI self-test")
    args = parser.parse_args(argv)

    tesmio_dir = Path(__file__).resolve().parent
    contracts = extract_all_contracts(tesmio_dir)

    all_ok = True
    if args.self_test:
        ok_st5, msg_st5 = verify_check5_negative_self_test()
        print(f"[{'PASS' if ok_st5 else 'FAIL'}] Check 5 Negative Self-Test: {msg_st5}")
        if not ok_st5:
            all_ok = False
        ok_st, msg_st = verify_check7_negative_self_test()
        print(f"[{'PASS' if ok_st else 'FAIL'}] Check 7 Negative Self-Test: {msg_st}")
        if not ok_st:
            all_ok = False
        ok_c3d, msg_c3d = verify_c3d_hook_negative_self_test()
        print(f"[{'PASS' if ok_c3d else 'FAIL'}] C3D Hook Negative Self-Test: {msg_c3d}")
        if not ok_c3d:
            all_ok = False

    ok2, msg2 = check_2_collisions(contracts)
    print(f"[{'PASS' if ok2 else 'FAIL'}] Check 2 (Cross-Module Collisions): {msg2}")
    if not ok2:
        all_ok = False

    explicit_exe = (args.exe or os.environ.get("SOVIET64_EXE", "").strip())
    exe_path = find_soviet64_exe(args.exe)
    if exe_path is None:
        if explicit_exe:
            print(f"[FAIL] Explicit SOVIET64.exe path not found: {explicit_exe}")
            return 1
        if args.require_exe:
            print("[FAIL] SOVIET64.exe not found (--require-exe set).")
            return 1
        print("[SKIP] SOVIET64.exe not found; skipped PE checks 1, 3, 4, 5, 6, 7, 8 (Check 2 still enforced).")
        return 0 if all_ok else 1

    print(f"[INFO] Verifying against PE: {exe_path}")
    pe = PeFile(exe_path)

    checks = [
        ("Check 1 (PE Version)", lambda: check_1_pe_version(pe, contracts)),
        ("Check 3 (.text Byte Contracts)", lambda: check_3_text_bytes(pe, contracts)),
        ("Check 4 (IAT 0x8Bxxxx Resolution)", lambda: check_4_iat_resolution(pe, contracts)),
        ("Check 5 (Register & Stack Contracts)", lambda: check_5_register_contracts(pe, tesmio_dir)),
        ("Check 6 (0x865C00 Call Coverage)", lambda: check_6_citizen_init_coverage(pe, contracts)),
        ("Check 7 (MSVC Decorated IAT ABI)", lambda: check_7_iat_abi(pe, tesmio_dir)),
        ("Check 8 (Struct-Offset Anchors)", lambda: check_8_struct_offset_anchors(pe, contracts)),
    ]
    for name, fn in checks:
        ok, msg = fn()
        print(f"[{'PASS' if ok else 'FAIL'}] {name}: {msg}")
        if not ok:
            all_ok = False

    return 0 if all_ok else 1


if __name__ == "__main__":
    sys.exit(main())
