// Tiny DOM builder — user data only ever lands in text nodes, never markup.

type Child = Node | string | null | undefined | false;

export function h<K extends keyof HTMLElementTagNameMap>(
  tag: K,
  attrs?: Record<string, unknown> | null,
  ...children: Child[]
): HTMLElementTagNameMap[K] {
  const el = document.createElement(tag);
  if (attrs) {
    for (const [key, value] of Object.entries(attrs)) {
      if (value == null || value === false) continue;
      if (key.startsWith('on') && typeof value === 'function') {
        el.addEventListener(key.slice(2).toLowerCase(), value as EventListener);
      } else if (key === 'class') {
        el.className = String(value);
      } else if (key === 'dataset') {
        for (const [dk, dv] of Object.entries(value as Record<string, string>)) {
          el.dataset[dk] = dv;
        }
      } else if (key === 'disabled' || key === 'checked' || key === 'selected') {
        (el as unknown as Record<string, unknown>)[key] = value;
      } else if (key === 'style' && typeof value === 'object') {
        // CSSOM, not a style attribute: the production CSP sends
        // style-src 'self' without 'unsafe-inline', so inline style
        // ATTRIBUTES never apply.
        for (const [prop, css] of Object.entries(value as Record<string, string>)) {
          el.style.setProperty(prop, String(css));
        }
      } else {
        el.setAttribute(key, String(value));
      }
    }
  }
  for (const child of children) {
    if (child == null || child === false) continue;
    el.append(child instanceof Node ? child : document.createTextNode(String(child)));
  }
  return el;
}

export function clear(el: Element): void {
  while (el.firstChild) el.removeChild(el.firstChild);
}
