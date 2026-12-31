// Calendar view for calendar spaces: month grid of events plus Doodle-style
// date polls anyone in the space can vote on. Click a day to add an event.

import { api, type CalendarEvent, type CalendarPoll } from '../api';
import { clear, h } from '../dom';
import { icon } from '../icons';
import { state } from '../state';
import { confirmDialog } from './dialog';
import { sharedTag } from './app-shell';
import { toast } from './toast';

const WEEKDAYS = ['Mon', 'Tue', 'Wed', 'Thu', 'Fri', 'Sat', 'Sun'];
const MONTHS = [
  'January', 'February', 'March', 'April', 'May', 'June',
  'July', 'August', 'September', 'October', 'November', 'December',
];

const dayKey = (d: Date): string =>
  `${d.getFullYear()}-${String(d.getMonth() + 1).padStart(2, '0')}-${String(d.getDate()).padStart(2, '0')}`;

// All-day events are stored as UTC midnight (`…T00:00:00Z`), but the server
// renders timestamps in the DATABASE session's zone: at -06 that midnight
// comes back as `2026-12-12 18:00:00-06`, so the text's own date is a day
// early. The calendar date is the UTC date of the instant, never the text.
const allDayKey = (iso: string): string => {
  const at = new Date(iso);
  return Number.isNaN(at.getTime()) ? iso.slice(0, 10) : at.toISOString().slice(0, 10);
};

// Timed events stay local: they are real instants shown in the viewer's zone.
const eventDayKey = (ev: CalendarEvent, iso: string): string =>
  ev.all_day ? allDayKey(iso) : dayKey(new Date(iso));

// Local midnight on the all-day date, so toLocaleDateString prints that day.
const allDayDate = (iso: string): Date => new Date(`${allDayKey(iso)}T00:00:00`);

const clock = (iso: string): string =>
  new Date(iso).toLocaleTimeString([], { hour: 'numeric', minute: '2-digit' });

function spansDays(ev: CalendarEvent): boolean {
  return ev.ends_at != null && eventDayKey(ev, ev.ends_at) > eventDayKey(ev, ev.starts_at);
}

// Same-day timed events show a range (9:00–12:00); spanning ones save space.
function eventTime(ev: CalendarEvent): string {
  return !spansDays(ev) && ev.ends_at
    ? `${clock(ev.starts_at)}–${clock(ev.ends_at)}`
    : clock(ev.starts_at);
}

function eventWhen(ev: CalendarEvent): string {
  const start = ev.all_day ? allDayDate(ev.starts_at) : new Date(ev.starts_at);
  const day = (d: Date): string => d.toLocaleDateString([], { month: 'short', day: 'numeric' });
  if (!ev.ends_at || !spansDays(ev)) {
    const when = start.toLocaleDateString([], { weekday: 'short', month: 'short', day: 'numeric' });
    return ev.all_day ? when : `${when} · ${eventTime(ev)}`;
  }
  const end = ev.all_day ? allDayDate(ev.ends_at) : new Date(ev.ends_at);
  return ev.all_day
    ? `${day(start)} – ${day(end)}`
    : `${day(start)}, ${clock(ev.starts_at)} – ${day(end)}, ${clock(ev.ends_at)}`;
}

// Multi-day spans appear on every day they cover.
function eventsOnDay(events: CalendarEvent[], key: string): CalendarEvent[] {
  return events.filter((ev) => {
    const start = eventDayKey(ev, ev.starts_at);
    if (start > key) return false;
    if (!ev.ends_at) return start === key;
    return key <= eventDayKey(ev, ev.ends_at);
  });
}

interface NewEventInput {
  title: string;
  date: string;
  time: string;
  endDate: string;
  endTime: string;
  allDay: boolean;
  description: string;
}

function newEventDialog(date?: string): Promise<NewEventInput | null> {
  return new Promise((resolve) => {
    const title = h('input', { type: 'text', placeholder: 'Event title' }) as HTMLInputElement;
    const dateInput = h('input', { type: 'date', value: date ?? dayKey(new Date()) }) as HTMLInputElement;
    const timeInput = h('input', { type: 'time', value: '09:00' }) as HTMLInputElement;
    const endDateInput = h('input',
      { type: 'date', value: date ?? dayKey(new Date()) }) as HTMLInputElement;
    const endTimeInput = h('input', { type: 'time', value: '10:00' }) as HTMLInputElement;
    const allDay = h('input', { type: 'checkbox' }) as HTMLInputElement;
    const description = h('textarea', {
      placeholder: 'Notes (optional)', rows: '3',
    }) as HTMLTextAreaElement;
    // The end follows the start: never before it, never left behind on a
    // change, and both times go grey once the event is all-day.
    const syncEnd = () => {
      if (dateInput.value) {
        endDateInput.min = dateInput.value;
        if (endDateInput.value < dateInput.value) endDateInput.value = dateInput.value;
      }
    };
    dateInput.addEventListener('change', syncEnd);
    allDay.addEventListener('change', () => {
      timeInput.disabled = allDay.checked;
      endTimeInput.disabled = allDay.checked;
    });
    const errorBox = h('div', { class: 'form-error' });
    const done = (value: NewEventInput | null) => {
      backdrop.remove();
      resolve(value);
    };
    const backdrop = h('div', { class: 'modal-backdrop' });
    const form = h('form', {
      onSubmit: (event: Event) => {
        event.preventDefault();
        if (!title.value.trim()) {
          errorBox.textContent = 'Please enter a title.';
          return;
        }
        if (!dateInput.value) {
          errorBox.textContent = 'Please pick a date.';
          return;
        }
        if (!endDateInput.value) {
          errorBox.textContent = 'Please pick an end date.';
          return;
        }
        if (endDateInput.value < dateInput.value) {
          errorBox.textContent = 'The end must be on or after the start date.';
          return;
        }
        if (!allDay.checked) {
          if (!timeInput.value || !endTimeInput.value) {
            errorBox.textContent = 'Please pick times, or mark it all-day.';
            return;
          }
          if (endDateInput.value === dateInput.value && endTimeInput.value <= timeInput.value) {
            errorBox.textContent = 'The end time must be after the start time.';
            return;
          }
        }
        done({
          title: title.value.trim(),
          date: dateInput.value,
          time: timeInput.value,
          endDate: endDateInput.value,
          endTime: endTimeInput.value,
          allDay: allDay.checked,
          description: description.value.trim(),
        });
      },
    },
      h('div', { class: 'field' }, h('label', null, 'Title'), title),
      h('div', { class: 'grid-2' },
        h('div', { class: 'field' }, h('label', null, 'From date'), dateInput),
        h('div', { class: 'field' },
          h('label', null, 'From time'), timeInput,
          h('label', { class: 'cal-all-day' }, allDay, ' All-day'))),
      h('div', { class: 'grid-2' },
        h('div', { class: 'field' }, h('label', null, 'To date'), endDateInput),
        h('div', { class: 'field' }, h('label', null, 'To time'), endTimeInput)),
      h('div', { class: 'field' }, h('label', null, 'Description'), description),
      errorBox,
      h('div', { class: 'row-between' },
        h('button', { class: 'btn ghost', type: 'button', onClick: () => done(null) }, 'Cancel'),
        h('button', { class: 'btn primary', type: 'submit' }, 'Add event')));
    backdrop.append(h('div', { class: 'modal' },
      h('div', { class: 'modal-head' }, h('h2', null, 'New event')), form));
    backdrop.addEventListener('click', (event) => {
      if (event.target === backdrop) done(null);
    });
    document.body.append(backdrop);
    title.focus();
  });
}

function newPollDialog(): Promise<{ question: string; dates: string[] } | null> {
  return new Promise((resolve) => {
    const question = h('input', { type: 'text', placeholder: 'e.g. Which day works for the trip?' }) as HTMLInputElement;
    const dateInputs = h('div', { class: 'poll-dates' },
      h('input', { type: 'date' }) as HTMLInputElement,
      h('input', { type: 'date' }) as HTMLInputElement);
    const more = h('button', { class: 'btn ghost', type: 'button' }, icon('plus'), 'Add date');
    more.addEventListener('click', () => {
      dateInputs.append(h('input', { type: 'date' }) as HTMLInputElement);
    });
    const errorBox = h('div', { class: 'form-error' });
    const done = (value: { question: string; dates: string[] } | null) => {
      backdrop.remove();
      resolve(value);
    };
    const backdrop = h('div', { class: 'modal-backdrop' });
    const form = h('form', {
      onSubmit: (event: Event) => {
        event.preventDefault();
        const dates = Array.from(dateInputs.querySelectorAll('input'))
          .map((i) => (i as HTMLInputElement).value)
          .filter(Boolean);
        if (!question.value.trim()) {
          errorBox.textContent = 'Please enter a question.';
          return;
        }
        if (dates.length < 2) {
          errorBox.textContent = 'Pick at least two dates to choose between.';
          return;
        }
        done({ question: question.value.trim(), dates: [...new Set(dates)] });
      },
    },
      h('div', { class: 'field' }, h('label', null, 'Question'), question),
      h('div', { class: 'field' }, h('label', null, 'Dates to vote on'), dateInputs, more),
      errorBox,
      h('div', { class: 'row-between' },
        h('button', { class: 'btn ghost', type: 'button', onClick: () => done(null) }, 'Cancel'),
        h('button', { class: 'btn primary', type: 'submit' }, 'Create poll')));
    backdrop.append(h('div', { class: 'modal' },
      h('div', { class: 'modal-head' }, h('h2', null, 'New date poll')), form));
    backdrop.addEventListener('click', (event) => {
      if (event.target === backdrop) done(null);
    });
    document.body.append(backdrop);
    question.focus();
  });
}

function eventDetailsDialog(ev: CalendarEvent, onDelete: () => void): void {
  const backdrop = h('div', { class: 'modal-backdrop' });
  const done = () => backdrop.remove();
  const box = h('div', { class: 'modal' },
    h('div', { class: 'modal-head' }, h('h2', null, ev.title)),
    h('p', { class: 'p-muted' }, `${eventWhen(ev)} · by ${ev.author}`),
    ev.description ? h('p', { class: 'cal-event-desc' }, ev.description) : null,
    h('div', { class: 'row-between' },
      h('button', { class: 'btn ghost', type: 'button', onClick: done }, 'Close'),
      ev.can_delete ? h('button', {
        class: 'btn danger', type: 'button',
        onClick: async () => {
          done();
          onDelete();
        },
      }, 'Delete') : null));
  backdrop.append(box);
  backdrop.addEventListener('click', (event) => {
    if (event.target === backdrop) done();
  });
  document.body.append(backdrop);
}

export async function calendarView(main: HTMLElement, spaceId: string): Promise<void> {
  const body = h('div', { class: 'calendar' });
  const now = new Date();
  let year = now.getFullYear();
  let month = now.getMonth(); // 0-based
  let events: CalendarEvent[] = [];
  let polls: CalendarPoll[] = [];
  const me = state.user?.email ?? '';

  const pollWinner = (poll: CalendarPoll): number => {
    let best = 0;
    for (const option of poll.options) best = Math.max(best, option.voters.length);
    return best;
  };

  const submitEvent = async (picked: NewEventInput): Promise<void> => {
    try {
      // Send real UTC instants: a naive wall-clock string is cast by the
      // server's session timezone, shifting events for users on other machines.
      await api.createEvent(spaceId, {
        title: picked.title,
        starts_at: picked.allDay
          ? `${picked.date}T00:00:00Z`
          : new Date(`${picked.date}T${picked.time}:00`).toISOString(),
        // A single all-day day needs no end; a timed event or a span does.
        ends_at: !picked.allDay
          ? new Date(`${picked.endDate}T${picked.endTime}:00`).toISOString()
          : picked.endDate > picked.date ? `${picked.endDate}T00:00:00Z` : undefined,
        all_day: picked.allDay,
        description: picked.description,
      });
      toast('Event added', 'success');
      await refresh();
    } catch (err) {
      toast((err as Error).message, 'error');
    }
  };

  const pollCard = (poll: CalendarPoll): HTMLElement => {
    const winner = pollWinner(poll);
    const totalVoters = new Set(poll.options.flatMap((o) => o.voters)).size;
    const myVotes = new Set(
      poll.options.filter((o) => o.voters.includes(me)).map((o) => o.id));
    const checks = new Map<string, HTMLInputElement>();

    const rows = h('div', { class: 'cal-poll-rows' });
    for (const option of poll.options) {
      const count = option.voters.length;
      const pct = totalVoters > 0 ? Math.round((count / totalVoters) * 100) : 0;
      const bar = h('div', { class: 'cal-poll-bar' },
        h('div', {
          class: `cal-poll-fill${poll.closed && count === winner && count > 0 ? ' won' : ''}`,
          style: { width: `${pct}%` },
        }));
      const check = h('input', { type: 'checkbox' }) as HTMLInputElement;
      check.checked = myVotes.has(option.id);
      check.disabled = poll.closed;
      checks.set(option.id, check);
      rows.append(h('div', { class: 'cal-poll-row' },
        poll.closed ? null : check,
        h('span', { class: 'cal-poll-date' },
          new Date(`${option.date}T00:00:00`).toLocaleDateString([], {
            weekday: 'short', month: 'short', day: 'numeric',
          })),
        h('div', { class: 'cal-poll-track' }, bar),
        h('span', { class: 'cal-poll-count' },
          String(count), count === 1 ? ' vote' : ' votes'),
        option.voters.length > 0
          ? h('span', { class: 'cal-poll-voters p-muted' }, option.voters.join(', '))
          : null));
    }

    const actions = h('div', { class: 'cal-poll-actions' });
    if (!poll.closed) {
      const save = h('button', { class: 'btn primary' }, 'Save my votes');
      save.addEventListener('click', async () => {
        const optionIds = Array.from(checks.entries())
          .filter(([, check]) => check.checked)
          .map(([id]) => id);
        try {
          await api.savePollVotes(spaceId, poll.id, optionIds);
          toast('Votes saved', 'success');
          await refresh();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
      actions.append(save);
    }
    if (poll.can_delete) {
      const closeBtn = h('button', { class: 'btn soft' }, poll.closed ? 'Reopen' : 'Close poll');
      closeBtn.addEventListener('click', async () => {
        try {
          await api.setPollClosed(spaceId, poll.id, !poll.closed);
          await refresh();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
      const del = h('button', { class: 'icon-btn danger', title: 'Delete poll' }, icon('trash'));
      del.addEventListener('click', async () => {
        const ok = await confirmDialog('Delete poll',
          `“${poll.question}” and all its votes will be deleted.`);
        if (!ok) return;
        try {
          await api.deletePoll(spaceId, poll.id);
          toast('Poll deleted', 'success');
          await refresh();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
      actions.append(closeBtn, del);
    }

    return h('div', { class: 'card cal-poll' },
      h('div', { class: 'cal-poll-head' },
        h('h3', { class: 'cal-poll-question' }, poll.question),
        h('span', { class: 'p-badge' }, poll.closed ? 'closed' : `${totalVoters} voting`),
        h('span', { class: 'p-muted cal-poll-author' }, `by ${poll.author}`)),
      rows,
      actions);
  };

  const renderGrid = () => {
    const first = new Date(year, month, 1);
    // Monday-first offset.
    const lead = (first.getDay() + 6) % 7;
    const daysInMonth = new Date(year, month + 1, 0).getDate();
    const todayKey = dayKey(new Date());

    const grid = h('div', { class: 'cal-grid' });
    for (const weekday of WEEKDAYS) {
      grid.append(h('div', { class: 'cal-weekday' }, weekday));
    }
    for (let i = 0; i < lead; i++) {
      grid.append(h('div', { class: 'cal-day other' }));
    }
    for (let day = 1; day <= daysInMonth; day++) {
      const key = dayKey(new Date(year, month, day));
      const dayEvents = eventsOnDay(events, key);
      const cell = h('div', {
        class: `cal-day${key === todayKey ? ' today' : ''}`,
        title: 'Click to add an event',
        onClick: () => {
          void (async () => {
            const picked = await newEventDialog(key);
            if (!picked) return;
            await submitEvent(picked);
          })();
        },
      },
        h('span', { class: 'cal-day-num' }, String(day)),
        ...dayEvents.map((ev) => {
          const firstDay = eventDayKey(ev, ev.starts_at) === key;
          const continuing = spansDays(ev) && !firstDay;
          const chip = h('button', {
            class: `cal-chip${ev.all_day ? ' all-day' : ''}${continuing ? ' cont' : ''}`,
            title: `${ev.title} — ${eventWhen(ev)}`,
          },
            // Continuation days of a timed span show no time: the day chip is
            // about where the event is, the details dialog carries the range.
            !ev.all_day && firstDay ? h('span', { class: 'cal-chip-time' }, eventTime(ev)) : null,
            continuing ? h('span', { class: 'cal-chip-mark' }, '›') : null,
            ev.title);
          chip.addEventListener('click', (clickEvent) => {
            clickEvent.stopPropagation();
            eventDetailsDialog(ev, async () => {
              const ok = await confirmDialog('Delete event',
                `“${ev.title}” will be deleted.`);
              if (!ok) return;
              try {
                await api.deleteEvent(spaceId, ev.id);
                toast('Event deleted', 'success');
                await refresh();
              } catch (err) {
                toast((err as Error).message, 'error');
              }
            });
          });
          return chip;
        }));
      grid.append(cell);
    }
    const trailing = (7 - ((lead + daysInMonth) % 7)) % 7;
    for (let i = 0; i < trailing; i++) {
      grid.append(h('div', { class: 'cal-day other' }));
    }
    return grid;
  };

  const render = () => {
    const prev = h('button', { class: 'btn soft', title: 'Previous month' }, '‹');
    const next = h('button', { class: 'btn soft', title: 'Next month' }, '›');
    const today = h('button', { class: 'btn ghost' }, 'Today');
    const addEvent = h('button', { class: 'btn primary' }, icon('plus'), 'New event');
    const addPoll = h('button', { class: 'btn soft' }, icon('board'), 'New date poll');
    prev.addEventListener('click', () => {
      month -= 1;
      if (month < 0) {
        month = 11;
        year -= 1;
      }
      render();
    });
    next.addEventListener('click', () => {
      month += 1;
      if (month > 11) {
        month = 0;
        year += 1;
      }
      render();
    });
    today.addEventListener('click', () => {
      const nowDate = new Date();
      year = nowDate.getFullYear();
      month = nowDate.getMonth();
      render();
    });
    addEvent.addEventListener('click', async () => {
      const picked = await newEventDialog();
      if (!picked) return;
      await submitEvent(picked);
    });
    addPoll.addEventListener('click', async () => {
      const picked = await newPollDialog();
      if (!picked) return;
      try {
        await api.createPoll(spaceId, picked.question, picked.dates);
        toast('Poll created', 'success');
        await refresh();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    });

    body.replaceChildren(
      h('div', { class: 'cal-head' },
        h('h1', { class: 'page-title' }, `${MONTHS[month]} ${year}`),
        sharedTag(spaceId),
        h('span', { class: 'spacer' }),
        prev, today, next, addPoll, addEvent),
      renderGrid(),
      h('h2', { class: 'page-title cal-polls-title' }, 'Date polls'),
      polls.length > 0
        ? h('div', { class: 'cal-polls' }, ...polls.map(pollCard))
        : h('div', { class: 'empty-state' }, icon('board'),
          h('strong', null, 'No polls yet'),
          h('span', { class: 'drop-hint' },
            'Create a date poll so everyone in the space can vote on when to meet.')));
  };

  async function refresh(): Promise<void> {
    [events, polls] = await Promise.all([api.listEvents(spaceId), api.listPolls(spaceId)]);
    render();
  }

  await refresh();
  clear(main);
  main.append(body);
}
