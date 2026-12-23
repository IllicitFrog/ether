// Fediverse view: the user's ActivityPub identity, follows rail and timeline.
// Personal like the vault — no shares, no grants. Remote HTML is sanitized
// with the board allowlist (feeds rules); media plays from token-gated
// etherd paths only, never the remote origin (the domain is the only
// fingerprint we leave behind).
import DOMPurify from 'dompurify';
import { api, type FediverseFollow, type FediverseMediaRef, type FediverseTimelineItem } from '../api';
import { clear, h } from '../dom';
import { icon } from '../icons';
import { toast } from './toast';

function when(stamp: string): string {
  const ts = Date.parse(stamp);
  if (Number.isNaN(ts)) return stamp;
  const secs = Math.max(0, (Date.now() - ts) / 1000);
  if (secs < 60) return 'just now';
  if (secs < 3600) return `${Math.floor(secs / 60)} min ago`;
  if (secs < 86400) return `${Math.floor(secs / 3600)} h ago`;
  return new Date(ts).toLocaleDateString();
}

// Remote HTML: the restrictive board allowlist, links out with noopener.
function renderRemoteHtml(html: string): HTMLElement {
  const box = h('div', { class: 'board-md feed-summary' });
  box.innerHTML = DOMPurify.sanitize(html, {
    ALLOWED_TAGS: ['p', 'br', 'div', 'strong', 'em', 'b', 'i', 'u', 's', 'strike', 'del',
                   'code', 'pre', 'blockquote', 'ul', 'ol', 'li', 'a', 'h1', 'h2', 'h3', 'hr'],
    ALLOWED_ATTR: ['href', 'alt', 'title', 'target', 'rel'],
    ADD_ATTR: ['target'],
  });
  box.querySelectorAll('a[href]').forEach((a) => {
    const anchor = a as HTMLAnchorElement;
    anchor.target = '_blank';
    anchor.rel = 'noopener noreferrer';
  });
  return box;
}

// Media element by mime; non-media gets a save button instead.
function mediaView(m: FediverseMediaRef): HTMLElement {
  const mime = m.mime.toLowerCase();
  if (mime.startsWith('video/')) {
    return h('video', { src: m.playback_url, controls: true, class: 'fed-media' });
  }
  if (mime.startsWith('audio/')) {
    return h('audio', { src: m.playback_url, controls: true });
  }
  if (mime.startsWith('image/')) {
    return h('img', { src: m.playback_url, class: 'fed-media', alt: '' });
  }
  const save = h('button', { class: 'btn soft' }, 'Save to files');
  save.addEventListener('click', () => void saveToFiles(m));
  return save;
}

// Copies a cached attachment into a files space via the ordinary upload
// path, so the tray syncs it like any other file.
async function saveToFiles(m: FediverseMediaRef): Promise<void> {
  try {
    const spaces = await api.listSpaces();
    const target = spaces.find((sp) => sp.kind === 'files');
    if (target === undefined) {
      toast('Create a files space first — nowhere to save into', 'error');
      return;
    }
    const blob = await (await fetch(m.playback_url)).blob();
    const ext = m.mime.split('/')[1]?.split(';')[0] ?? 'bin';
    const file = new File([blob], `fediverse-${Date.now()}.${ext}`, { type: m.mime });
    await api.uploadFile(target.id, null, file);
    toast(`Saved to ${target.name}`, 'success');
  } catch (err) {
    toast((err as Error).message, 'error');
  }
}

function timelineItemView(item: FediverseTimelineItem): HTMLElement {
  const kindBadge = item.kind !== 'note' ? h('span', { class: 'p-badge' }, item.kind) : '';
  const card = h('div', { class: 'card settings-card' },
    h('div', { class: 'admin-table-head' },
      h('h2', null, item.actor_handle || item.actor_url, ' ', kindBadge),
      h('span', { class: 'drop-hint' }, when(item.published_at), item.read ? '' : '  ● new')));
  const content = renderRemoteHtml(item.content_html);
  for (const m of item.media) {
    content.append(mediaView(m));
  }
  const open = h('button', { class: 'btn soft' }, icon('restore'), 'Open');
  open.addEventListener('click', () => {
    void api.markRead(item.id).catch(() => undefined);
    window.open(item.actor_url, '_blank', 'noopener');
  });
  card.append(h('div', { class: 'settings-card-body' }, content,
    h('div', { class: 'settings-row-actions' }, open)));
  card.addEventListener('click', () => {
    void api.markRead(item.id).catch(() => undefined);
  });
  return card;
}

export async function fediverseView(main: HTMLElement): Promise<void> {
  const body = h('div', { class: 'fediverse' });
  clear(main);
  main.append(body);

  const identity = await api.identity().catch(() => null);
  if (identity === null) {
    body.replaceChildren(
      h('p', { class: 'p-muted' }, 'Could not load fediverse status.'));
    return;
  }
  if (!identity.enabled) {
    body.replaceChildren(
      h('h1', { class: 'page-title' }, 'Fediverse'),
      h('p', { class: 'p-muted' },
        'Fediverse access is not enabled on this server. An administrator can turn it on ',
        'with the [fediverse] configuration section.'));
    return;
  }
  if (identity.state === 'none' || identity.state === 'rejected') {
    const declinedNote =
      identity.state === 'rejected'
        ? `Your identity request was declined${identity.note ? `: ${identity.note}` : '.'} `
        : '';
    const button = h('button', { class: 'btn primary' }, 'Request a fediverse identity');
    button.addEventListener('click', async () => {
      button.disabled = true;
      try {
        await api.requestIdentity();
        toast('Identity requested — an administrator will review it', 'success');
        await fediverseView(main);
      } catch (err) {
        toast((err as Error).message, 'error');
        button.disabled = false;
      }
    });
    body.replaceChildren(
      h('h1', { class: 'page-title' }, 'Fediverse'),
      h('p', { class: 'p-muted' }, declinedNote,
        'Your fediverse identity will be @<your account>@', h('code', null, identity.domain),
        ' — public posts, follows and replies under this domain. ',
        'Requests are reviewed by an administrator.'),
      button);
    return;
  }
  if (identity.state === 'pending') {
    body.replaceChildren(
      h('h1', { class: 'page-title' }, 'Fediverse'),
      h('p', { class: 'p-muted' },
        'Identity requested (', h('code', null, identity.handle ?? ''),
        ') — waiting for admin approval.'));
    return;
  }

  // ---- approved: the citizen surface ------------------------------------------

  const composeBox = h('div', { class: 'card settings-card' });
  const rail = h('div', { class: 'feeds-rail' });
  const stream = h('div', { class: 'feeds-stream' });
  body.replaceChildren(
    h('h1', { class: 'page-title' }, 'Fediverse'),
    h('p', { class: 'p-muted' }, h('code', null, `@${identity.handle ?? ''}`),
      ' — public to anyone who follows you'),
    composeBox,
    h('div', { class: 'feeds' }, rail, stream));

  // Compose: plain text in, escaped paragraphs out (render-side sanitizing is
  // defense in depth, not a reason to trust our own editor).
  const editor = h('textarea', {
    class: 'input',
    placeholder: 'Public post — visible to everyone on the fediverse',
    rows: '3',
  }) as HTMLTextAreaElement;
  const postButton = h('button', { class: 'btn primary' }, 'Post publicly');
  composeBox.append(
    h('div', { class: 'settings-card-body' },
      h('div', { class: 'p-field' }, editor),
      h('div', { class: 'p-form-actions' }, postButton)));
  postButton.addEventListener('click', async () => {
    const text = editor.value.trim();
    if (text.length === 0) {
      toast('Write something first', 'error');
      return;
    }
    const escaped = text
      .replaceAll('&', '&amp;')
      .replaceAll('<', '&lt;')
      .replaceAll('>', '&gt;')
      .replaceAll('\n', '<br>');
    postButton.disabled = true;
    try {
      await api.compose(escaped, []);
      editor.value = '';
      toast('Posted to your followers', 'success');
      await refreshTimeline();
    } catch (err) {
      toast((err as Error).message, 'error');
    }
    postButton.disabled = false;
  });

  // ---- follows rail ----------------------------------------------------------

  const railList = h('div');
  const followInput = h('input', {
    class: 'input',
    placeholder: '@channel@instance.example',
  }) as HTMLInputElement;
  const followButton = h('button', { class: 'btn soft' }, 'Follow');
  rail.append(
    h('div', { class: 'admin-table-head' }, h('h2', null, 'Following')),
    h('div', { class: 'settings-row' },
      h('span', { class: 'settings-row-actions' }, followInput, followButton)),
    railList);

  const refreshFollows = async (): Promise<void> => {
    let follows: FediverseFollow[] = [];
    try {
      follows = await api.listFollows();
    } catch (err) {
      toast((err as Error).message, 'error');
      return;
    }
    clear(railList);
    if (follows.length === 0) {
      railList.append(h('p', { class: 'p-muted' }, 'Not following anyone yet.'));
      return;
    }
    for (const follow of follows) {
      const cross = h('button', { class: 'icon-btn', title: 'Unfollow' }, icon('close'));
      cross.addEventListener('click', async () => {
        try {
          await api.unfollowRemote(follow.remote_handle);
          await refreshFollows();
          await refreshTimeline();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
      const badge =
        follow.state === 'accepted' ? '' : h('span', { class: 'p-badge' }, follow.state);
      const name =
        h('span', { class: 'settings-row-name' },
          h('span', null, follow.remote_handle || follow.remote_actor), badge);
      const actions = h('span', { class: 'settings-row-actions' }, cross);
      railList.append(h('div', { class: 'settings-row' }, name, actions));
    }
  };

  const submitFollow = async (): Promise<void> => {
    const handle = followInput.value.trim().replace(/^@/, '');
    if (!handle.includes('@')) {
      toast('Handles look like @user@instance.example', 'error');
      return;
    }
    followButton.disabled = true;
    try {
      const row = await api.followRemote(handle);
      followInput.value = '';
      toast(row.state === 'failed' ? `Follow failed: ${row.last_error}` : `Following ${handle}`,
            row.state === 'failed' ? 'error' : 'success');
      await refreshFollows();
      await refreshTimeline();
    } catch (err) {
      toast((err as Error).message, 'error');
    }
    followButton.disabled = false;
  };
  followButton.addEventListener('click', () => void submitFollow());
  followInput.addEventListener('keydown', (event) => {
    if ((event as KeyboardEvent).key === 'Enter') void submitFollow();
  });

  // ---- timeline ---------------------------------------------------------------

  const timelineBox = h('div');
  const olderButton = h('button', { class: 'btn ghost' }, 'Load older');
  const refreshTimeline = async (): Promise<void> => {
    let items: FediverseTimelineItem[] = [];
    try {
      items = await api.timeline('');
    } catch (err) {
      toast((err as Error).message, 'error');
      return;
    }
    clear(timelineBox);
    if (items.length === 0) {
      timelineBox.append(h('p', { class: 'p-muted' },
        'Nothing yet — follow some accounts and their posts land here.'));
    }
    for (const item of items) {
      timelineBox.append(timelineItemView(item));
      void api.markRead(item.id).catch(() => undefined);
    }
    if (items.length > 0) {
      olderButton.dataset.cursor = items[items.length - 1].published_at;
      timelineBox.append(olderButton);
    } else {
      olderButton.remove();
    }
  };
  olderButton.addEventListener('click', async () => {
    try {
      const cursor = olderButton.dataset.cursor ?? '';
      const more = await api.timeline(cursor);
      for (const item of more) {
        timelineBox.append(timelineItemView(item));
      }
      if (more.length > 0) {
        olderButton.dataset.cursor = more[more.length - 1].published_at;
      } else {
        olderButton.remove();
      }
    } catch (err) {
      toast((err as Error).message, 'error');
    }
  });
  stream.append(timelineBox);

  void refreshFollows();
  await refreshTimeline();
}
