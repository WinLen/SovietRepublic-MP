#!/usr/bin/env python3
"""Verified local-only retention pruner for RepublicMP spool on VPS.

Never modifies or deletes anything on Google Drive. After one-way `rclone copy`
finishes, inspects local files older than REPUBLICMP_LOCAL_RETENTION_DAYS (default 14)
and removes ONLY those local files whose exact path and size are confirmed present
on `gdrive:republicmp-logs` via `rclone lsjson --files-only`.
"""

import json
import os
import re
import subprocess
import sys
import time

SPOOL_READY = os.environ.get("REPUBLICMP_SPOOL_READY", "/var/republicmp/spool/ready")
GDRIVE_TARGET = os.environ.get("REPUBLICMP_GDRIVE_TARGET", "gdrive:republicmp-logs").rstrip("/")
RCLONE_BIN = os.environ.get("RCLONE_BIN", "/usr/local/bin/rclone")
RCLONE_CONFIG = os.environ.get("RCLONE_CONFIG", "/root/.config/rclone/rclone.conf")
RETENTION_DAYS = int(os.environ.get("REPUBLICMP_LOCAL_RETENTION_DAYS", "14"))

SECRET_RE = re.compile(
    r"(?i)(access_token|refresh_token|id_token|client_secret|token|password|secret)([:=]\s*)([^\s\"',;)\]}]+)"
)


def _redact(text):
    return SECRET_RE.sub(r"\1\2[REDACTED]", text or "")


def _clean_rclone_env():
    return {
        "HOME": "/root",
        "PATH": "/usr/local/bin:/usr/bin:/bin",
        "RCLONE_CONFIG": RCLONE_CONFIG,
    }


def _parse_lsjson_sizes(raw_json):
    try:
        items = json.loads(raw_json or "[]")
    except ValueError:
        return None
    if not isinstance(items, list):
        return None
    sizes = {}
    for item in items:
        if not isinstance(item, dict) or item.get("IsDir"):
            continue
        name = item.get("Name")
        raw_size = item.get("Size")
        if not name or raw_size is None:
            continue
        try:
            size_val = int(raw_size)
        except (TypeError, ValueError):
            continue
        if size_val >= 0:
            sizes[name] = size_val
    return sizes


def _list_remote_dir_sizes(rclone_bin, remote_root, rel_dir):
    remote_dir = remote_root if (not rel_dir or rel_dir == ".") else "%s/%s" % (remote_root, rel_dir)
    proc = None
    try:
        proc = subprocess.Popen(
            [
                rclone_bin,
                "lsjson",
                "--files-only",
                "--no-mimetype",
                "--no-modtime",
                "--tpslimit",
                "3",
                "--tpslimit-burst",
                "3",
                "--",
                remote_dir,
            ],
            env=_clean_rclone_env(),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        out_bytes, err_bytes = proc.communicate(timeout=120)
    except subprocess.TimeoutExpired:
        if proc is not None:
            try:
                proc.kill()
                proc.communicate()
            except OSError:
                pass
        print("verify skipped for dir %s (rclone lsjson timeout)" % (rel_dir or "."), file=sys.stderr)
        return None
    except OSError as exc:
        print("verify skipped for dir %s (exec error: %s)" % (rel_dir or ".", _redact(str(exc))), file=sys.stderr)
        return None

    if proc.returncode != 0:
        err = _redact(err_bytes.decode("utf-8", "replace").strip())
        print(
            "verify skipped for dir %s (rclone exit %d: %s)" % (rel_dir or ".", proc.returncode, err[:200]),
            file=sys.stderr,
        )
        return None

    sizes = _parse_lsjson_sizes(out_bytes.decode("utf-8", "replace"))
    if sizes is None:
        print("verify skipped for dir %s (invalid lsjson payload)" % (rel_dir or "."), file=sys.stderr)
    return sizes


def prune_verified_old_reports(
    spool_ready=None,
    remote_root=None,
    rclone_bin=None,
    retention_days=None,
    list_fn=None,
    now_epoch=None,
):
    spool = spool_ready if spool_ready is not None else SPOOL_READY
    remote = (remote_root if remote_root is not None else GDRIVE_TARGET).rstrip("/")
    rclone = rclone_bin if rclone_bin is not None else RCLONE_BIN
    keep_days = RETENTION_DAYS if retention_days is None else int(retention_days)
    lister = list_fn if list_fn is not None else _list_remote_dir_sizes
    now = time.time() if now_epoch is None else float(now_epoch)

    if not (remote == "gdrive:republicmp-logs" or remote.startswith("gdrive:republicmp-logs/")):
        print("Refusing unsafe GDRIVE_TARGET: %s" % remote, file=sys.stderr)
        return 2, 0, 0
    if not os.path.isdir(spool):
        return 0, 0, 0

    cutoff_epoch = now - (keep_days * 86400)
    remote_dir_cache = {}
    pruned = 0
    skipped_unverified = 0

    for root, _dirs, files in os.walk(spool):
        for name in files:
            full = os.path.join(root, name)
            try:
                st = os.stat(full)
            except OSError:
                continue
            if st.st_mtime >= cutoff_epoch:
                continue
            rel = os.path.relpath(full, spool).replace("\\", "/")
            if not rel or rel.startswith("/") or ".." in rel.split("/"):
                continue
            rel_dir = os.path.dirname(rel)
            if rel_dir not in remote_dir_cache:
                remote_dir_cache[rel_dir] = lister(rclone, remote, rel_dir)
            remote_sizes = remote_dir_cache[rel_dir]
            base = os.path.basename(rel)
            if remote_sizes is not None and st.st_size > 0 and remote_sizes.get(base) == st.st_size:
                try:
                    os.unlink(full)
                    pruned += 1
                except OSError:
                    skipped_unverified += 1
            else:
                skipped_unverified += 1

    # Prune empty date subdirectories older than 60 minutes.
    dir_cutoff = now - 3600
    for root, dirs, files in os.walk(spool, topdown=False):
        if root == spool:
            continue
        if not dirs and not files:
            try:
                if os.stat(root).st_mtime < dir_cutoff:
                    os.rmdir(root)
            except OSError:
                pass

    return 0, pruned, skipped_unverified


def main():
    rc, pruned, skipped = prune_verified_old_reports()
    if rc != 0:
        return rc
    if pruned > 0 or skipped > 0:
        print(
            "Pruned %d verified archived local file(s) older than %d days (skipped %d unverified)."
            % (pruned, RETENTION_DAYS, skipped)
        )
    return 0


if __name__ == "__main__":
    sys.exit(main())
