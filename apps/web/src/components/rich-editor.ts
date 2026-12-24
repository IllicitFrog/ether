// Rich text composer for board posts: TipTap (ProseMirror) drives the
// contenteditable — mark toggles, caret states and run unwrapping are its
// job, not ours. Stored HTML passes rich-editor's sanitize allowlist on
// write and again at render; embedded images are plain node URLs authorized
// per viewer at render time.

import DOMPurify from 'dompurify';
import { Editor } from '@tiptap/core';
import StarterKit from '@tiptap/starter-kit';
import Image from '@tiptap/extension-image';
import Placeholder from '@tiptap/extension-placeholder';
import { api, getToken } from '../api';
import { h } from '../dom';
import { icon, type IconName } from '../icons';
import { on } from '../state';
import { promptDialog } from './dialog';
import { toast } from './toast';

interface Tool {
  icon: IconName | null;
  label: string | null;
  title: string;
  run: (ed: Editor, spaceId: string) => void;
  active?: (ed: Editor) => boolean;
}

const chain = (ed: Editor) => ed.chain().focus();

const tools: Tool[] = [
  { icon: 'bold', label: null, title: 'Bold (Ctrl+B)',
    run: ed => chain(ed).toggleBold().run(), active: ed => ed.isActive('bold') },
  { icon: 'italic', label: null, title: 'Italic (Ctrl+I)',
    run: ed => chain(ed).toggleItalic().run(), active: ed => ed.isActive('italic') },
  { icon: 'strike', label: null, title: 'Strikethrough',
    run: ed => chain(ed).toggleStrike().run(), active: ed => ed.isActive('strike') },
  { icon: 'heading', label: null, title: 'Heading',
    run: ed => chain(ed).toggleHeading({ level: 2 }).run(),
    active: ed => ed.isActive('heading', { level: 2 }) },
  { icon: null, label: '¶', title: 'Body text',
    run: ed => chain(ed).setParagraph().run(), active: ed => ed.isActive('paragraph') },
  { icon: 'listUl', label: null, title: 'Bullet list',
    run: ed => chain(ed).toggleBulletList().run(), active: ed => ed.isActive('bulletList') },
  { icon: 'listOl', label: null, title: 'Numbered list',
    run: ed => chain(ed).toggleOrderedList().run(), active: ed => ed.isActive('orderedList') },
  { icon: 'quote', label: null, title: 'Quote',
    run: ed => chain(ed).toggleBlockquote().run(), active: ed => ed.isActive('blockquote') },
  { icon: 'code', label: null, title: 'Inline code',
    run: ed => chain(ed).toggleCode().run(), active: ed => ed.isActive('code') },
  { icon: 'codeBlock', label: null, title: 'Code block',
    run: ed => chain(ed).toggleCodeBlock().run(), active: ed => ed.isActive('codeBlock') },
  { icon: 'link', label: null, title: 'Link', run: ed => void addLink(ed),
    active: ed => ed.isActive('link') },
  { icon: 'photo', label: null, title: 'Insert image',
    run: (ed, sid) => void insertImage(ed, sid) },
];

// The dialog outlives the native selection: on an empty selection the URL
// becomes linked text at the caret; otherwise setLink wraps it. Clicking
// Link on an existing link removes it.
async function addLink(ed: Editor): Promise<void> {
  // Link toggles: clicking on an existing link removes it, without a prompt.
  if (ed.isActive('link')) {
    chain(ed).extendMarkRange('link').unsetLink().run();
    return;
  }
  const href = await promptDialog('Link', 'URL (https://…)');
  if (!href) return;
  if (ed.state.selection.empty) {
    // Marks-based insert: parsing an HTML string would let a crafted URL
    // break out of the href attribute.
    chain(ed).insertContent({ type: 'text', text: href,
      marks: [{ type: 'link', attrs: { href } }] }).run();
    return;
  }
  chain(ed).extendMarkRange('link').setLink({ href }).run();
}

async function insertImage(ed: Editor, spaceId: string): Promise<void> {
  const input = h('input', { type: 'file', accept: 'image/*' }) as HTMLInputElement;
  input.click();
  input.addEventListener('change', async () => {
    const file = input.files?.[0];
    if (!file) return;
    try {
      // Images live in the board space's node tree; the post references them
      // by plain node URL (no token — one is injected per viewer on render).
      const node = await api.uploadFile(spaceId, null, file);
      const alt = file.name.replace(/\.[^.]+$/, '');
      chain(ed).setImage({ src: `/api/v1/nodes/${node.id}/content`, alt }).run();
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
  destroy(): void;
}

// The restrictive allowlist for everything crossing the stored-body boundary.
// b/i/strike/del stay listed: they are what legacy content and DOMPurify's
// non-semantic aliases produce, and div carries pasted paragraphs — dropping
// any silently strips formatting the user just applied.
const RICH_SANITIZE = {
  ALLOWED_TAGS: ['p', 'br', 'div', 'strong', 'em', 'b', 'i', 'u', 's', 'strike', 'del',
                 'code', 'pre', 'blockquote', 'ul', 'ol', 'li', 'a', 'img', 'h1', 'h2',
                 'h3', 'table', 'thead', 'tbody', 'tr', 'th', 'td', 'hr'],
  ALLOWED_ATTR: ['href', 'src', 'alt', 'title'],
};

export function createRichEditor(spaceId: string, placeholder: string): RichEditor {
  const ed = document.createElement('div');
  const editor = new Editor({
    element: ed,
    extensions: [
      StarterKit.configure({
        heading: { levels: [1, 2, 3] },
        link: { openOnClick: false },
      }),
      Image,
      Placeholder.configure({ placeholder }),
    ],
    editorProps: {
      attributes: { class: 'rich-area', role: 'textbox', 'aria-multiline': 'true' },
    },
  });

  const toolbar = h('div', { class: 'rich-toolbar', role: 'toolbar' });
  const toolBtns: Array<{ active: Tool['active']; btn: HTMLButtonElement }> = [];
  for (const tool of tools) {
    const btn = h('button', { type: 'button', class: 'rich-btn', title: tool.title },
      tool.icon != null ? icon(tool.icon) : tool.label);
    btn.addEventListener('click', () => tool.run(editor, spaceId));
    btn.addEventListener('mousedown', ev => ev.preventDefault()); // keep selection
    toolbar.append(btn);
    toolBtns.push({ active: tool.active, btn });
  }
  // Every state change (selection, marks, doc) re-evaluates button states —
  // ProseMirror owns caret semantics, so the toolbar just mirrors the model.
  const updateActive = (): void => {
    for (const { active, btn } of toolBtns) {
      btn.classList.toggle('active', active != null && active(editor));
    }
  };
  editor.on('transaction', updateActive);
  // ProseMirror views hold listeners and plugin state; without this every
  // re-render leaks an editor. The nav-away hook is the app's cleanup point.
  let dead = false;
  const offNav = on('nav-away', () => destroy());
  const destroy = (): void => {
    if (dead) return;
    dead = true;
    offNav();
    editor.destroy();
  };

  return {
    el: h('div', { class: 'rich-editor' }, toolbar, ed),
    focus: () => editor.commands.focus(),
    getBody: () => {
      const box = document.createElement('div');
      box.innerHTML = DOMPurify.sanitize(editor.getHTML(), RICH_SANITIZE);
      // Whitespace-only bodies count as empty even when a node holds them.
      if ((box.textContent ?? '').trim() === '' && box.querySelector('img') == null) return '';
      return box.innerHTML.trim();
    },
    setBody: (html: string) => {
      const box = document.createElement('div');
      box.innerHTML = DOMPurify.sanitize(html, RICH_SANITIZE);
      editor.commands.setContent(box.innerHTML);
    },
    clear: () => {
      editor.commands.clearContent();
    },
    destroy: () => {
      if (dead) return;
      dead = true;
      offNav();
      editor.destroy();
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
