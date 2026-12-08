#!/bin/sh
# Ether backup: postgres dump + object store + master key into one timestamped
# directory. Run from anywhere; paths come from arguments or env.
#
#   scripts/backup.sh OUTDIR [DB_NAME] [STORAGE_ROOT] [VARLIB_ROOT]
#
# DB_NAME defaults to $ETHER_DB or "ether". STORAGE_ROOT defaults to
# $ETHER_STORAGE or "build/runtime-storage". VARLIB_ROOT (master key) defaults
# to $ETHER_VARLIB or "build/var-ether".
set -eu

OUTDIR=${1:?usage: backup.sh OUTDIR [DB_NAME] [STORAGE_ROOT] [VARLIB_ROOT]}
DB_NAME=${2:-${ETHER_DB:-ether}}
STORAGE_ROOT=${3:-${ETHER_STORAGE:-build/runtime-storage}}
VARLIB_ROOT=${4:-${ETHER_VARLIB:-build/var-ether}}

STAMP=$(date -u +%Y%m%dT%H%M%SZ)
DEST="$OUTDIR/$STAMP"
mkdir -p "$DEST"

echo "==> backing up database $DB_NAME"
pg_dump --no-owner --no-privileges "$DB_NAME" > "$DEST/db.sql"

echo "==> backing up object store $STORAGE_ROOT"
if [ -d "$STORAGE_ROOT" ]; then
    tar -C "$(dirname "$STORAGE_ROOT")" -caf "$DEST/storage.tar.zst" "$(basename "$STORAGE_ROOT")"
else
    echo "    storage root missing: $STORAGE_ROOT (skipped)"
fi

echo "==> backing up master key"
if [ -f "$VARLIB_ROOT/master.key" ]; then
    cp "$VARLIB_ROOT/master.key" "$DEST/master.key"
    chmod 600 "$DEST/master.key"
else
    echo "    master key missing: $VARLIB_ROOT/master.key (encryption at rest was off?)"
fi

echo "==> writing manifest"
{
    echo "stamp=$STAMP"
    echo "db=$DB_NAME"
    echo "storage=$STORAGE_ROOT"
    echo "varlib=$VARLIB_ROOT"
    pg_dump --version
} > "$DEST/MANIFEST.txt"

echo "==> backup complete: $DEST"
