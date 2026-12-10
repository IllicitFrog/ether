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
```

Both keys or neither: with both empty, office spaces still list and download
documents, and the editor routes answer 503.

Two network facts decide the values:

1. The editor service calls `wopi_url` server-to-server (CheckFileInfo,
   GetFile, PutFile). It must reach etherd from wherever it runs — same host
   over loopback is the simple case. Self-signed etherd TLS is fine when the
   editor can be pointed at plain HTTP on a private interface.
2. The browser loads the editor iframe from `url`. If the SPA is served over
   https, the editor must be too (browsers block mixed-content iframes);
   over plain HTTP on a LAN both can be http.

## Editor service: OnlyOffice Docs (reference)

Arch (`onlyoffice-documentserver-bin` from the AUR) or any distribution
with the vendor's native packages:

1. The document server's own config lives in
   `/etc/webapps/onlyoffice/documentserver/local.json` (Arch) or
   `/etc/onlyoffice/documentserver/local.json` elsewhere. Give its Node
   service a free port and disable JWT (WOPI access tokens replace it):

   ```json
   {
     "services": {
       "CoAuthoring": {
         "server": { "port": 8888 },
         "token": { "enable": { "browser": false, "request": { "inbox": false, "outbox": false } } }
       }
     }
   }
   ```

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
