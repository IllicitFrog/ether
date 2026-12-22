---
sidebar_position: 3
---

# etherctl

`etherctl` is the headless CLI for a running etherd: folder sync for
unattended machines, the password vault, instance settings and the admin
surface. It is a pure API client — no database access, no daemon; the only
hard dependency at runtime is a reachable server over TLS.

```sh
etherctl [--config F] [--host H] [--port P] [--plain] [--verify]
         [--token T | --username U --password P] CMD ...
```

## Connection settings

Resolution order for every setting: **command flags > environment >
ctl.toml > built-in defaults** (`127.0.0.1:443` over TLS, self-signed
certificates accepted — `--verify` enables CA checking instead).

`~/.config/ether/ctl.toml` (0600, `--config` overrides the path):

```toml
host = "ether.example.com"
port = "443"
plain = false        # true = http
verify = false       # CA/hostname verification
pinned_cert = "…"    # SHA-256 of the server certificate (set by `login`)

token = "…"          # saved session — written by `etherctl login`

# Optional, hand-edited: authenticate per invocation instead of holding a
# session (see Sessions below). Saves never clear these.
username = "sync-bot"
password = "…"

# Folder bindings for `etherctl sync`:
[[sync]]
space = "Files"
path = "/mnt/myfiles"
direction = "both"   # optional: both | push | pull (empty = both)
```

Saves rewrite only the connection keys — `[[sync]]` pairs and hand-edited
credentials survive `login`/`logout`; hand-written comments do not.

## Sessions

Login issues a session with an expiry the **admin dials** (see
[Admin Guide](/admin/)): `session_ttl_days` is the window, and
`session_sliding` (default off) extends it on every authenticated request
when enabled.

Two ways to stay logged in:

- `etherctl login` once — saves the token (plus the server certificate pin,
  trust-on-first-use). Good for interactive machines; the token dies
  `session_ttl_days` after the last request if sliding is off.
- `username`/`password` in ctl.toml (or `--username/--password` flags) —
  etherctl authenticates **per invocation** and logs the throwaway session
  out at exit. Nothing persists; a nightly timer never re-logins. A username
  without a password prompts (echo off).

`etherctl logout` ends the saved session on the server and drops the token
from ctl.toml.

## Folder sync

```sh
etherctl sync --add /mnt/myfiles --space Files [--direction both|push|pull]
etherctl sync                 # one pass over every pair
etherctl sync /mnt/myfiles    # one pass for a single pair
etherctl sync --progress      # live per-file status while the pass runs
etherctl sync --remove /mnt/myfiles
etherctl sync --list
```

Each pass is bidirectional by default (`direction` restricts it): local
changes push through the dedup chunk pipeline, remote changes pull, and true
conflicts keep a conflicted copy instead of losing data. State lives in
`<path>/.ether/state.json`; a per-folder lock makes overlapping runs skip
cleanly instead of racing.

Exit code is 0 only when every pair succeeded — the shape a systemd timer
wants. See `packaging/systemd/ether-sync.{service,timer}` for a daily
one-shot setup.

Sync state (the folder's binding, versions and journal cursor) lives in the
user state root — `~/.local/state/ether/sync/` (`%APPDATA%\ether\sync` on
Windows) — keyed per folder and shared by the tray and this CLI, so the
folder itself stays untouched: read-only targets sync fine with
`direction = "push"`. An `index.json` beside the state dirs maps folders to
their state directories.

## Server backup & restore (admin)

Whole-server disaster recovery: a mirror of the database dump, the chunk
store objects and the master key, in a plain directory on another machine.

```
etherctl backup sync [DEST]     # refresh the mirror (daily-timer shape)
etherctl backup restore [DEST]  # stage a mirror into a FRESH server
```

`backup sync` dumps the database first (pg_dump, custom format), then diffs
the store manifest and fetches only missing objects — the mirror is
incremental because object filenames are their BLAKE3 hashes. The mirror
carries the master key: it is as sensitive as the server itself.

`backup restore` targets a fresh install only (one admin, no spaces — that
is "restore mode"; a server with data refuses). It prompts before uploading,
stages objects and dump pieces, and then waits: the apply is armed from the
admin page (Restore mode panel → Apply). After applying, the server restarts
onto the restored data and the CLI reports success. See
docs/deploy/server.md for the timer setup.

## Password vault

Read-only access to your vault's entries. The master password is prompted
with echo off (pipe it via stdin, or set `ETHER_VAULT_PASSWORD`, for
scripts); it never reaches the server, and a wrong password fails at the
vault's check blob before any entry is touched.

```sh
etherctl vault list [--folder NAME]
etherctl vault get <ID|TITLE>              # all fields
etherctl vault get <ID> --username         # one field: --username/--url/--notes/--secret
etherctl vault get <ID> -c [--clear N]     # secret → clipboard, clears after N s (20)
```

Title matching is exact first, then case-insensitive; ambiguous titles list
the ids.

## Settings (admin)

```sh
etherctl settings                          # all current values
etherctl settings grace 14                 # space_grace_days
etherctl settings user-grace 30            # user_grace_days
etherctl settings trash 30                 # trash_grace_days
etherctl settings registration approval    # public | approval
etherctl settings session-ttl 30           # session_ttl_days (1..365)
etherctl settings sliding on               # session_sliding on|off
```

## Admin commands

`health`, `stats`, `users list|create|patch`, `gc`, `audit` — see the
[Admin Guide](/admin/) for the full surface and the HTTP routes behind it.
