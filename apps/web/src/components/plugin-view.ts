// Generic declarative UI renderer for scrii plugins. Any plugin space renders
// from the same primitive tree (vstack, hstack, grid, section, card, modal,
// text, badge, img, kv, diff, empty, button, form, input, textarea, select,
// upload) without any plugin-specific TypeScript.

import { api, getToken, type SpaceInfo, type UiNode } from '../api';
import { clear, h } from '../dom';
import { icon } from '../icons';
import { toast } from './toast';

function asNodes(value: unknown): UiNode[] {
  return Array.isArray(value) ? (value as UiNode[]) : [];
}

function asObj(value: unknown): Record<string, unknown> {
  return value && typeof value === 'object' && !Array.isArray(value)
    ? (value as Record<string, unknown>)
    : {};
}

export async function pluginView(main: HTMLElement, space: SpaceInfo): Promise<void> {
  let pluginState: Record<string, unknown> = {};
  const token = getToken();

  async function dispatch(action: string, payload: Record<string, unknown> = {}): Promise<void> {
    try {
      const res = await api.pluginAction(space.id, action, payload, pluginState);
      pluginState = res.state;
      if (res.toast) toast(res.toast, 'info');
      paint(res.view);
    } catch (err) {
      toast((err as Error).message, 'error');
    }
  }

  async function uploadFiles(files: FileList): Promise<void> {
    for (const file of Array.from(files)) {
      try {
        await api.uploadFile(space.id, null, file);
      } catch (err) {
        toast(`Upload ${file.name}: ${(err as Error).message}`, 'error');
      }
    }
    toast(`Uploaded ${files.length} file(s)`, 'success');
    await refresh();
  }

  function renderNode(node: UiNode): HTMLElement {
    switch (node.type) {
      case 'vstack': {
        const el = h('div', { class: 'p-vstack' });
        if (typeof node.gap === 'number') el.style.gap = `${node.gap}px`;
        for (const child of asNodes(node.children)) el.append(renderNode(child));
        return el;
      }
      case 'hstack': {
        const el = h('div', { class: 'p-hstack' });
        if (typeof node.gap === 'number') el.style.gap = `${node.gap}px`;
        if (node.align === 'between') el.style.justifyContent = 'space-between';
        else if (node.align === 'end') el.style.justifyContent = 'flex-end';
        else if (node.align === 'center') el.style.justifyContent = 'center';
        for (const child of asNodes(node.children)) el.append(renderNode(child));
        return el;
      }
      case 'grid': {
        const el = h('div', { class: 'p-grid' });
        const minW = typeof node.min_width === 'number' ? node.min_width : 160;
        const cols = typeof node.cols === 'number' ? node.cols : 0;
        el.style.gridTemplateColumns =
          cols > 0 ? `repeat(${cols}, minmax(0, 1fr))` : `repeat(auto-fill, minmax(${minW}px, 1fr))`;
        if (typeof node.gap === 'number') el.style.gap = `${node.gap}px`;
        for (const child of asNodes(node.children)) el.append(renderNode(child));
        return el;
      }
      case 'section': {
        const el = h('section', { class: 'p-section' });
        if (node.title) el.append(h('div', { class: 'gallery-day' }, String(node.title)));
        for (const child of asNodes(node.children)) el.append(renderNode(child));
        return el;
      }
      case 'card': {
        const clickable = typeof node.action === 'string' && node.action.length > 0;
        const el = h('div', { class: clickable ? 'p-card clickable' : 'p-card' });
        if (node.title) el.append(h('div', { class: 'p-card-title' }, String(node.title)));
        if (node.subtitle) el.append(h('div', { class: 'p-card-sub' }, String(node.subtitle)));
        for (const child of asNodes(node.children)) el.append(renderNode(child));
        if (clickable) {
          el.addEventListener('click', () =>
            void dispatch(String(node.action), asObj(node.payload)),
          );
        }
        return el;
      }
      case 'modal': {
        const closeAction = String(node.close_action ?? 'close_modal');
        const backdrop = h('div', { class: 'modal-backdrop' });
        const box = h(
          'div',
          { class: 'modal p-modal' },
          h(
            'div',
            { class: 'modal-head' },
            h('h2', null, String(node.title ?? '')),
            h(
              'button',
              {
                class: 'icon-btn',
                title: 'Close',
                onClick: () => void dispatch(closeAction),
              },
              icon('close'),
            ),
          ),
        );
        const body = h('div', { class: 'p-vstack' });
        body.style.gap = '12px';
        for (const child of asNodes(node.children)) body.append(renderNode(child));
        box.append(body);
        backdrop.append(box);
        backdrop.addEventListener('click', (ev) => {
          if (ev.target === backdrop) void dispatch(closeAction);
        });
        return backdrop;
      }
      case 'text': {
        const variant = String(node.variant ?? 'body');
        if (variant === 'title') return h('h1', { class: 'page-title' }, String(node.value ?? ''));
        if (variant === 'subtitle') return h('h2', { class: 'p-subtitle' }, String(node.value ?? ''));
        if (variant === 'code') return h('pre', { class: 'p-code' }, String(node.value ?? ''));
        return h('p', { class: variant === 'muted' ? 'p-muted' : 'p-body' }, String(node.value ?? ''));
      }
      case 'badge': {
        const tone = String(node.tone ?? 'default');
        return h('span', { class: `p-badge p-badge-${tone}` }, String(node.label ?? ''));
      }
      case 'img': {
        const size = node.size === 1024 ? 1024 : 256;
        const src = api.thumbUrl(String(node.node_id ?? ''), token, size);
        const img = h('img', { src, alt: String(node.alt ?? ''), loading: 'lazy' });
        if (node.aspect === 'square') {
          const btn = h('button', { class: 'gallery-cell', title: String(node.alt ?? '') }, img);
          if (typeof node.action === 'string') {
            btn.addEventListener('click', () =>
              void dispatch(String(node.action), asObj(node.payload)),
            );
          }
          return btn;
        }
        img.className = 'p-img-full';
        return img;
      }
      case 'kv': {
        const grid = h('div', { class: 'meta-grid' });
        for (const row of asNodes(node.rows)) {
          grid.append(
            h('div', { class: 'meta-key' }, String(row.key ?? '')),
            h('div', { class: 'meta-value' }, String(row.value ?? '')),
          );
        }
        return grid;
      }
      case 'diff': {
        const box = h('pre', { class: 'p-diff' });
        for (const row of asNodes(node.lines)) {
          const op = String(row.op ?? 'eq');
          const prefix = op === 'add' ? '+ ' : op === 'del' ? '- ' : '  ';
          box.append(h('div', { class: `p-diff-${op}` }, prefix + String(row.line ?? '')));
        }
        return box;
      }
      case 'empty': {
        return h(
          'div',
          { class: 'empty-state' },
          icon('file'),
          h('strong', null, String(node.title ?? 'Empty')),
          node.subtitle ? h('span', { class: 'drop-hint' }, String(node.subtitle)) : '',
        );
      }
      case 'button': {
        const variant = String(node.variant ?? 'primary');
        const cls =
          variant === 'danger' ? 'btn danger' : variant === 'secondary' ? 'btn soft' : 'btn primary';
        return h(
          'button',
          {
            class: cls,
            type: 'button',
            onClick: () => void dispatch(String(node.action ?? ''), asObj(node.payload)),
          },
          String(node.label ?? 'Action'),
        );
      }
      case 'upload': {
        const input = h('input', {
          type: 'file',
          multiple: 'true',
          accept: String(node.accept ?? '*/*'),
          style: 'display:none',
        }) as HTMLInputElement;
        input.addEventListener('change', () => {
          if (input.files && input.files.length > 0) void uploadFiles(input.files);
          input.value = '';
        });
        const btn = h(
          'button',
          { class: 'btn primary', type: 'button', onClick: () => input.click() },
          icon('upload'),
          String(node.label ?? 'Upload'),
        );
        return h('span', null, input, btn);
      }
      case 'form': {
        const form = h('form', { class: 'p-form' }) as HTMLFormElement;
        for (const child of asNodes(node.children)) form.append(renderNode(child));
        form.append(
          h('div', { class: 'p-form-actions' },
            h('button', { class: 'btn primary', type: 'submit' }, String(node.submit_label ?? 'Submit')),
          ),
        );
        form.addEventListener('submit', (ev) => {
          ev.preventDefault();
          const data: Record<string, unknown> = { ...asObj(node.payload) };
          for (const [k, v] of new FormData(form).entries()) {
            data[k] = typeof v === 'string' ? v : '';
          }
          void dispatch(String(node.action ?? ''), data);
        });
        return form;
      }
      case 'input': {
        const wrap = h('label', { class: 'p-field' });
        if (node.label) wrap.append(h('span', { class: 'p-label' }, String(node.label)));
        wrap.append(
          h('input', {
            class: 'input',
            name: String(node.name ?? ''),
            placeholder: String(node.placeholder ?? ''),
            value: String(node.value ?? ''),
          }),
        );
        return wrap;
      }
      case 'textarea': {
        const wrap = h('label', { class: 'p-field' });
        if (node.label) wrap.append(h('span', { class: 'p-label' }, String(node.label)));
        const ta = h('textarea', {
          class: 'input',
          name: String(node.name ?? ''),
          placeholder: String(node.placeholder ?? ''),
          rows: String(node.rows ?? 3),
        }) as HTMLTextAreaElement;
        ta.value = String(node.value ?? '');
        wrap.append(ta);
        return wrap;
      }
      case 'select': {
        const wrap = h('label', { class: 'p-field' });
        if (node.label) wrap.append(h('span', { class: 'p-label' }, String(node.label)));
        const sel = h('select', { class: 'input', name: String(node.name ?? '') }) as HTMLSelectElement;
        for (const opt of asNodes(node.options)) {
          const o = h('option', { value: String(opt.value ?? '') }, String(opt.label ?? opt.value ?? ''));
          if (String(opt.value ?? '') === String(node.value ?? '')) (o as HTMLOptionElement).selected = true;
          sel.append(o);
        }
        wrap.append(sel);
        return wrap;
      }
      default:
        return h('div', { class: 'p-muted' }, `[unknown primitive: ${node.type}]`);
    }
  }

  function paint(view: UiNode): void {
    clear(main);
    main.append(h('div', { class: 'plugin-view' }, renderNode(view)));
  }

  async function refresh(): Promise<void> {
    try {
      const res = await api.pluginView(space.id, pluginState);
      pluginState = res.state;
      paint(res.view);
    } catch (err) {
      clear(main);
      main.append(
        h('div', { class: 'empty-state' }, icon('close'), h('span', null, (err as Error).message)),
      );
    }
  }

  await refresh();
}
