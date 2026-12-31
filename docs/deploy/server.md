# Deploying etherd

A deployment is three artifacts plus two services:

- the **etherd binary** (migrations are embedded — no `db/` directory needed at runtime)
- the **built SPA** (`apps/web/dist` — static files; build anywhere, copy along)
- an **ether.toml** config
- a reachable **PostgreSQL** database (14+)
- optionally an **OnlyOffice documentserver** for office editing (`office.md`)

## 1. Build

On the target box (or any box with the same libc):

```sh
# system packages (Arch): base-devel cmake ninja boost libpq openssl zstd \
#   tomlplusplus argon2 spdlog; nodejs for the SPA
cmake --preset release && cmake --build --preset release
cd apps/web && npm ci && npm run build
```

Artifacts: `build/release/apps/etherd/etherd` and `apps/web/dist/`.
Alternatively use the vcpkg manifest (`vcpkg.json` lists every dependency) with
the `vcpkg-*` presets — no system packages beyond the toolchain.

## 2. Database

The etherd role needs `CREATE EXTENSION` for `citext` and `pg_trgm` on first
boot (owner of an empty database is enough on stock PostgreSQL):

```sh
sudo -u postgres createuser ether 2>/dev/null || true
sudo -u postgres createdb -O ether ether
```

All tables migrate automatically on startup; no manual steps.

## 3. Config

```toml
[server]
host = "0.0.0.0"          # or a LAN address; 127.0.0.1 for local-only
port = 8443
domain = "ether.example"  # optional today; the name@domain identity later

[log]
level = "info"
json = true               # journal-friendly

[storage]
root = "/var/lib/ether"   # chunk store; back this up, owns the master key

[db]
# local socket when etherd runs beside PostgreSQL (as below);
# host=... for a remote database
dsn = "host=/run/postgresql dbname=ether"
synchronous_commit = true # false: commits stop waiting for the WAL fsync —
                          # much faster on fsync-bound disks, costs the last
                          # flush window of durability on an OS crash

[web]
root = "/opt/ether/dist"

[office]                  # omit the whole table to disable editing
url = "http://127.0.0.1:6080"
proxy = true              # editor at /office/ on this server's port + TLS
wopi_url = "http://<this-host>:8443/wopi"
```

`./etherd --config ether.toml --check` validates without starting. Keys not
listed keep their defaults (`examples/ether.toml` documents them all).

## 4. Run

```sh
./etherd --config ether.toml
```

First boot against an empty database seeds **admin / admin123** (username
login), which must rotate its password before doing anything else. The ops
listener (healthz + metrics) binds 127.0.0.1:8444; set `server.health_port = 0`
to disable.

### Run as a service (user/group `ether` on port 443)

Create the service user and put the artifacts in place. `/etc/ether` stays
**root:root 700** — root-only, as it should be; the unit uses systemd
credential mounts so the `ether` user never needs to read it (requires
systemd ≥ 247). `/var/lib/ether` (the `StateDirectory`) is the only place
the service owns by default — a second writable home for the store is
covered further down:

```sh
sudo useradd -r -s /usr/sbin/nologin ether
sudo install -d -o ether -g ether /var/lib/ether
sudo install -d -o root -g root -m 0700 /etc/ether
sudo install -d -m 0755 /opt/ether
sudo install -m 0755 build/release/apps/etherd/etherd /opt/ether/etherd
sudo cp -r apps/web/dist /opt/ether/dist
sudo cp ether.toml /etc/ether/ether.toml        # root:root 0600 is fine
```

The unit ships in the repo. It runs as `ether:ether`, binds 443 without root
via `CAP_NET_BIND_SERVICE` (the only capability in its bounding set), locks
the filesystem down to the state directory, and hands the service its config
and TLS files through `LoadCredential=` — PID1 reads them as root, and the
service sees private copies under `/run/credentials/etherd.service/`:

```sh
sudo cp packaging/systemd/etherd.service /etc/systemd/system/etherd.service
sudo systemctl daemon-reload
```

Uncomment the `cert.pem`/`key.pem` `LoadCredential=` lines in the unit for
the TLS deployment, and point the config's `[tls]` table at the mounted
copies — same sample as above, with the port and credential paths:

```toml
[server]
host = "0.0.0.0"
port = 443

[tls]
cert = "/run/credentials/etherd.service/cert.pem"
key = "/run/credentials/etherd.service/key.pem"
```

The credential sources stay locked down wherever they live (`fullchain.pem`
chain as `cert.pem`, unencrypted `privkey.pem` as `key.pem`, both `0600`
root:root is fine). Renewals still need a restart — etherd reads the key at
boot:

```sh
sudo systemctl enable --now etherd
journalctl -u etherd -f
# let's encrypt deploy hook:
# systemctl restart etherd
```

`ProtectSystem=strict` keeps the filesystem read-only except
`/var/lib/ether`; the database rides the local PostgreSQL socket, so the
`After=postgresql.service` ordering plus `Restart=on-failure` covers boot
order (etherd exits if the database is unreachable and systemd retries).

### Storage on another mount (e.g. a RAID array)

The storage root can live anywhere; the unit needs two lines so the sandbox
and boot order follow it — and they live in **different sections**:
`RequiresMountsFor` in `[Unit]`, `ReadWritePaths` in `[Service]` (systemd
ignores a mount directive in the wrong section with a log warning):

```ini
[Unit]
RequiresMountsFor=/mnt/raid/ether

[Service]
ReadWritePaths=/mnt/raid/ether
```

`ReadWritePaths` opens exactly that hole in `ProtectSystem=strict`;
`RequiresMountsFor` stops etherd from starting against an unmounted path —
otherwise a late or failed RAID mount would leave it generating a fresh
`master.key` into an empty directory while the database still references the
old chunks. Move with `cp -a` (preserves `master.key` and `instance.key`),
`chown -R ether:ether` the destination, update `[storage] root`, and use the
real mount path in the config rather than a symlink.

## TLS

Plain HTTP is fine for a LAN test. For anything exposed: set `[tls]` cert/key
(plus `server.tls = true` to fail fast if they are missing). Two office
caveats: an https SPA cannot embed an http documentserver (mixed content —
avoided by `office.proxy = true`, which serves the editor same-origin at
`/office/`), and the documentserver must be able to verify the cert etherd
presents on WOPI callbacks — see the TLS notes in `office.md`.

## Backups

The database alone is not the data. Tier 3+ backups per the design doc are a
full image = database dump **plus** the storage root **plus** its `master.key`
— without the key a restored chunk store is unreadable. Per-user backup zips
(Settings → Backup) are self-contained and restore onto any instance.

## Disaster recovery (backup mirror + restore)

A second machine mirrors the whole server daily and can rebuild it from
nothing. The mirror holds three things: the database dump (`pg_dump`,
custom format), the chunk store objects, and the master key from the storage
root — **without the key a restored chunk store is unreadable**, so the
mirror directory is as sensitive as this server.

Daily mirror (on the backup machine, as an admin-capable user):

```
sudo -u ether etherctl login            # against this server, admin account
sudo systemctl enable --now ether-backup.timer
```

The timer runs `etherctl backup sync <DEST>`: database dump first (so it can
never reference objects the mirror lacks), then a manifest diff that fetches
only missing objects — object filenames are their BLAKE3 hashes, so unchanged
data costs nothing.

### Rebuilding a server

1. Install etherd fresh and start it. A fresh install is in **restore mode**
   (one seeded admin, zero spaces) — the admin page shows the Restore mode
   panel and restore endpoints answer only there.
2. Log in as that admin once (first login forces a password change).
3. `etherctl backup restore /mnt/mirror` — prompts, uploads objects and the
   dump, and finalizes with checksums.
4. Confirm on the admin page (**Restore mode → Apply**). The server imports
   the dump (`pg_restore --clean`), swaps the staged master key, and exits
   with code 42 so systemd restarts it onto the restored data.
5. Verify with `etherctl admin health` and `etherctl backup sync` again.

A server that has any spaces refuses the restore write side outright — the
flow can never clobber live data.

## Chat calls (voice, video, screen share)

Calls are peer-to-peer WebRTC: media flows directly between clients over
DTLS-SRTP and the server only relays sealed signaling envelopes it cannot
read. Group calls are a mesh — fine to roughly eight participants.

**Calls are tray-only.** The web app declares itself not call-capable and
never receives rings; the tray declares capability on its events socket and
the server stamps `call_ready_at` while such a socket is live, so the tray's
call button only lights when someone on the other side could actually
answer. Rings carry a delivery report — a ring nobody can receive fails
immediately instead of ringing out.

The tray rings as a voice call; the camera and screen share engage from the
in-call stage and negotiate their video m-line mid-call. Screen capture
rides the platform backend (DXGI on Windows, ScreenCaptureKit on macOS,
the ScreenCast portal → PipeWire on Linux, where the desktop's own chooser
picks the monitor or window). macOS gates sharing behind Screen Recording
permission and ships camera/microphone usage strings in the bundle; without
them the OS refuses capture outright.

Federated conversations ring across the pairing link: the mirror re-stamps
and delivers the sealed envelope to its local members (reported as
delivered — whether a capable client is live there is the mirror's
knowledge).
