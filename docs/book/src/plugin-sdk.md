# Plugin SDK

A plugin is a **scrii script** in `plugins/<kind>/plugin.scr`. When etherd
boots (or an admin reloads), every bundle is loaded into its own guarded
scrii engine — no stdlib, budgeted heap/steps/wall-clock. A plugin turns a
space into an app: it reacts to file uploads, stores its own records, and
renders a UI from declarative primitives that the web and Qt clients draw
identically. No C++, no TypeScript.

## Manifest

```javascript
var plugin = {
    kind: "recipes",       // space kind id ([a-z0-9_-]); "files" is reserved
    name: "Recipes",       // display name
    icon: "book",          // UI icon hint
    version: 1
}
```

Users create spaces of your kind from any client; `spaces.kind` stores it.

## Host services

| Service | Signature | Notes |
| --- | --- | --- |
| `db_put` | `(record_type, data, opts?) -> id` | `opts`: `{id?, node_id?, sort_key?}`. With `node_id` the record is keyed to that file node (upsert). Scoped to the current space. |
| `db_query` | `(record_type, opts?) -> records` | `opts`: `{node_id?, limit?, offset?}` (limit ≤ 1000). Records: `{id, node_id, record_type, sort_key, data, created_at}`, newest sort_key first. |
| `db_delete` | `(id) -> bool` | Deletes a record in the current space. |
| `image_meta` | `(bytes) -> meta or nil` | `meta`: `{taken_at, lat, lon, make, model, width, height}` from EXIF. |
| `text_diff` | `(old, new) -> rows` | Line-level diff rows: `{op: "eq"/"add"/"del", line}`. |

## Hooks

```javascript
fn on_commit(ctx, event)   // a file was uploaded/updated in the space
fn render(ctx) -> ui_node  // produce the view tree
fn on_action(ctx, action, payload) -> {state?, toast?}
```

- `ctx`: `{space_id, space_name, user_id, user_email, role, state}`. `state`
  is your own JSON object, round-tripped by the clients between renders.
- `event`: `{node_id, version_id, name, size, bytes}`.
- `on_action` returns a new `state` and an optional `toast` message; the
  server re-renders and returns the fresh view in one round trip.

## UI primitives

`render` returns one tree node. Every node has `type` plus fields; both
clients implement the same set.

**Layout**: `vstack{gap, children}`, `hstack{gap, align, children}`,
`grid{min_width, cols, gap, children}`, `section{title, children}`,
`card{title, subtitle, action, payload, children}`, `modal{title,
close_action, children}`.

**Display**: `text{value, variant: title|subtitle|body|muted|code}`,
`badge{label}`, `img{node_id, size: 256|1024, alt, aspect: square|auto,
action, payload}` (thumbnails are lazy, cached, token-authenticated),
`kv{rows: [{key, value}]}`, `diff{lines}`, `empty{title, subtitle}`.

**Controls**: `button{label, action, payload, variant}`, `upload{label,
accept}` (files upload into the space and re-trigger `on_commit`),
`form{action, payload, submit_label, children}`, `input{name, label,
placeholder, value}`, `textarea{name, label, placeholder, rows, value}`,
`select{name, label, options: [{value, label}], value}`.

Form fields are collected by `name` and merged into the action `payload`.

## Complete example: message board

```javascript
var plugin = { kind: "board", name: "Message Board", icon: "board", version: 1 }

fn on_action(ctx, action, payload) {
    if (action == "create_thread") {
        if (payload.title == nil || payload.title == "") {
            return { state: ctx.state, toast: "Title is required" }
        }
        var tid = db_put("thread", { title: payload.title, body: payload.body,
                                     author: ctx.user_email },
                         { sort_key: payload.title })
        return { state: { thread_id: tid }, toast: "Thread posted" }
    }
    if (action == "open_thread") { return { state: { thread_id: payload.id } } }
    if (action == "back") { return { state: {} } }
    if (action == "reply") {
        db_put("reply", { thread_id: payload.thread_id, body: payload.body,
                          author: ctx.user_email })
        return { state: { thread_id: payload.thread_id }, toast: "Reply posted" }
    }
    return { state: ctx.state }
}

fn render(ctx) {
    var threads = db_query("thread", { limit: 200 })
    var thread_id = nil
    if (ctx.state != nil) {
        if (has(ctx.state, "thread_id")) { thread_id = ctx.state.thread_id }
    }
    // … thread detail with replies + reply form, or the thread list + a
    // create form; see plugins/board/plugin.scr for the full source.
}
```

## Scrii notes for plugin authors

- Arrays append with `arr += item`; lengths are `len(arr)` — there is no
  `.push()`/`.length`.
- Missing object keys throw: guard optional `ctx.state` fields with
  `has(obj, "key")`.
- `nil` is the null value; compare with `== nil` inside parentheses.

## Deploying

Drop the bundle directory into the server's `plugins/` root and either
restart etherd or call `POST /api/v1/admin/plugins/reload`
(`etherctl plugins reload`). Failures are reported per bundle and never take
the server down.
