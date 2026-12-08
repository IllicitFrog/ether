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

Credentials come from `--token T`, `--email E --password P`, or the
`ETHER_TOKEN` environment variable.

## Instance settings

- `GET /api/v1/admin/settings` — reads the instance settings (currently
  `space_grace_days`, the recovery window for deleted spaces).
- `PATCH /api/v1/admin/settings` — updates them; out-of-range values are
  rejected.

```sh
etherctl settings get
etherctl settings grace 60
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

## Instance stats from etherctl

```sh
etherctl stats
users:            2
spaces:           7
storage:          185.5 KiB
```
