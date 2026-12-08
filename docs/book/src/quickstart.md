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

1. Create a database and a config script `ether.scr`:

   ```javascript
   var config = {
     db: "host=/run/postgresql dbname=ether_dev",
     listen: { host: "127.0.0.1", port: 8080 },
     storage_root: "build/runtime-storage",
     web_root: "apps/web/dist",
   }
   ```

2. Start the server: `./build/debug/apps/etherd/etherd --config ether.scr`
3. Open the web UI, register the first account, and create a space.

The first registered user is a regular user; promote an administrator with
`psql` (`UPDATE users SET role = 'admin' WHERE email = '…'`) or create admin
accounts later from the admin console.

## Desktop client

If Qt 6 was found, `build/debug/apps/ether-tray/ether_tray` is the tray +
window client: browse spaces, bind folders for continuous sync, and use
plugin spaces (galleries, boards). Logins and bindings are stored in
`~/.config/ether/ether-tray.conf`.

## CLI

`build/debug/apps/etherctl/etherctl` is the headless admin client — see the
[Admin Guide](./admin.md).
