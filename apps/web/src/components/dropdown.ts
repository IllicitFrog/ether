// Themed dropdown: a palette-styled menu replacing the native <select> popup,
// which the browser renders outside the app's CSS on some platforms.

import { h } from '../dom';
import { icon } from '../icons';

export interface DropdownItem {
  value: string;
  label: string;
}

export function dropdown(opts: {
  value: string;
  items: readonly DropdownItem[];
  onChange: (value: string) => void;
  title?: string;
}): HTMLElement {
  let open = false;
  let value = opts.value;

  const trigger = h('button', {
    class: 'sort-select dropdown-trigger', type: 'button',
    title: opts.title ?? '',
    'aria-haspopup': 'listbox',
    'aria-expanded': 'false',
  });
  const menu = h('div', { class: 'dropdown-menu', role: 'listbox' });

  const current = () => opts.items.find((item) => item.value === value);
  const syncTrigger = () => {
    trigger.replaceChildren(document.createTextNode(current()?.label ?? ''));
    trigger.setAttribute('aria-expanded', open ? 'true' : 'false');
  };
  const syncMenu = () => {
    menu.replaceChildren(...opts.items.map((item) => {
      const row = h('button', {
        class: `dropdown-item${item.value === value ? ' on' : ''}`,
        type: 'button',
        role: 'option',
        'aria-selected': item.value === value ? 'true' : 'false',
        onClick: () => pick(item.value),
      }, item.value === value ? icon('check') : h('span', { class: 'dropdown-check' }),
        h('span', null, item.label));
      return row;
    }));
  };

  const close = () => {
    open = false;
    menu.classList.remove('open');
    syncTrigger();
  };
  const pick = (next: string) => {
    const changed = next !== value;
    value = next;
    close();
    if (changed) opts.onChange(value);
  };

  trigger.addEventListener('click', () => {
    open = !open;
    menu.classList.toggle('open', open);
    syncTrigger();
    if (open) {
      const item = menu.querySelector('.dropdown-item.on');
      item?.scrollIntoView({ block: 'nearest' });
    }
  });
  trigger.addEventListener('keydown', (ev) => {
    const items = opts.items;
    const at = items.findIndex((item) => item.value === value);
    if (ev.key === 'ArrowDown' || ev.key === 'ArrowUp') {
      ev.preventDefault();
      const next = Math.min(Math.max(at + (ev.key === 'ArrowDown' ? 1 : -1), 0), items.length - 1);
      pick(items[next].value);
    } else if (ev.key === 'Escape' && open) {
      ev.preventDefault();
      close();
    }
  });
  // Views rebuild dropdowns on every render: this listener detaches itself
  // once its dropdown has left the document, instead of piling up forever.
  const onDocClick = (ev: Event) => {
    if (!document.contains(wrap)) {
      document.removeEventListener('click', onDocClick);
      return;
    }
    if (open && !wrap.contains(ev.target as Node)) close();
  };
  document.addEventListener('click', onDocClick);

  const wrap = h('div', { class: 'dropdown' }, trigger, menu);
  syncTrigger();
  syncMenu();
  return wrap;
}
