// Calendar spaces: events and date polls with voting.

import { asArr, asObj, req } from './core';

export interface CalendarEvent {
  id: string;
  title: string;
  description: string;
  starts_at: string;
  ends_at: string | null;
  all_day: boolean;
  author: string;
  created_at: string;
  can_delete: boolean;
}

export interface CalendarPollOption {
  id: string;
  date: string;
  voters: string[];
}

export interface CalendarPoll {
  id: string;
  question: string;
  author: string;
  created_at: string;
  closed: boolean;
  can_delete: boolean;
  options: CalendarPollOption[];
}

function calendarEvent(value: unknown): CalendarEvent {
  const o = asObj(value);
  return {
    id: String(o.id ?? ''),
    title: String(o.title ?? ''),
    description: String(o.description ?? ''),
    starts_at: String(o.starts_at ?? ''),
    ends_at: o.ends_at == null || o.ends_at === '' ? null : String(o.ends_at),
    all_day: o.all_day === true,
    author: String(o.author ?? ''),
    created_at: String(o.created_at ?? ''),
    can_delete: Boolean(o.can_delete),
  };
}

function calendarPoll(value: unknown): CalendarPoll {
  const o = asObj(value);
  return {
    id: String(o.id ?? ''),
    question: String(o.question ?? ''),
    author: String(o.author ?? ''),
    created_at: String(o.created_at ?? ''),
    closed: o.closed === true,
    can_delete: Boolean(o.can_delete),
    options: asArr(o.options).map((v) => {
      const opt = asObj(v);
      return {
        id: String(opt.id ?? ''),
        date: String(opt.date ?? ''),
        voters: asArr(opt.voters).map((x) => String(x ?? '')),
      };
    }),
  };
}

export const calendarApi = {
  async listEvents(spaceId: string): Promise<CalendarEvent[]> {
    return asArr(await req('GET', `/api/v1/spaces/${spaceId}/calendar/events`)).map(calendarEvent);
  },
  async createEvent(
    spaceId: string,
    ev: { title: string; starts_at: string; ends_at?: string; all_day?: boolean; description?: string },
  ): Promise<CalendarEvent> {
    return calendarEvent(await req('POST', `/api/v1/spaces/${spaceId}/calendar/events`, {
      title: ev.title,
      starts_at: ev.starts_at,
      ...(ev.ends_at ? { ends_at: ev.ends_at } : {}),
      ...(ev.all_day ? { all_day: true } : {}),
      ...(ev.description ? { description: ev.description } : {}),
    }));
  },
  async deleteEvent(spaceId: string, eventId: string): Promise<void> {
    await req('DELETE', `/api/v1/spaces/${spaceId}/calendar/events/${eventId}`);
  },
  async listPolls(spaceId: string): Promise<CalendarPoll[]> {
    return asArr(await req('GET', `/api/v1/spaces/${spaceId}/calendar/polls`)).map(calendarPoll);
  },
  async createPoll(spaceId: string, question: string, dates: string[]): Promise<CalendarPoll> {
    return calendarPoll(await req('POST', `/api/v1/spaces/${spaceId}/calendar/polls`, {
      question,
      dates,
    }));
  },
  async deletePoll(spaceId: string, pollId: string): Promise<void> {
    await req('DELETE', `/api/v1/spaces/${spaceId}/calendar/polls/${pollId}`);
  },
  async savePollVotes(spaceId: string, pollId: string, optionIds: string[]): Promise<void> {
    await req('POST', `/api/v1/spaces/${spaceId}/calendar/polls/${pollId}/votes`, { option_ids: optionIds });
  },
  async setPollClosed(spaceId: string, pollId: string, closed: boolean): Promise<void> {
    await req('PATCH', `/api/v1/spaces/${spaceId}/calendar/polls/${pollId}`, { closed });
  },
};
