---
sidebar_position: 5
---

# Admin Guide

Ether's admin surface has three faces: the **admin console** (web UI at
`#/admin` and the Qt client's Admin page), the **`etherctl` CLI**, and the
**HTTP API** under `/api/v1/admin/*` (requires `role == "admin"`). Everything
an admin does lands in the append-only audit log.

## Users & quotas

- List users with role, quota and usage (`GET /api/v1/admin/users`).
- Create users with an initial password, role and quota
  (`POST /api/v1/admin/users`).
- Change role (promote/demote), quota (bytes), or disable an account
  (`PATCH /api/v1/admin/users/{id}`). Disabled accounts cannot log in and
  their existing sessions stop resolving immediately. Admins cannot disable
  themselves.

Quotas are enforced per user across their owned spaces.

CLI examples:

```sh
etherctl users list
etherctl users create dana@example.com 'a fine password' --role admin --quota 53687091200
etherctl users patch <uuid> --disable
etherctl users patch <uuid> --quota 107374182400
```

Credentials come from a saved `etherctl login` session, `--token T`,
`--username U --password P`, the `ETHER_TOKEN` environment variable, or
`username`/`password` in ctl.toml — see [etherctl](/ctl/).

## Instance settings

- `GET /api/v1/admin/settings` — reads the instance settings: the grace
  windows (`space_grace_days`, `user_grace_days`, `trash_grace_days`),
  `registration_mode`, the feed poll interval, the MusicBrainz contact, and
  the session dial (`session_ttl_days` 1..365,
  [`session_sliding`](/ctl/#sessions) — off by default, so no token lives
  longer than its window).
- `PATCH /api/v1/admin/settings` — updates them; out-of-range values are
  rejected and every change lands in the audit log.

```sh
etherctl settings get
etherctl settings grace 60
etherctl settings session-ttl 30
etherctl settings sliding on
```

## Stats, GC and audit

- `GET /api/v1/admin/stats` — users, spaces, live nodes, chunks, storage
  bytes.
- `POST /api/v1/admin/gc` — runs orphan chunk sweep plus retention pruning
  (expired deleted spaces purge first).
- `GET /api/v1/admin/audit?limit=N` — newest-first audit log
  (`etherctl audit --limit 50`).

## Backup & restore

`scripts/backup.sh OUTDIR [DB] [STORAGE] [VARLIB]` snapshots the database
(`pg_dump`), the object store (tar.zst) and the master key into a timestamped
directory. `scripts/restore.sh` restores them onto a fresh instance.

`scripts/restore-drill.sh` proves the pair works: it backs up the live
database, restores into a throwaway database and compares row counts for
`users`, `spaces`, `nodes`, `versions` and `chunks`.

```sh
scripts/backup.sh /var/backups/ether ether_dev build/runtime-storage
scripts/restore-drill.sh ether_dev build/runtime-storage
```

### The store must match the database

The object store and the database are one instance, so `etherd` refuses to
start when they disagree instead of serving half an instance:

- the objects tree under the storage root is missing while the database holds
  chunks (the volume is not mounted, or the directory was removed);
- `master.key` is missing while encrypted chunks exist: a new key could never
  read them, so none is generated;
- a chunk row has no object on disk, or the key cannot decrypt a sample of them;
- encryption is turned off while encrypted chunks exist.

The first two refuse before the store is touched; every refusal exits with
status 1 before a request is accepted, and names the count. Fix the cause and
start again: mount the volume, or restore the object store and `master.key`
from the same backup. Objects restored without the key they were sealed with
stay unreadable, which is why the key is part of the backup.

## Instance stats from etherctl

```sh
etherctl stats
users:            2
spaces:           7
storage:          185.5 KiB
```
