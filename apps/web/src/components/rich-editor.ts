// Rich text composer for board posts: a small contenteditable WYSIWYG with a
// formatting toolbar (bold/italic/strike, headings, lists, quote, code, links,
// image upload). Stores HTML directly (sanitized with DOMPurify on render);
// embedded images are plain node URLs authorized per-viewer at render time.

import DOMPurify from 'dompurify';
import { api, getToken } from '../api';
import { h } from '../dom';
import { icon, type IconName } from '../icons';
import { promptDialog } from './dialog';
import { toast } from './toast';

interface Tool {
  icon: IconName | null;
  label: string | null;
  title: string;
  run: (ed: HTMLDivElement, spaceId: string) => void;
}

const tools: Tool[] = [
  { icon: 'bold', label: null, title: 'Bold (Ctrl+B)', run: ed => exec(ed, 'bold') },
  { icon: 'italic', label: null, title: 'Italic (Ctrl+I)', run: ed => exec(ed, 'italic') },
  { icon: 'strike', label: null, title: 'Strikethrough', run: ed => exec(ed, 'strikeThrough') },
  { icon: 'heading', label: null, title: 'Heading', run: ed => exec(ed, 'formatBlock', 'h2') },
  { icon: null, label: '¶', title: 'Body text', run: ed => exec(ed, 'formatBlock', 'p') },
  { icon: 'listUl', label: null, title: 'Bullet list', run: ed => exec(ed, 'insertUnorderedList') },
  { icon: 'listOl', label: null, title: 'Numbered list', run: ed => exec(ed, 'insertOrderedList') },
  { icon: 'quote', label: null, title: 'Quote', run: ed => exec(ed, 'formatBlock', 'blockquote') },
  { icon: 'code', label: null, title: 'Inline code', run: ed => wrapInlineCode(ed) },
  { icon: 'codeBlock', label: null, title: 'Code block', run: ed => exec(ed, 'formatBlock', 'pre') },
  { icon: 'link', label: null, title: 'Link', run: ed => void addLink(ed) },
  { icon: 'photo', label: null, title: 'Insert image', run: (ed, sid) => void insertImage(ed, sid) },
];

function exec(ed: HTMLDivElement, command: string, value?: string): void {
  ed.focus();
  document.execCommand(command, false, value);
}

async function addLink(ed: HTMLDivElement): Promise<void> {
  const href = await promptDialog('Link', 'URL (https://…)');
  if (!href) return;
  ed.focus();
  document.execCommand('createLink', false, href);
}

function wrapInlineCode(ed: HTMLDivElement): void {
  const sel = window.getSelection();
  if (sel == null || sel.isCollapsed) {
    toast('Select text first, then apply code', 'error');
    return;
  }
  ed.focus();
  document.execCommand('insertHTML', false, `<code>${escapeHtml(sel.toString())}</code>`);
}

function escapeHtml(text: string): string {
  return text.replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;');
}

async function insertImage(ed: HTMLDivElement, spaceId: string): Promise<void> {
  const input = h('input', { type: 'file', accept: 'image/*' }) as HTMLInputElement;
  input.click();
  input.addEventListener('change', async () => {
    const file = input.files?.[0];
    if (!file) return;
    try {
      // Images live in the board space's node tree; the post references them
      // by plain node URL (no token — one is injected per viewer on render).
      const node = await api.uploadFile(spaceId, null, file);
      ed.focus();
      const alt = file.name.replace(/\.[^.]+$/, '');
      document.execCommand('insertHTML', false,
        `<img src="/api/v1/nodes/${node.id}/content" alt="${escapeHtml(alt)}">`);
    } catch (err) {
      toast((err as Error).message, 'error');
    }
  });
}

export interface RichEditor {
  el: HTMLElement;
  focus(): void;
  getBody(): string;
  clear(): void;
  setBody(html: string): void;
}

// The restrictive allowlist for everything crossing the stored-body boundary.
// b/i/strike/del must stay listed: document.execCommand emits those (not the
// semantic strong/em/s), and div carries Enter-key paragraphs — dropping any
// of them silently strips formatting the user just applied.
const RICH_SANITIZE = {
  ALLOWED_TAGS: ['p', 'br', 'div', 'strong', 'em', 'b', 'i', 'u', 's', 'strike', 'del',
                 'code', 'pre', 'blockquote', 'ul', 'ol', 'li', 'a', 'img', 'h1', 'h2',
                 'h3', 'table', 'thead', 'tbody', 'tr', 'th', 'td', 'hr'],
  ALLOWED_ATTR: ['href', 'src', 'alt', 'title'],
};

export function createRichEditor(spaceId: string, placeholder: string): RichEditor {
  // Enter emits <p> (semantic, and survives the allowlist) instead of
  // Chromium's default <div> — div is allowlisted too, but paragraphs are
  // what the board stylesheet actually styles.
  document.execCommand('defaultParagraphSeparator', false, 'p');
  const ed = h('div', {
    class: 'rich-area',
    contenteditable: 'true',
    'data-placeholder': placeholder,
    role: 'textbox',
    'aria-multiline': 'true',
  }) as HTMLDivElement;

  const toolbar = h('div', { class: 'rich-toolbar', role: 'toolbar' });
  for (const tool of tools) {
    const btn = h('button', { type: 'button', class: 'rich-btn', title: tool.title },
      tool.icon != null ? icon(tool.icon) : tool.label);
    btn.addEventListener('click', () => tool.run(ed, spaceId));
    btn.addEventListener('mousedown', ev => ev.preventDefault()); // keep selection
    toolbar.append(btn);
  }

  return {
    el: h('div', { class: 'rich-editor' }, toolbar, ed),
    focus: () => ed.focus(),
    getBody: () => {
      const hasContent = (ed.textContent ?? '').trim().length > 0 || ed.querySelector('img') != null;
      if (!hasContent) return '';
      // Sanitize at the WRITE boundary as well as render: every consumer of
      // the stored body (Qt client, backups) then receives clean HTML too,
      // not just the web renderer.
      const box = document.createElement('div');
      box.innerHTML = DOMPurify.sanitize(ed.innerHTML, RICH_SANITIZE);
      return box.innerHTML.trim();
    },
    setBody: (html: string) => {
      // Prefill (editing): stored HTML was sanitized when written; the same
      // allowlist again before it touches the editor.
      const box = document.createElement('div');
      box.innerHTML = DOMPurify.sanitize(html, RICH_SANITIZE);
      ed.replaceChildren(...box.childNodes);
    },
    clear: () => {
      ed.replaceChildren();
    },
  };
}

// Appends the current viewer's token to board-embedded node images. Called on
// rendered bodies, never on stored HTML.
export function authorizeBoardImages(box: HTMLElement): void {
  for (const img of Array.from(box.querySelectorAll('img'))) {
    const src = img.getAttribute('src') ?? '';
    if (!src.startsWith('/api/v1/nodes/')) continue;
    img.setAttribute('src',
      `${src}${src.includes('?') ? '&' : '?'}token=${encodeURIComponent(getToken())}`);
  }
}
