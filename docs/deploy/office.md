# Office spaces — in-browser document editing

An `office` space is a document suite: files are ordinary nodes in the store
(so tray folder-sync just works), the web view is a flat grid of documents,
and opening one embeds an external editor over the
[WOPI](https://wopi.readthedocs.io/) protocol. Ether's grants stay the source
of truth — viewers get read-only sessions, editors writable ones.

No docker required; the editor is a plain native daemon next to etherd.

## etherd configuration

```toml
[office]
# Where browsers reach the editor service.
url = "http://127.0.0.1:8888"
# How the editor service reaches etherd's WOPI endpoints (must be absolute).
wopi_url = "http://127.0.0.1:8443/wopi"
# Shared JWT secret with the editor service, at least 16 characters. Empty
# (the default) = the editor runs with JWT checks disabled.
jwt_secret = "change-me-to-a-long-random-string"
```

`url` and `wopi_url` go together: with both empty, office spaces still list
and download documents, and the editor routes answer 503.

When `jwt_secret` is set, etherd signs the editor config it hands the
browser (`GET /api/v1/office/editor-config` returns the DocsAPI config plus
`token`, an HS256 JWT whose `payload` claim embeds the config and an `exp`
one hour out). The same secret must be configured on the editor service —
see the OnlyOffice section below — otherwise the editor rejects signed
sessions; with the secret empty nothing is signed and the editor must have
JWT checks off. The WOPI access tokens the editor exchanges with etherd
remain separate (they are opaque server-side records, not JWTs).

Two network facts decide the values:

1. The editor service calls `wopi_url` server-to-server (CheckFileInfo,
   GetFile, PutFile). It must reach etherd from wherever it runs — same host
   over loopback is the simple case. Self-signed etherd TLS is fine when the
   editor can be pointed at plain HTTP on a private interface.
2. The browser loads the editor iframe from `url`. If the SPA is served over
   https, the editor must be too (browsers block mixed-content iframes);
   over plain HTTP on a LAN both can be http.

`office.proxy = true` sidesteps fact 2 mostly: etherd fronts the editor
same-origin under `/office/` (url, assets, converted documents, and the
editor's websockets all ride etherd's own TLS — one port, one cert, no
external reverse proxy), and the editor-info/editor-config endpoints hand
out `/office/...` paths instead of the upstream `url`. The document server
keeps talking to `wopi_url` directly (cert-trust step below), and its
storage layer needs `storage.externalHost` pointing at the proxied origin
(see the OnlyOffice section).

## Editor service: OnlyOffice Docs (reference)

Arch (`onlyoffice-documentserver-bin` from the AUR) or any distribution
with the vendor's native packages:

1. The document server's own config lives in
   `/etc/webapps/onlyoffice/documentserver/local.json` (Arch) or
   `/etc/onlyoffice/documentserver/local.json` elsewhere. Give its Node
   service a free port, keep JWT off unless you configured an etherd
   `jwt_secret`, allow the private-address `wopi_url` (OnlyOffice's
   egress filter answers WOPI checks to LAN/loopback hosts with "Access
   forbidden" before ever contacting etherd), and — when
   `office.proxy = true` — tell its storage layer the browser-facing
   origin, otherwise the editor fetches the converted document from the
   document server's own address and dies with "Download failed":

   ```json
   {
     "storage": { "externalHost": "https://<this-host-as-clients-see-it>:8443/office" },
     "services": {
       "CoAuthoring": {
         "server": { "port": 8888 },
         "ipfilter": {
           "rules": [
             { "address": "127.0.0.1", "allowed": true },
             { "address": "::1", "allowed": true },
             { "address": "192.168.0.0/24", "allowed": true },
             { "address": "*", "allowed": true }
           ],
           "useforrequest": false,
           "errorcode": 403
         },
         "token": { "enable": { "browser": false, "request": { "inbox": false, "outbox": false } } }
       }
     }
   }
   ```

   `storage.externalHost` must include the `/office` path (the proxy
   prefix) and the address clients actually use — a self-signed etherd
   TLS cert must therefore be trusted by every client machine too, since
   the editor fetches documents from that origin in the background (XHR
   failures on untrusted certs are silent, unlike normal browsing).
   etherd's proxy sends `X-Forwarded-Host` / `X-Forwarded-Proto` /
   `X-Forwarded-Prefix` on every forwarded request, so request-level URL
   building follows the browser's origin automatically; only the
   storage/converter layer needs the explicit `externalHost`.

   To enable JWT, switch all three token checks on and set the shared
   secret under `secret.inbox` / `secret.outbox` / `secret.session` — the
   value must match etherd's `[office] jwt_secret` exactly, and etherd
   signs (only because that config key is set):

   ```json
   {
     "services": {
       "CoAuthoring": {
         "token": {
           "enable": { "browser": true, "request": { "inbox": true, "outbox": true } }
         },
         "secret": {
           "inbox": { "string": "change-me-to-a-long-random-string" },
           "outbox": { "string": "change-me-to-a-long-random-string" },
           "session": { "string": "change-me-to-a-long-random-string" }
         }
       }
     }
   }
   ```

   After editing local.json restart the document server
   (`systemctl restart onlyoffice-docservice`).

2. Start it (`systemctl enable --now onlyoffice-docservice`) and verify
   `http://127.0.0.1:8888/hosting/discovery` returns the WOPI discovery XML.

3. Put the matching values in etherd's `[office]` and restart etherd.

## Editor service: Collabora Online (LibreOffice core)

Collabora is the same integration over the same protocol — swapping editors
is a config change, not code. Native packages exist for Debian/Ubuntu
(CODE apt repo; on Arch the AUR `collabora-online-server-nodocker` package
has lagged upstream — check before relying on it). Its `coolwsd.xml` needs
the WOPI host allow-listed under `storage.wopi` and, for self-signed etherd
certificates, outbound verification relaxed (`storage.ssl.verification`).

## Notes

- Tokens are short-lived (1 h) and bound to (user, file); the write bit is
  recomputed from the live grant on every editor call, so a revoked member's
  session dies on token expiry.
- Saves land as new node versions through the normal commit path — quota,
  versioning and conflict copies all apply. The web view boots the editor
  with forcesave enabled, so Ctrl+S / the Save button PUT immediately
  instead of waiting for the editor session to close.
- Document contents are plaintext to the server (like all files today);
  the vault/chat zero-knowledge model does not extend to office documents.
