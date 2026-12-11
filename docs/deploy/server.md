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
dsn = "host=localhost dbname=ether user=ether password=..."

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

Minimal systemd unit:

```ini
[Unit]
Description=Ether
After=network-online.target postgresql.service

[Service]
User=ether
ExecStart=/opt/ether/etherd --config /etc/ether/ether.toml
StateDirectory=ether
Restart=on-failure

[Install]
WantedBy=multi-user.target
```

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
