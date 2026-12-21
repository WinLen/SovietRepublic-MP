#!/usr/bin/env bash
set -euo pipefail
umask 077

SPOOL_READY="${REPUBLICMP_SPOOL_READY:-/var/republicmp/spool/ready}"
GDRIVE_TARGET="${REPUBLICMP_GDRIVE_TARGET:-gdrive:republicmp-logs}"
RCLONE_BIN="${RCLONE_BIN:-/usr/local/bin/rclone}"
RCLONE_CONFIG_PATH="${RCLONE_CONFIG:-/root/.config/rclone/rclone.conf}"
LOCAL_RETENTION_DAYS="${REPUBLICMP_LOCAL_RETENTION_DAYS:-14}"
STAMP_FILE="${REPUBLICMP_SYNC_STAMP:-/var/republicmp/spool/.gdrive_last_sync}"

# Hard guardrail: never write outside gdrive:republicmp-logs
case "$GDRIVE_TARGET" in
  gdrive:republicmp-logs|gdrive:republicmp-logs/*) ;;
  *)
    echo "Refusing unsafe GDRIVE_TARGET: $GDRIVE_TARGET" >&2
    exit 2
    ;;
esac

if [ ! -d "$SPOOL_READY" ]; then
  exit 0
fi

mkdir -p /run/lock
exec 9>/run/lock/republicmp-gdrive-sync.lock
if ! flock -n 9; then
  exit 0
fi

# Fast exit when spool has no ready files
if [ -z "$(find "$SPOOL_READY" -type f -print -quit 2>/dev/null)" ]; then
  exit 0
fi

# Idle-skip guard: when no files are newer than STAMP_FILE and prune window (<6h) is not due, avoid calling Drive API
if [ -f "$STAMP_FILE" ]; then
  HAS_NEWER="$(find "$SPOOL_READY" -type f -newer "$STAMP_FILE" -print -quit 2>/dev/null || true)"
  PRUNE_DUE="$(find "$STAMP_FILE" -mmin +360 -print -quit 2>/dev/null || true)"
  if [ -z "$HAS_NEWER" ] && [ -z "$PRUNE_DUE" ]; then
    exit 0
  fi
fi

mkdir -p "$(dirname "$STAMP_FILE")"
touch -d "15 seconds ago" "${STAMP_FILE}.pending"

# One-way rclone copy only (never sync/delete/purge/move); isolated env with host rclone.conf
env -i \
  HOME=/root \
  PATH=/usr/local/bin:/usr/bin:/bin \
  RCLONE_CONFIG="$RCLONE_CONFIG_PATH" \
  "$RCLONE_BIN" copy "$SPOOL_READY" "$GDRIVE_TARGET" \
    --min-age 10s \
    --transfers 2 \
    --checkers 4 \
    --tpslimit 3 \
    --tpslimit-burst 3 \
    --drive-pacer-min-sleep 200ms \
    --drive-pacer-burst 5 \
    --fast-list \
    --contimeout 30s \
    --timeout 300s \
    --retries 3 \
    --low-level-retries 5 \
    --stats-one-line \
    --log-level NOTICE

mv -f "${STAMP_FILE}.pending" "$STAMP_FILE"

# Local-only retention: remove local files >14 days old ONLY after rclone confirms exact match on Drive
env -i \
  HOME=/root \
  PATH=/usr/local/bin:/usr/bin:/bin \
  RCLONE_CONFIG="$RCLONE_CONFIG_PATH" \
  REPUBLICMP_SPOOL_READY="$SPOOL_READY" \
  REPUBLICMP_GDRIVE_TARGET="$GDRIVE_TARGET" \
  RCLONE_BIN="$RCLONE_BIN" \
  REPUBLICMP_LOCAL_RETENTION_DAYS="$LOCAL_RETENTION_DAYS" \
  /usr/bin/python3 /opt/republicmp-collector/prune_local_spool.py
