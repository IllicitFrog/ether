// Typed client for the etherd REST API. The domain modules under ./api/* are
// merged into the single `api` object the UI consumes; this barrel keeps the
// './api' import specifier and every exported symbol stable for consumers.

import { authApi } from './auth';
import { audioApi } from './audio';
import { boardApi } from './board';
import { calendarApi } from './calendar';
import { chatApi } from './chat';
import { contactsApi } from './contacts';
import { fediverseApi } from './fediverse';
import { feedsApi } from './feeds';
import { grantsApi } from './grants';
import { nodesApi } from './nodes';
import { notesApi } from './notes';
import { notificationsApi } from './notifications';
import { officeApi } from './office';
import { recipesApi } from './recipes';
import { sharesApi } from './shares';
import { spacesApi } from './spaces';
import { transferApi } from './transfer';
import { vaultApi } from './vault';

export const api = {
  ...authApi,
  ...spacesApi,
  ...nodesApi,
  ...transferApi,
  ...boardApi,
  ...notesApi,
  ...audioApi,
  ...fediverseApi,
  ...feedsApi,
  ...calendarApi,
  ...recipesApi,
  ...contactsApi,
  ...chatApi,
  ...notificationsApi,
  ...vaultApi,
  ...sharesApi,
  ...grantsApi,
  ...officeApi,
};

export * from './auth';
export * from './audio';
export * from './board';
export * from './calendar';
export * from './chat';
export * from './contacts';
export * from './core';
export * from './fediverse';
export * from './feeds';
export * from './grants';
export * from './nodes';
export * from './notes';
export * from './notifications';
export * from './office';
export * from './recipes';
export * from './shares';
export * from './spaces';
export * from './transfer';
export * from './vault';
