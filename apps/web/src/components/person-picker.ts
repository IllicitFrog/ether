// Person dropdown for the sharing and chat surfaces: every local user plus
// the caller's own remote friends (handle-labeled). A remote server's user
// list is never offered — remote people appear here only once befriended.

import { api } from '../api';
import { h } from '../dom';

export interface PersonPick {
  id: string;
  name: string;
  domain: string;
}

export interface PersonPicker {
  // A .field div: user select, error line.
  element: HTMLElement;
  // The current selection. Null when nothing is chosen.
  picked(): Promise<PersonPick | null>;
  clear(): void;
  onChange(callback: () => void): void;
}

export function personPicker(opts: { forSharing?: boolean; localOnly?: boolean } = {}): PersonPicker {
  const listeners: Array<() => void> = [];
  const peopleSelect = h('select') as HTMLSelectElement;
  const errorBox = h('div', { class: 'form-error' });
  const byId = new Map<string, { handle: string; domain: string }>();
  const notify = () => {
    for (const listener of listeners) listener();
  };

  const loadPeople = async () => {
    peopleSelect.replaceChildren(h('option', { value: '' }, 'Loading…'));
    try {
      const options = [h('option', { value: '' }, '— pick a person —')];
      // Sharing needs the trust modes: cross-server space grants ride
      // admin-paired servers only, so friends on TOFU-pinned domains are
      // offered but visibly locked. localOnly keeps groups local — only
      // direct person shares cross servers.
      const pairedDomains = opts.forSharing
        ? new Set((await api.chatDomains()).filter((d) => d.mode === 'paired').map((d) => d.domain))
        : null;
      byId.clear();
      for (const person of await api.chatPeople()) {
        if (opts.localOnly && person.domain !== '') continue;
        byId.set(person.id, { handle: person.handle, domain: person.domain });
        const locked = pairedDomains !== null && person.domain !== '' &&
          !pairedDomains.has(person.domain);
        options.push(h('option', { value: person.id, disabled: locked },
          locked ? `${person.handle} — needs admin pairing` : person.handle));
      }
      peopleSelect.replaceChildren(...options);
    } catch {
      peopleSelect.replaceChildren(h('option', { value: '' }, 'Could not load people'));
    }
    notify();
  };

  peopleSelect.addEventListener('change', () => notify());

  void loadPeople();

  return {
    element: h('div', { class: 'field' },
      h('label', null, 'Person'),
      peopleSelect,
      errorBox),
    async picked(): Promise<PersonPick | null> {
      errorBox.textContent = '';
      const value = peopleSelect.value;
      if (!value) return null;
      const person = byId.get(value);
      return { id: value, name: person?.handle ?? value, domain: person?.domain ?? '' };
    },
    clear() {
      peopleSelect.value = '';
      errorBox.textContent = '';
    },
    onChange(callback: () => void) {
      listeners.push(callback);
    },
  };
}
