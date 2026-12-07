import { h } from '../dom';
import { icon, type IconName } from '../icons';

let host: HTMLElement | null = null;

function ensureHost(): HTMLElement {
  if (!host) {
    host = h('div', { class: 'toasts' });
    document.body.append(host);
  }
  return host;
}

export function toast(message: string, kind: 'info' | 'success' | 'error' = 'info'): void {
  const iconName: IconName = kind === 'error' ? 'close' : 'ether';
  const el = h(
    'div',
    { class: `toast ${kind}` },
    icon(iconName),
    h('span', null, message),
  );
  ensureHost().append(el);
  setTimeout(() => {
    el.remove();
  }, kind === 'error' ? 6000 : 3500);
}
