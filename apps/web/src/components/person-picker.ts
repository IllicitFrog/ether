// Domain + person dropdowns for the sharing surfaces, matching the chat
// picker's shape: a local domain lists this server's users, a friend domain
// lists that server's live directory as name@domain handles, and picking a
// handle resolves it into a shadow principal here. The trailing option
// accepts any name@domain typed by hand.

import { api } from '../api';
import { h } from '../dom';

export interface PersonPick {
  id: string;
  name: string;
}

export interface PersonPickerOptions {
  // Restrict the list to accepted friends (chats and direct shares): no
  // domain dropdown, no free-text handle — friendship is pre-established.
  friendsOnly?: boolean;
  // Local accounts only (group invites): federated members cannot use space
  // grants across domains, so there is nothing to invite them into.
  localOnly?: boolean;
}

export interface PersonPicker {
  // A .field div: Domain + User selects, the hand-entry input, error line.
  element: HTMLElement;
  // The current selection, resolved to a member id (may hit the friend's
  // directory). Null when nothing is chosen; throws on a bad handle.
  picked(): Promise<PersonPick | null>;
  clear(): void;
  onChange(callback: () => void): void;
}

export function personPicker(options: PersonPickerOptions = {}): PersonPicker {
  const friendsOnly = options.friendsOnly === true;
  const localOnly = options.localOnly === true;
  let domains: Array<{ domain: string; label: string }> = [{ domain: '', label: 'Local' }];
  const listeners: Array<() => void> = [];
  const domainSelect = h('select') as HTMLSelectElement;
  const peopleSelect = h('select') as HTMLSelectElement;
  const handleInput = h('input', {
    type: 'text',
    class: 'hidden',
    placeholder: 'name@friend-domain',
  }) as HTMLInputElement;
  const errorBox = h('div', { class: 'form-error' });
  const notify = () => {
    for (const listener of listeners) listener();
  };
  // Without friends there is nothing to pick: the domain box collapses and
  // the user list fills the row.
  const selects = h('div', { class: 'grid-2' }, domainSelect, peopleSelect);

  const loadPeople = async () => {
    handleInput.classList.add('hidden');
    peopleSelect.replaceChildren(h('option', { value: '' }, 'Loading…'));
    try {
      const options = [h('option', { value: '' }, '— pick a user —')];
      if (friendsOnly) {
        for (const f of await api.friendList()) {
          options.push(h('option', { value: f.id }, f.handle));
        }
        if (options.length === 1) {
          options.push(h('option', { value: '' }, '— no friends yet — add some in Social —'));
        }
      } else if (localOnly || domainSelect.value === '') {
        for (const user of await api.listUsers('')) {
          options.push(h('option', { value: user.id }, user.username));
        }
      } else {
        for (const handle of await api.chatPeople(domainSelect.value)) {
          options.push(h('option', { value: `__handle__:${handle}` }, handle));
        }
        options.push(h('option', { value: '__handle__' }, 'name@domain by hand…'));
      }
      peopleSelect.replaceChildren(...options);
    } catch {
      peopleSelect.replaceChildren(h('option', { value: '' }, 'Could not load people'));
    }
    notify();
  };

  domainSelect.addEventListener('change', () => void loadPeople());
  peopleSelect.addEventListener('change', () => {
    if (peopleSelect.value === '__handle__') {
      handleInput.classList.remove('hidden');
      handleInput.focus();
    } else {
      handleInput.classList.add('hidden');
    }
    notify();
  });
  handleInput.addEventListener('input', notify);

  void (async () => {
    if (localOnly) {
      selects.replaceChildren(peopleSelect);
      void loadPeople();
      return;
    }
    if (friendsOnly) {
      // One flat list: friends carry their own uuid, no resolution needed.
      selects.replaceChildren(peopleSelect);
      void loadPeople();
      return;
    }
    try {
      const listed = await api.chatDomains();
      if (listed.length > 0) domains = listed;
    } catch {
      // Federation off: local only.
    }
    domainSelect.replaceChildren(...domains.map((d) => h('option', { value: d.domain }, d.label)));
    if (domains.length === 1) selects.replaceChildren(peopleSelect);
    void loadPeople();
  })();

  return {
    element: h('div', { class: 'field' },
      h('label', null, 'User'),
      selects,
      handleInput,
      errorBox),
    async picked(): Promise<PersonPick | null> {
      errorBox.textContent = '';
      const manual = handleInput.classList.contains('hidden') ? '' : handleInput.value.trim();
      if (manual) {
        const user = await api.chatResolve(manual);
        return { id: user.id, name: manual };
      }
      const value = peopleSelect.value;
      if (!value) return null;
      if (friendsOnly) {
        return { id: value, name: peopleSelect.selectedOptions[0]?.textContent ?? value };
      }
      if (value.startsWith('__handle__:')) {
        const handle = value.slice('__handle__:'.length);
        const user = await api.chatResolve(handle);
        return { id: user.id, name: handle };
      }
      return { id: value, name: peopleSelect.selectedOptions[0]?.textContent ?? value };
    },
    clear() {
      if (domainSelect.value !== '') {
        domainSelect.value = '';
        void loadPeople();
      } else {
        peopleSelect.value = '';
        handleInput.classList.add('hidden');
        handleInput.value = '';
      }
      errorBox.textContent = '';
    },
    onChange(callback: () => void) {
      listeners.push(callback);
    },
  };
}
