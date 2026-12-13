// Presence dot: green = online (activity in the last two minutes), red = away
// (activity within the last half hour), nothing rendered when offline.

import { h } from '../dom';

export function presenceDot(presence: '' | 'online' | 'away' | string): HTMLElement | null {
  if (presence !== 'online' && presence !== 'away') return null;
  const label = presence === 'online' ? 'Online' : 'Away';
  return h('span', {
    class: `presence-dot ${presence}`,
    title: label,
    'aria-label': label,
  });
}
