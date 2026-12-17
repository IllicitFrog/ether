// Contacts space view: an address book of people bars with the standard
// fields, grouped by name letter with a side rail that jumps to a letter.
// Bars optionally carry a linked account (this server or a friend domain)
// with presence and an open-chat action.

import { api, type Contact, type LinkedAccount } from '../api';
import { confirmDialog } from './dialog';
import { clear, h } from '../dom';
import { icon } from '../icons';
import { sharedTag } from './app-shell';
import { toast } from './toast';

interface PickedAccount {
  id: string; // the users.id to store as linked_user_id
  handle: string; // user@domain display form (bare username for locals)
}

interface Suggestion {
  handle: string;
  domain: string; // '' for local accounts
  id: string | null; // null = a friend-domain handle that needs chat/resolve
}

// The contact editor dialog: standard fields plus the account link picker.
// Locals carry their id already; friend-domain handles resolve through this
// server (which dials the friend's directory and materializes the shadow).
function contactDialog(
  spaceId: string,
  existing: Contact | null,
  onDone: () => Promise<void>,
): void {
  const errorBox = h('div', { class: 'form-error' });
  let picked: PickedAccount | null =
    existing?.linked != null ? { id: existing.linked.id, handle: existing.linked.handle } : null;

  const name = h('input', { type: 'text', placeholder: 'Full name',
    value: existing?.name ?? '' }) as HTMLInputElement;
  const organization = h('input', { type: 'text', placeholder: 'Organization (optional)',
    value: existing?.organization ?? '' }) as HTMLInputElement;
  const emails = h('textarea', { rows: '2',
    placeholder: 'One email per line',
  }) as HTMLTextAreaElement;
  emails.value = existing?.emails.join('\n') ?? '';
  const phones = h('textarea', { rows: '2',
    placeholder: 'One phone per line',
  }) as HTMLTextAreaElement;
  phones.value = existing?.phones.join('\n') ?? '';
  const address = h('input', { type: 'text', placeholder: 'Postal address (optional)',
    value: existing?.address ?? '' }) as HTMLInputElement;
  const birthday = h('input', { type: 'text', placeholder: 'Birthday (optional)',
    value: existing?.birthday ?? '' }) as HTMLInputElement;
  const notes = h('textarea', { rows: '3', placeholder: 'Notes (optional)' }) as HTMLTextAreaElement;
  notes.value = existing?.notes ?? '';

  const badge = h('span', { class: 'contacts-link-badge' });
  const renderBadge = (): void => {
    badge.replaceChildren(
      picked != null
        ? h('span', { class: 'p-badge' }, picked.handle)
        : h('span', { class: 'p-muted' }, 'Not linked'));
  };
  renderBadge();

  // Account dropdown: every addressable account in one place — locals with
  // their ids, friend-domain users as user@domain handles (resolved through
  // this server on pick). A filter box narrows the list; a domain select
  // appears alongside it when a friend server is configured.
  const accounts: Suggestion[] = [];
  let accountsLoaded = false;
  let dropOpen = false;
  let query = '';
  let domainFilter: string | null = null; // null = all domains
  let pickerDomains: Array<{ domain: string; label: string }> = [];

  const dropSearch = h('input', { type: 'search',
    placeholder: 'Filter accounts…' }) as HTMLInputElement;
  const dropDomains = h('select', { class: 'contacts-domain-select' }) as HTMLSelectElement;
  const dropList = h('div', { class: 'contacts-drop-list' });
  const dropRow = h('div', { class: 'contacts-drop-row' });
  const dropdown = h('div', { class: 'contacts-dropdown', style: { display: 'none' } },
    dropRow, dropList);

  const pick = async (s: Suggestion): Promise<void> => {
    if (s.id == null) {
      try {
        const resolved = await api.chatResolve(s.handle);
        picked = { id: resolved.id, handle: resolved.handle };
      } catch (err) {
        toast((err as Error).message, 'error');
        return;
      }
    } else {
      picked = { id: s.id, handle: s.handle };
    }
    renderBadge();
    renderSelectLabel();
    closeDropdown();
  };

  const renderPanel = (): void => {
    const visible = accounts.filter((a) =>
      (domainFilter === null || a.domain === domainFilter) &&
      a.handle.toLowerCase().includes(query.toLowerCase()));
    dropList.replaceChildren(
      ...(visible.length > 0
        ? visible.map((s) => h('button', {
          type: 'button', // a submit default would save the whole form
          class: 'contacts-drop-item',
          onClick: () => void pick(s),
        }, s.handle))
        : [h('span', { class: 'p-muted contacts-drop-empty' }, 'No accounts match')]));
  };

  // The domain selector appears only when a friend server is configured:
  // an offline friend still lists its domain, it just has no people.
  const renderDomains = (): void => {
    const hasFriend = pickerDomains.some((d) => d.domain !== '');
    if (!hasFriend) {
      dropDomains.replaceChildren();
      dropDomains.style.display = 'none';
      return;
    }
    dropDomains.style.display = '';
    dropDomains.replaceChildren(
      h('option', { value: '__all__' }, 'All domains'),
      ...pickerDomains.map((d) => h('option',
        { value: d.domain }, d.domain === '' ? 'Local' : d.domain)));
    dropDomains.value = domainFilter === null ? '__all__' : domainFilter;
  };

  // The panel is fixed-positioned at the trigger: inside the scrolling modal
  // an in-flow panel would land below the fold, and scroll/resize keeps it
  // glued to its anchor.
  const positionDropdown = (): void => {
    const rect = selectBtn.getBoundingClientRect();
    dropdown.style.left = `${Math.max(8, rect.left)}px`;
    dropdown.style.width = `${rect.width}px`;
    if (window.innerHeight - rect.bottom < 280) {
      dropdown.style.top = '';
      dropdown.style.bottom = `${window.innerHeight - rect.top + 4}px`;
    } else {
      dropdown.style.bottom = '';
      dropdown.style.top = `${rect.bottom + 4}px`;
    }
  };

  const closeDropdown = (): void => {
    if (!dropOpen) return;
    dropOpen = false;
    dropdown.style.display = 'none';
    query = '';
    domainFilter = null;
    dropSearch.value = '';
    dropDomains.value = '__all__';
    window.removeEventListener('scroll', reposition, true);
    window.removeEventListener('resize', reposition);
    document.removeEventListener('click', onOutside);
  };

  // Fixed panels must follow their anchor through modal scrolls and window
  // resizes; only a click outside closes.
  const reposition = (): void => {
    if (dropOpen) positionDropdown();
  };
  const onOutside = (ev: Event): void => {
    if (!dropOpen) return;
    const target = ev.target as Node | null;
    if (target != null && (dropdown.contains(target) || selectBtn.contains(target))) {
      return;
    }
    closeDropdown();
  };

  const openDropdown = async (): Promise<void> => {
    if (dropOpen) return;
    dropOpen = true;
    dropdown.style.display = '';
    positionDropdown();
    window.addEventListener('scroll', reposition, true);
    window.addEventListener('resize', reposition);
    document.addEventListener('click', onOutside);
    if (!accountsLoaded) {
      dropList.replaceChildren(h('span', { class: 'p-muted contacts-drop-empty' }, 'Loading…'));
      try {
        pickerDomains = await api.chatDomains();
        const groups = await Promise.all(pickerDomains.map(async (d) => {
          try {
            if (d.domain === '') {
              // Locals carry their id; no resolve round-trip needed.
              const users = await api.listUsers('');
              return users.map((u) => ({ handle: u.username, domain: '', id: u.id }));
            }
            const handles = await api.chatPeople(d.domain);
            return handles.map((handle) => ({ handle, domain: d.domain, id: null }));
          } catch {
            return []; // an offline friend just contributes nobody
          }
        }));
        for (const group of groups) {
          for (const entry of group) {
            if (accounts.every((a) => a.handle !== entry.handle)) {
              accounts.push(entry);
            }
          }
        }
        accounts.sort((a, b) => a.handle.toLowerCase().localeCompare(b.handle.toLowerCase()));
        accountsLoaded = true;
      } catch (err) {
        dropList.replaceChildren(h('span', { class: 'p-muted contacts-drop-empty' },
          (err as Error).message));
        return;
      }
    }
    renderDomains();
    renderPanel();
  };

  dropSearch.addEventListener('input', () => {
    query = dropSearch.value.trim().toLowerCase();
    renderPanel();
  });
  dropDomains.addEventListener('change', () => {
    domainFilter = dropDomains.value === '__all__' ? null : dropDomains.value;
    renderPanel();
  });
  dropRow.append(dropSearch, dropDomains);

  const selectBtn = h('button', {
    type: 'button', class: 'contacts-select',
    onClick: () => (dropOpen ? closeDropdown() : void openDropdown()),
  });
  const renderSelectLabel = (): void => {
    selectBtn.replaceChildren(
      picked != null ? picked.handle : 'Pick an account…',
      h('span', { class: 'contacts-select-chevron' }, icon('chevronDown')));
  };
  renderSelectLabel();

  const unlink = h('button', {
    class: 'btn ghost', type: 'button', title: 'Remove the account link',
  }, 'Unlink');
  unlink.addEventListener('click', () => {
    picked = null;
    renderBadge();
    renderSelectLabel();
    closeDropdown();
  });

  const done = (): void => backdrop.remove();
  const error = (err: unknown): void => {
    errorBox.textContent = (err as Error).message;
  };

  const form = h('form', {
    onSubmit: async (event: Event) => {
      event.preventDefault();
      const input = {
        name: name.value.trim(),
        organization: organization.value.trim(),
        emails: emails.value.split('\n').map((line) => line.trim()).filter((line) => line !== ''),
        phones: phones.value.split('\n').map((line) => line.trim()).filter((line) => line !== ''),
        address: address.value.trim(),
        birthday: birthday.value.trim(),
        notes: notes.value.trim(),
        linked_user_id: picked?.id ?? null,
      };
      if (!input.name) {
        errorBox.textContent = 'Please enter a name.';
        return;
      }
      try {
        if (existing != null) {
          await api.updateContact(spaceId, existing.id, input);
          toast('Contact updated', 'success');
        } else {
          await api.createContact(spaceId, input);
          toast('Contact added', 'success');
        }
        done();
        await onDone();
      } catch (err) {
        error(err);
      }
    },
  },
    h('div', { class: 'field' }, h('label', null, 'Name'), name),
    h('div', { class: 'field' }, h('label', null, 'Organization'), organization),
    h('div', { class: 'contacts-form-row' },
      h('div', { class: 'field' }, h('label', null, 'Emails'), emails),
      h('div', { class: 'field' }, h('label', null, 'Phones'), phones)),
    h('div', { class: 'contacts-form-row' },
      h('div', { class: 'field' }, h('label', null, 'Address'), address),
      h('div', { class: 'field' }, h('label', null, 'Birthday'), birthday)),
    h('div', { class: 'field' }, h('label', null, 'Notes'), notes),
    h('div', { class: 'field' },
      h('label', null, 'Linked account'),
      h('div', { class: 'contacts-link-row' }, selectBtn, unlink, badge),
      dropdown),
    errorBox,
    h('div', { class: 'row-between' },
      h('button', { class: 'btn ghost', type: 'button', onClick: done }, 'Cancel'),
      h('button', { class: 'btn primary', type: 'submit' },
        existing != null ? 'Save' : 'Add contact')));

  const backdrop = h('div', { class: 'modal-backdrop' },
    h('div', { class: 'modal contacts-modal' },
      h('div', { class: 'modal-head' },
        h('h2', null, existing != null ? 'Edit contact' : 'New contact')),
      form));
  backdrop.addEventListener('click', (event) => {
    if (event.target === backdrop) done();
  });
  document.body.append(backdrop);
  name.focus();
}

export async function contactsView(main: HTMLElement, spaceId: string): Promise<void> {
  const body = h('div', { class: 'contacts' });
  let contacts: Contact[] = [];
  let q = '';
  let searchTimer = 0;

  const search = h('input', {
    type: 'search',
    placeholder: 'Search contacts…',
    onInput: () => {
      q = search.value.trim();
      window.clearTimeout(searchTimer);
      searchTimer = window.setTimeout(() => void refresh(true), 300);
    },
  }) as HTMLInputElement;

  const copy = (value: string): void => {
    void navigator.clipboard.writeText(value).then(
      () => toast(`Copied ${value}`, 'success'),
      () => toast('Could not copy', 'error'),
    );
  };

  const openChat = async (linked: LinkedAccount): Promise<void> => {
    try {
      await api.createConversation([linked.id], '');
      location.hash = '#/messages';
    } catch (err) {
      toast((err as Error).message, 'error');
    }
  };

  // One horizontal bar per contact: name, a muted info line, then actions.
  const contactRow = (c: Contact): HTMLElement => {
    const linked = c.linked;
    const actions: HTMLElement[] = [];
    if (linked != null) {
      const chat = h('button', {
        class: 'btn soft', title: `Open a chat with @${linked.handle}`,
      }, icon('chat'));
      chat.addEventListener('click', () => void openChat(linked));
      actions.push(chat);
    }
    if (c.can_edit) {
      const edit = h('button', { class: 'btn soft', title: 'Edit' }, icon('pencil'));
      edit.addEventListener('click', () => {
        contactDialog(spaceId, c, () => refresh(true));
      });
      actions.push(edit);
    }
    if (c.can_delete) {
      const del = h('button', {
        class: 'btn soft danger-hover', title: 'Delete',
      }, icon('trash'));
      del.addEventListener('click', async () => {
        const ok = await confirmDialog(
          'Delete contact', `“${c.name}” is removed from this address book.`, 'Delete');
        if (!ok) return;
        try {
          await api.deleteContact(spaceId, c.id);
          toast('Contact deleted', 'success');
          await refresh(true);
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
      actions.push(del);
    }
    const info = [c.organization, c.emails[0], c.phones[0], c.address]
      .filter((value): value is string => value != null && value !== '')
      .slice(0, 3)
      .join(' · ');
    const row = h('div', { class: 'contact-row' },
      h('span', { class: 'contact-row-name' }, c.name),
      linked != null
        ? h('span', { class: `contact-row-presence presence-dot ${linked.presence}`,
            title: linked.presence === '' ? 'not in chat yet' : linked.presence })
        : null,
      info !== '' ? h('span', { class: 'contact-row-info p-muted', title: info }, info) : null,
      h('span', { class: 'contact-row-actions' }, ...actions));
    // Clicking anywhere on the info line copies the primary email.
    if (c.emails[0]) {
      row.querySelector('.contact-row-info')?.addEventListener('click', () => copy(c.emails[0]));
    }
    return row;
  };

  const render = (): void => {
    const add = h('button', { class: 'btn primary' }, icon('plus'), 'Add contact');
    add.addEventListener('click', () => {
      contactDialog(spaceId, null, () => refresh(true));
    });

    // Group by the name's first letter (A..Z, everything else under #):
    // letter headers separate the bars, and the side rail jumps to them.
    const byLetter = new Map<string, Contact[]>();
    for (const c of contacts) {
      const first = (c.name.trim()[0] ?? '#').toUpperCase();
      const letter = /[A-Z]/.test(first) ? first : '#';
      const bucket = byLetter.get(letter);
      if (bucket) {
        bucket.push(c);
      } else {
        byLetter.set(letter, [c]);
      }
    }
    const letters = [...byLetter.keys()].sort((a, b) => (a === '#' ? 1 : b === '#' ? -1 : a.localeCompare(b)));
    const present = new Set(letters);

    const rail = h('div', { class: 'contacts-index-alpha' },
      ...[...'ABCDEFGHIJKLMNOPQRSTUVWXYZ#'].map((l) => h('button', {
        class: `contacts-alpha-letter${present.has(l) ? '' : ' dim'}`,
        title: present.has(l) ? `Jump to ${l}` : `No ${l} contacts`,
        onClick: () => {
          document.getElementById(`contacts-group-${l}`)?.scrollIntoView({ block: 'start' });
        },
      }, l)));

    const list = h('div', { class: 'contacts-list' },
      ...letters.flatMap((letter) => {
        const bucket = byLetter.get(letter) ?? [];
        return [
          h('div', { class: 'contacts-group-head', id: `contacts-group-${letter}` }, letter),
          ...bucket.map(contactRow),
        ];
      }));

    body.replaceChildren(
      h('div', { class: 'recipe-head' },
        h('h1', { class: 'page-title' }, 'Contacts'),
        sharedTag(spaceId),
        h('span', { class: 'spacer' }),
        h('div', { class: 'recipe-search' }, icon('search'), search),
        add),
      contacts.length > 0
        ? h('div', { class: 'contacts-index' }, list, rail)
        : h('div', { class: 'empty-state' }, icon('contacts'),
          h('strong', null, 'No contacts yet'),
          h('span', { class: 'drop-hint' },
            'Add people here \u2014 link an account to open a chat with one click.')));
  };

  async function refresh(keepFocus = false): Promise<void> {
    contacts = await api.listContacts(spaceId, q || undefined);
    render();
    if (!keepFocus) search.value = q;
  }

  await refresh();
  clear(main);
  main.append(body);
}
