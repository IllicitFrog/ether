# Ether

Ether is a self-hosted file sync and share service: a single C++23 server
(`etherd`) with PostgreSQL and an encrypted content-addressed object store, a
web UI, a Qt 6 desktop client with folder sync, and native space kinds
system that turns spaces into purpose-built apps (photo galleries, message
boards, …) without writing C++.

This book is the operator documentation. Build and render
it locally with [mdBook]:

```sh
mdbook build docs/book   # or: mdbook serve docs/book
```

The rendered book lands in `docs/book/book/`.

[mdbook]: https://rust-lang.github.io/mdBook/
