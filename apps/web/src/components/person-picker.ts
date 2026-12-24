// Person dropdown for the sharing surfaces: lists this server's users.

import { api } from '../api';
import { h } from '../dom';

export interface PersonPick {
  id: string;
  name: string;
}

export interface PersonPicker {
  // A .field div: User select, error line.
  element: HTMLElement;
  // The current selection. Null when nothing is chosen.
  picked(): Promise<PersonPick | null>;
  clear(): void;
  onChange(callback: () => void): void;
}

export function personPicker(): PersonPicker {
  const listeners: Array<() => void> = [];
  const peopleSelect = h('select') as HTMLSelectElement;
  const errorBox = h('div', { class: 'form-error' });
  const notify = () => {
    for (const listener of listeners) listener();
  };

  const loadPeople = async () => {
    peopleSelect.replaceChildren(h('option', { value: '' }, 'Loading…'));
    try {
      const options = [h('option', { value: '' }, '— pick a user —')];
      for (const user of await api.listUsers()) {
        options.push(h('option', { value: user.id }, user.username));
      }
      peopleSelect.replaceChildren(...options);
    } catch {
      peopleSelect.replaceChildren(h('option', { value: '' }, 'Could not load users'));
    }
    notify();
  };

  peopleSelect.addEventListener('change', () => notify());

  void loadPeople();

  return {
    element: h('div', { class: 'field' },
      h('label', null, 'User'),
      peopleSelect,
      errorBox),
    async picked(): Promise<PersonPick | null> {
      errorBox.textContent = '';
      const value = peopleSelect.value;
      if (!value) return null;
      return { id: value, name: peopleSelect.selectedOptions[0]?.textContent ?? value };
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
