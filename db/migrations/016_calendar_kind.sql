-- Calendar spaces: events on dates and Doodle-style date polls.

CREATE TABLE IF NOT EXISTS calendar_events (
  id uuid PRIMARY KEY DEFAULT gen_random_uuid(),
  space_id uuid NOT NULL REFERENCES spaces(id) ON DELETE CASCADE,
  title text NOT NULL,
  description text NOT NULL DEFAULT '',
  starts_at timestamptz NOT NULL,
  ends_at timestamptz,
  all_day boolean NOT NULL DEFAULT false,
  author_email text NOT NULL,
  created_at timestamptz NOT NULL DEFAULT now()
);

CREATE INDEX IF NOT EXISTS calendar_events_space_idx ON calendar_events (space_id, starts_at);

CREATE TABLE IF NOT EXISTS calendar_polls (
  id uuid PRIMARY KEY DEFAULT gen_random_uuid(),
  space_id uuid NOT NULL REFERENCES spaces(id) ON DELETE CASCADE,
  question text NOT NULL,
  closed boolean NOT NULL DEFAULT false,
  author_email text NOT NULL,
  created_at timestamptz NOT NULL DEFAULT now()
);

CREATE TABLE IF NOT EXISTS calendar_poll_options (
  id uuid PRIMARY KEY DEFAULT gen_random_uuid(),
  poll_id uuid NOT NULL REFERENCES calendar_polls(id) ON DELETE CASCADE,
  date date NOT NULL
);

CREATE TABLE IF NOT EXISTS calendar_poll_votes (
  option_id uuid NOT NULL REFERENCES calendar_poll_options(id) ON DELETE CASCADE,
  voter_email text NOT NULL,
  PRIMARY KEY (option_id, voter_email)
);
