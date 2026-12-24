---
sidebar_position: 2
---

# Quickstart

## Requirements

- CMake ≥ 3.28, Ninja, a C++23 compiler (gcc or clang)
- PostgreSQL (any recent version) with a database and a role
- Qt 6 (optional — enables the desktop client)
- Node.js (optional — rebuilds the web UI)

## Build

```sh
cmake --preset debug
cmake --build --preset debug
ctest --preset debug
```

## Run

1. Create a database and a config file `ether.toml`:

   ```toml
   [server]
   host = "127.0.0.1"
   port = 8080

   [db]
   dsn = "host=/run/postgresql dbname=ether_dev"

   [storage]
   root = "build/runtime-storage"

   [web]
   root = "apps/web/dist"

   [tls]
   cert = "cert.pem"
   key = "key.pem"
   ```

   With `tls` set, the main listener serves **HTTPS/WSS only** (the plain
   ops listener stays on localhost for `/healthz` + `/metrics`). For a LAN or
   dev deployment, a self-signed pair works:

   ```sh
   openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 \
     -keyout key.pem -out cert.pem -days 3650 -nodes -subj "/CN=ether.local" \
     -addext "subjectAltName=DNS:ether.local,DNS:localhost,IP:127.0.0.1"
   ```

   The desktop client and `etherctl` default to TLS and accept self-signed
   certificates (`--plain` on etherctl opts out for dev servers); browsers
   will ask you to trust the self-signed certificate once.

2. Start the server: `./build/debug/apps/etherd/etherd --config ether.toml`
3. Open the web UI, register the first account, and create a space.

The first registered user is a regular user; promote an administrator with
`psql` (`UPDATE users SET role = 'admin' WHERE email = '…'`) or create admin
accounts later from the admin console.

## Desktop client

If Qt 6 was found, `build/debug/apps/ether-tray/ether_tray` is the tray +
window client: browse spaces, bind folders for continuous sync, and use
every space kind (files, pictures galleries, message boards). Logins and
bindings are stored in `~/.config/ether/ether-tray.conf`.

## CLI

`build/debug/apps/etherctl/etherctl` is the headless admin client — see the
[Admin Guide](./admin.md).
