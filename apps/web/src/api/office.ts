// Office spaces: WOPI editor bootstrap (token, discovery, DocsAPI config).

import { asObj, req } from './core';

// Server-built DocsAPI config for the office editor. token is the HS256
// browser JWT over config (payload claim embeds it) when the server has an
// [office].jwt_secret; absent when the editor runs with JWT checks disabled.
export interface OfficeEditorConfig {
  urlsrc: string;
  wopi_url: string;
  config: Record<string, unknown>;
  token?: string;
}

export const officeApi = {
  // Short-lived token the editor service presents back to /wopi/files/...
  async officeToken(nodeId: string): Promise<string> {
    const out = asObj(await req('POST', '/api/v1/office/tokens', { node_id: nodeId }));
    return String(out.token ?? '');
  },
  // Editor page template (discovery urlsrc) plus the base URL the editor
  // uses to reach etherd's WOPI endpoints. 503 when [office] is unset.
  async officeEditorInfo(ext: string): Promise<{ url: string; wopi_url: string }> {
    const out = asObj(
      await req('GET', `/api/v1/office/editor-info?ext=${encodeURIComponent(ext)}`),
    );
    return { url: String(out.url ?? ''), wopi_url: String(out.wopi_url ?? '') };
  },
  // The full DocsAPI config for one document, built (and signed, when
  // [office].jwt_secret is set) by the server. 503 when [office] is unset,
  // 404 for formats the editor cannot open.
  async officeEditorConfig(nodeId: string): Promise<OfficeEditorConfig> {
    const out = asObj(
      await req('GET', `/api/v1/office/editor-config?node=${encodeURIComponent(nodeId)}`),
    );
    return {
      urlsrc: String(out.urlsrc ?? ''),
      wopi_url: String(out.wopi_url ?? ''),
      config: asObj(out.config),
      ...(out.token == null ? {} : { token: String(out.token) }),
    };
  },
};
