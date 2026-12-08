#!/bin/sh
# Bare-metal restore drill: proves backup.sh output can rebuild a working
# instance. Creates throwaway database + directories, restores into them, then
# verifies counts match the source database. Leaves nothing behind.
#
#   scripts/restore-drill.sh [SOURCE_DB] [STORAGE_ROOT] [VARLIB_ROOT]
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
SOURCE_DB=${1:-${ETHER_DB:-ether}}
STORAGE_ROOT=${2:-${ETHER_STORAGE:-build/runtime-storage}}
VARLIB_ROOT=${3:-${ETHER_VARLIB:-build/var-ether}}

DRILL_DB="ether_drill_$$"
WORK=$(mktemp -d /tmp/ether-drill.XXXXXX)
trap 'dropdb --if-exists "$DRILL_DB" 2>/dev/null || true; rm -rf "$WORK"' EXIT

echo "==> [drill] backing up $SOURCE_DB"
sh "$SCRIPT_DIR/backup.sh" "$WORK/backups" "$SOURCE_DB" "$STORAGE_ROOT" "$VARLIB_ROOT"
BACKUP_DIR=$(find "$WORK/backups" -mindepth 1 -maxdepth 1 -type d | head -n 1)
if [ ! -f "$BACKUP_DIR/db.sql" ]; then
    echo "backup failed: db.sql missing" >&2
    exit 1
fi

echo "==> [drill] creating fresh database $DRILL_DB"
dropdb --if-exists "$DRILL_DB"
createdb "$DRILL_DB"

echo "==> [drill] restoring into $DRILL_DB"
sh "$SCRIPT_DIR/restore.sh" "$BACKUP_DIR" "$DRILL_DB" "$WORK/storage" "$WORK/varlib"

echo "==> [drill] verifying row counts"
for table in users spaces nodes versions chunks board_posts photo_meta; do
    SRC=$(psql --quiet --tuples-only --no-align -d "$SOURCE_DB" -c "SELECT count(*) FROM $table")
    DST=$(psql --quiet --tuples-only --no-align -d "$DRILL_DB" -c "SELECT count(*) FROM $table")
    if [ "$SRC" != "$DST" ]; then
        echo "MISMATCH $table: source=$SRC restored=$DST" >&2
        exit 1
    fi
    echo "    $table: $SRC ok"
done

echo "==> [drill] PASS: bare-metal restore verified"
