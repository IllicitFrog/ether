#!/bin/sh
# Ether bare-metal restore: rebuilds a database, object store and master key
# from a backup directory produced by backup.sh. The restore drill
# (scripts/restore-drill.sh) proves this works against throwaway copies.
#
#   scripts/restore.sh BACKUP_DIR DB_NAME STORAGE_ROOT VARLIB_ROOT
#
# The database must exist and be empty (created by the operator or the drill);
# this script only restores content into it.
set -eu

BACKUP_DIR=${1:?usage: restore.sh BACKUP_DIR DB_NAME STORAGE_ROOT VARLIB_ROOT}
DB_NAME=${2:?usage: restore.sh BACKUP_DIR DB_NAME STORAGE_ROOT VARLIB_ROOT}
STORAGE_ROOT=${3:?usage: restore.sh BACKUP_DIR DB_NAME STORAGE_ROOT VARLIB_ROOT}
VARLIB_ROOT=${4:?usage: restore.sh BACKUP_DIR DB_NAME STORAGE_ROOT VARLIB_ROOT}

echo "==> restoring database $DB_NAME from $BACKUP_DIR/db.sql"
psql --quiet --set=ON_ERROR_STOP=1 "$DB_NAME" < "$BACKUP_DIR/db.sql"

echo "==> restoring object store to $STORAGE_ROOT"
if [ -f "$BACKUP_DIR/storage.tar.zst" ]; then
    mkdir -p "$(dirname "$STORAGE_ROOT")"
    rm -rf "$STORAGE_ROOT"
    tar -C "$(dirname "$STORAGE_ROOT")" --zstd -xf "$BACKUP_DIR/storage.tar.zst"
else
    echo "    no storage archive in backup (skipped)"
fi

echo "==> restoring master key to $VARLIB_ROOT"
if [ -f "$BACKUP_DIR/master.key" ]; then
    mkdir -p "$VARLIB_ROOT"
    cp "$BACKUP_DIR/master.key" "$VARLIB_ROOT/master.key"
    chmod 600 "$VARLIB_ROOT/master.key"
else
    echo "    no master key in backup (encryption at rest was off?)"
fi

echo "==> restore complete"
