---
sidebar_position: 9
---

# Architecture

The full design — component diagram, data model, sync protocol, federation
topology and the roadmap — lives in
[docs/design/ether-design.drawio](design/ether-design.drawio) (draw.io,
8 pages; `drawio` CLI or [app.diagrams.net](https://app.diagrams.net) opens
it).

The shape in one paragraph: `etherd` is a single C++23 daemon on
Boost.Asio/Beast coroutines talking to PostgreSQL over a connection pool.
File bytes live in an encrypted, content-addressed object store (FastCDC
chunks, BLAKE3 names, zstd, AES-256-GCM at rest under a master key);
PostgreSQL holds users, spaces, nodes, versions, chunk refcounts and the
journal that drives folder sync. Clients are the web UI (a Vite-built SPA
served by etherd itself), the Qt 6 desktop tray with continuous folder sync,
and the `etherctl` CLI — all three speak the same REST API under
`/api/v1/`, with space kinds (files, gallery, board, calendar, recipes,
messages, vault, notes, feeds, audio) implemented as routes plus web pages
on the shared node tree.
