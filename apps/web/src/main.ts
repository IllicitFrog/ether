// Ether SPA entry: hash router + auth guard + view mounting.
//
// Routes:
//   #/login                          auth view
//   #/s/:space                       space root (view depends on kind)
//   #/s/:space/n/:node               folder / document (files, gallery, office)
//   #/s/:space/r/:recipe             recipe page (recipe spaces)
//   #/s/:space/search?q=...          search
//   #/trash                          global trash (every space, owner-labeled)
//   #/sharing                        sharing management page
//   #/messages                       end-to-end encrypted chat
//   #/vault                          password vault
//   #/share/:token[ /n/:node ]       public share
//   #/admin                          admin console (role === admin)
//   #/settings                       user settings (password, spaces)

import './theme.css';
import { api, clearAuth, getToken, setAuth } from './api';
import { clearChatSession } from './chat-session';
import { clear, h } from './dom';
import { appShell, type Nav } from './components/app-shell';
import { audioLibraryView } from './components/audio-library';
import { syncAudioBar } from './components/audio-player';
import { canWriteIn } from './components/browser-view';
import { adminView } from './components/admin-view';
import { authView } from './components/auth-view';
import { boardView } from './components/board-view';
import { notesView } from './components/notes-view';
import { fediverseView } from './components/fediverse-view';
import { feedsView } from './components/feeds-view';
import { diagramsDocView } from './components/diagrams-view';
import { contactsView } from './components/contacts-view';
import { browserView } from './components/browser-view';
import { calendarView } from './components/calendar-view';
import { messagesView } from './components/messages-view';
import { officeDocView, officeView } from './components/office-view';
import { photosView } from './components/photos-view';
import { vaultView } from './components/vault-view';
import { recipeEditView, recipePageView, recipeView } from './components/recipe-view';
import { searchView } from './components/search-view';
import { settingsView } from './components/settings-view';
import { shareView } from './components/share-view';
import { sharingView } from './components/sharing-view';
import { toast } from './components/toast';
import { trashView } from './components/trash-view';
import { emit, on, state } from './state';
import { initPresence } from './presence';
import { disconnect, watchSpace } from './ws';

const appRoot = document.getElementById('app')!;

interface Route {
  space?: string;
  node?: string;
  recipe?: string;
  recipeNew?: boolean;
  recipeEdit?: boolean;
  view: 'auth' | 'files' | 'trash' | 'search' | 'share' | 'sharing' | 'admin'
  | 'settings' | 'messages' | 'vault' | 'fediverse';
  token?: string;
  query?: string;
  // Deep link carries ?view=1: open the node's editor in read-only mode.
  nodeView?: boolean;
}

// Last space the user actually visited: keeps the sidebar Trash link pointing
// somewhere valid on standalone pages (sharing, settings, ...).
let lastSpaceId = '';

function parseHash(): Route {
  const raw = location.hash.replace(/^#\/?/, '');
  const [pathPart, queryPart] = raw.split('?');
  const segments = pathPart.split('/').filter(Boolean);
  const query = new URLSearchParams(queryPart ?? '');
  if (segments[0] === 'share') {
    return { view: 'share', token: segments[1] ?? '', node: segments[3] };
  }
  if (segments[0] === 'trash') {
    return { view: 'trash' };
  }
  if (segments[0] === 'sharing') {
    return { view: 'sharing' };
  }
  if (segments[0] === 'admin') {
    return { view: 'admin' };
  }
  if (segments[0] === 'settings') {
    return { view: 'settings' };
  }
  if (segments[0] === 'messages') {
    return { view: 'messages' };
  }
  if (segments[0] === 'vault') {
    return { view: 'vault' };
  }
  if (segments[0] === 'fediverse') {
    return { view: 'fediverse' };
  }
  if (segments[0] === 'search') {
    return { view: 'search', query: query.get('q') ?? '' };
  }
  if (segments[0] === 's' && segments[1]) {
    if (segments[2] === 'trash') return { view: 'trash' }; // legacy per-space URL
    if (segments[2] === 'search') {
      return { view: 'search', space: segments[1], query: query.get('q') ?? '' };
    }
    if (segments[2] === 'n' && segments[3]) {
      return {
        view: 'files',
        space: segments[1],
        node: segments[3],
        nodeView: query.get('view') === '1',
      };
    }
    if (segments[2] === 'r') {
      if (segments[3] === 'new') {
        return { view: 'files', space: segments[1], recipeNew: true };
      }
      if (segments[3] && segments[4] === 'edit') {
        return { view: 'files', space: segments[1], recipe: segments[3], recipeEdit: true };
      }
      if (segments[3]) {
        return { view: 'files', space: segments[1], recipe: segments[3] };
      }
    }
    return { view: 'files', space: segments[1] };
  }
  return { view: 'auth' };
}

// Accounts flagged by the server (default admin, admin resets) may do nothing
// until they rotate their password: the app renders this card instead of the
// shell, mirroring the API-side guard.
function passwordGate(root: HTMLElement): void {
  const current = h('input', { class: 'input', type: 'password', placeholder: 'Current password' });
  const next = h('input', {
    class: 'input', type: 'password', placeholder: 'New password (8+ characters)',
  });
  const confirm = h('input', { class: 'input', type: 'password', placeholder: 'Repeat new password' });
  const form = h('form', { class: 'p-form' },
    h('div', { class: 'p-field' }, h('span', { class: 'p-label' }, 'Current password'), current),
    h('div', { class: 'p-field' }, h('span', { class: 'p-label' }, 'New password'), next),
    h('div', { class: 'p-field' }, h('span', { class: 'p-label' }, 'Repeat new password'), confirm),
    h('div', { class: 'p-form-actions' },
      h('button', { class: 'btn primary', type: 'submit' }, 'Set new password'),
      h('button', {
        class: 'btn', type: 'button', onClick: async () => {
          await api.logout().catch(() => undefined);
          clearAuth();
          location.hash = '#/login';
        },
      }, 'Sign out')),
  ) as HTMLFormElement;
  form.addEventListener('submit', async (ev) => {
    ev.preventDefault();
    if (next.value !== confirm.value) {
      toast('New passwords do not match', 'error');
      return;
    }
    try {
      await api.changePassword(current.value, next.value);
      toast('Password updated', 'success');
      if (state.user) {
        state.user.must_change_password = false;
        setAuth(getToken(), state.user);
      }
      void render();
    } catch (err) {
      toast((err as Error).message, 'error');
    }
  });
  clear(root);
  root.append(
    h('div', { class: 'auth-wrap' },
      h('div', { class: 'auth-card' },
        h('h1', null, 'Set a new password'),
        h('p', { class: 'p-muted' },
          'This account must change its password before continuing. Other sessions stay signed in.'),
        form)),
  );
}

// One generation counter for the whole render pass: two overlapping renders
// must not race into the DOM, or space A's content lands under space B's
// URL (whoever's fetches resolve last wins — the stale one, usually).
let renderGeneration = 0;

// Re-rendering the same route (badge poll, spaces-changed, a notification
// pointing at where you already are) must not yank the scroll position.
let lastRenderedHash = '';

async function render(): Promise<void> {
  const previousMain = appRoot.querySelector('.main');
  const savedScroll = previousMain instanceof HTMLElement ? previousMain.scrollTop : 0;
  const routeChanged = location.hash !== lastRenderedHash;
  lastRenderedHash = location.hash;
  try {
    await renderInner();
  } finally {
    const main = appRoot.querySelector('.main');
    if (main instanceof HTMLElement) main.scrollTop = routeChanged ? 0 : savedScroll;
  }
}

async function renderInner(): Promise<void> {
  emit('nav-away');
  const route = parseHash();
  const epoch = ++renderGeneration;
  const stale = (): boolean => epoch !== renderGeneration;

  if (route.view === 'share' && route.token) {
    disconnect();
    await shareView(appRoot, route.token, route.node ?? null);
    return;
  }

  if (!getToken()) {
    disconnect();
    clearAuth();
    state.user = null;
    authView(appRoot);
    return;
  }

  try {
    // Always re-validate: a stale cached user (schema drift, revoked session)
    // must never drive rendering — the server is the only truth.
    state.user = await api.me();
  } catch {
    if (stale()) return;
    authView(appRoot);
    return;
  }
  if (stale()) return;
  if (state.user.must_change_password) {
    disconnect();
    passwordGate(appRoot);
    return;
  }

  const [spaces, shared] = await Promise.all([api.listSpaces(), api.sharedWithMe()]);
  if (stale()) return;
  state.shared = shared.map((entry) => ({
    space_id: entry.space_id,
    node_id: entry.node_id,
    role: entry.role,
    owner_username: entry.owner_username,
    group_name: entry.group_name,
  }));
  // Space ids are uuids; anything else (e.g. a stale "#/s/trash" URL from the
  // zero-spaces bug) would be sent to the API and 500. Fall back to the first
  // space instead.
  const routedSpace =
    route.space && /^[0-9a-f-]{36}$/i.test(route.space) ? route.space : undefined;
  const nav: Nav = {
    spaceId: routedSpace ?? spaces[0]?.id ?? '',
    view: route.view === 'search' ? route.view : 'files',
  };
  if (nav.spaceId) lastSpaceId = nav.spaceId;
  if (stale()) return;
  // Every route outside an audio space's file/search view drops the player
  // bar; the space path below remounts (same space = no-op, playback keeps).
  const inAudioSpace = (): string | null => {
    if (route.view !== 'files' && route.view !== 'search') return null;
    const kind = spaces.find((sp) => sp.id === nav.spaceId)?.kind
      ?? shared.find((e) => e.space_id === nav.spaceId)?.space_kind;
    return kind === 'audio' ? nav.spaceId : null;
  };
  const dropAudioBar = (): void => syncAudioBar(null, false);
  if (route.view === 'trash') {
    disconnect();
    dropAudioBar();
    const main = appShell(appRoot, { spaceId: lastSpaceId, view: 'trash' }, spaces, state.user, shared);
    await trashView(main);
    return;
  }
  if (route.view === 'sharing') {
    disconnect();
    dropAudioBar();
    state.spaceId = '';
    const main = appShell(appRoot, { spaceId: lastSpaceId, view: 'sharing' }, spaces, state.user, shared);
    await sharingView(main);
    return;
  }
  if (route.view === 'admin') {
    disconnect();
    dropAudioBar();
    state.spaceId = '';
    const main = appShell(appRoot, { spaceId: lastSpaceId, view: 'page' }, spaces, state.user, shared);
    await adminView(main, state.user);
    return;
  }
  if (route.view === 'settings') {
    disconnect();
    dropAudioBar();
    state.spaceId = '';
    const main = appShell(appRoot, { spaceId: lastSpaceId, view: 'page' }, spaces, state.user, shared);
    await settingsView(main, state.user!);
    return;
  }
  if (route.view === 'messages') {
    disconnect();
    dropAudioBar();
    state.spaceId = '';
    const main = appShell(appRoot, { spaceId: lastSpaceId, view: 'page' }, spaces, state.user, shared);
    await messagesView(main);
    return;
  }
  if (route.view === 'fediverse') {
    disconnect();
    dropAudioBar();
    state.spaceId = '';
    const main = appShell(appRoot, { spaceId: lastSpaceId, view: 'page' }, spaces, state.user, shared);
    await fediverseView(main);
    return;
  }
  if (route.view === 'vault') {
    disconnect();
    dropAudioBar();
    state.spaceId = '';
    const main = appShell(appRoot, { spaceId: lastSpaceId, view: 'page' }, spaces, state.user, shared);
    await vaultView(main);
    return;
  }
  if (!nav.spaceId) {
    dropAudioBar();
    // Fresh account: an empty sidebar invites creating the first space.
    const main = appShell(appRoot, { spaceId: '', view: 'files' }, spaces, state.user, shared);
    clear(main);
    main.append(
      h('div', { class: 'empty-state' },
        h('strong', null, 'Welcome!'),
        h('span', null, 'Create your first space with “New space” to start uploading.')),
    );
    return;
  }
  if (route.view === 'search' && !route.space) {
    // Global search across every visible space, shared ones included.
    disconnect();
    dropAudioBar();
    state.spaceId = '';
    const main = appShell(appRoot, { spaceId: lastSpaceId, view: 'search' }, spaces, state.user, shared);
    await searchView(main, null, route.query ?? '');
    return;
  }
  if (!route.space) {
    location.hash = `#/s/${nav.spaceId}`;
    return;
  }

  watchSpace(nav.spaceId);
  const main = appShell(appRoot, nav, spaces, state.user, shared);
  // Shared spaces are not in the owned list; their kind comes from the grant.
  const spaceKind = spaces.find((sp) => sp.id === nav.spaceId)?.kind
    ?? shared.find((e) => e.space_id === nav.spaceId)?.space_kind
    ?? 'files';
  // The audio player bar lives outside the re-rendered shell so folder
  // navigation never restarts playback: mount it for audio-space views,
  // drop it everywhere else (same-space calls are no-ops).
  syncAudioBar(inAudioSpace(), canWriteIn(nav.spaceId, []));
  if (nav.view === 'search') {
    // The routed space, never the first-space fallback: a stale or foreign
    // sid must 403 the search, not silently search someone else's space.
    await searchView(main, routedSpace ?? null, route.query ?? '');
  } else if (route.recipeNew && spaceKind === 'recipe') {
    await recipeEditView(main, nav.spaceId, null);
  } else if (route.recipeEdit && route.recipe != null && spaceKind === 'recipe') {
    await recipeEditView(main, nav.spaceId, route.recipe);
  } else if (route.recipe != null && spaceKind === 'recipe') {
    await recipePageView(main, nav.spaceId, route.recipe);
  } else if (spaceKind === 'gallery') {
    // Search deep links carry the photo id; the lightbox opens on it.
    await photosView(main, nav.spaceId, route.node ?? null);
  } else if (route.node == null && spaceKind === 'board') {
    await boardView(main, nav.spaceId);
  } else if (route.node == null && spaceKind === 'calendar') {
    await calendarView(main, nav.spaceId);
  } else if (route.node == null && spaceKind === 'recipe') {
    await recipeView(main, nav.spaceId);
  } else if (route.node == null && spaceKind === 'contacts') {
    await contactsView(main, nav.spaceId);
  } else if (route.node == null && spaceKind === 'notes') {
    await notesView(main, nav.spaceId);
  } else if (route.node == null && spaceKind === 'rss') {
    await feedsView(main, nav.spaceId);
  } else if (spaceKind === 'diagrams') {
    if (route.node == null) {
      await officeView(main, nav.spaceId, null, 'diagrams');
    } else {
      await diagramsDocView(main, nav.spaceId, route.node, route.nodeView);
    }
  } else if (spaceKind === 'audio') {
    // The library reads tags (albums, track table); the Folders tab keeps the
    // file browser (upload, trash — tracks are ordinary files). The player
    // bar below is the space's own.
    await audioLibraryView(main, nav.spaceId, route.node ?? null);
  } else if (spaceKind === 'office') {
    if (route.node == null) {
      await officeView(main, nav.spaceId, null);
    } else {
      await officeDocView(main, nav.spaceId, route.node);
    }
  } else {
    await browserView(main, nav.spaceId, route.node ?? null);
  }
}

function navigate(hash: string): void {
  if (location.hash === hash) void render();
  else location.hash = hash;
}

on('auth-ok', () => navigate('#/'));
on('auth-expired', () => {
  state.user = null;
  clearChatSession();
  navigate('#/login');
});
on('spaces-changed', () => void render());
initPresence();

window.addEventListener('hashchange', () => void render());
// A rejected view fetch used to leave a blank pane and no message at all:
// unhandled rejections never hit the 'error' listener.
window.addEventListener('unhandledrejection', (event) => {
  const detail = event.reason instanceof Error ? event.reason.message : String(event.reason);
  console.error(detail);
  toast(`Something went wrong: ${detail}`, 'error');
});
window.addEventListener('error', (event) => {
  if (event.message) toast(event.message, 'error');
});

void render().catch((err: unknown) => {
  toast(`Failed to start: ${(err as Error).message}`, 'error');
});
