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

## Plugins

- `GET /api/v1/admin/plugins` lists bundles with their enabled state.
- `PATCH /api/v1/admin/plugins/{kind}` with `{"enabled": false}` disables a
  plugin: it disappears from the "new space" picker and its views/actions are
  refused, while existing spaces and their records stay intact.
- `POST /api/v1/admin/plugins/reload` hot-reloads every bundle from the
  `plugins/` directory and re-applies persisted enable/disable state — no
  restart needed.

```sh
etherctl plugins list
etherctl plugins disable board
etherctl plugins reload
```

## Stats, GC and audit

- `GET /api/v1/admin/stats` — users, spaces, live nodes, chunks, storage
  bytes, plugin counts.
- `POST /api/v1/admin/gc` — runs orphan chunk sweep plus retention pruning.
- `GET /api/v1/admin/audit?limit=N` — newest-first audit log
  (`etherctl audit --limit 50`).

## Backup & restore

`scripts/backup.sh OUTDIR [DB] [STORAGE] [VARLIB]` snapshots the database
(`pg_dump`), the object store (tar.zst) and the master key into a timestamped
directory. `scripts/restore.sh` restores them onto a fresh instance.

`scripts/restore-drill.sh` proves the pair works: it backs up the live
database, restores into a throwaway database and compares row counts for
`users`, `spaces`, `nodes`, `versions`, `chunks` and `plugin_records`.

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
plugins enabled:  2 / 2
```
