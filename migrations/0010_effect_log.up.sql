-- The effect log (ADR-0032), and the run settings it and Lua activities read
-- (ADR-0031).
--
-- capability_calls holds one row per capability call, written `started`
-- before the capability is called and moved to `finished` or `failed` once,
-- after. A call answered from an earlier attempt's finished call is written
-- `memoized`, naming the row it reuses. Replay never reads this table: it is
-- not the workflow history.
--
-- A row's payloads are the capability's record form. They are absent when the
-- run captures metadata only, when recording them would pass the run's effect
-- log ceiling (`ceiling`), or once retention has dropped them (`pruned`).
-- `output_is_value` says the recorded output is the value the activity got,
-- with nothing redacted, so a retry may memoize from it (ADR-0031).
-- Nothing else about a row ever changes, and no row is deleted.
CREATE TABLE run_effect_settings (
  run_id text primary key not null references workflow_runs (id) on delete restrict,
  capture text not null check (capture in ('full', 'metadata')),
  retention_ms integer check (retention_ms is null or retention_ms > 0),
  byte_ceiling integer not null check (byte_ceiling >= 0),
  bytes_recorded integer not null default 0 check (bytes_recorded >= 0),
  unclear text not null check (unclear in ('park', 'fail')),
  park_timeout_ms integer check (park_timeout_ms is null or park_timeout_ms > 0)
) without rowid;

CREATE TRIGGER run_effect_settings_fixed
BEFORE UPDATE ON run_effect_settings
WHEN NEW.run_id <> OLD.run_id
  OR NEW.capture <> OLD.capture
  OR NEW.retention_ms IS NOT OLD.retention_ms
  OR NEW.byte_ceiling <> OLD.byte_ceiling
  OR NEW.bytes_recorded < OLD.bytes_recorded
  OR NEW.unclear <> OLD.unclear
  OR NEW.park_timeout_ms IS NOT OLD.park_timeout_ms
BEGIN
  SELECT RAISE(ABORT, 'a run''s effect settings are fixed at its start; only its recorded bytes grow');
END;

CREATE TRIGGER run_effect_settings_not_deleted
BEFORE DELETE ON run_effect_settings
BEGIN
  SELECT RAISE(ABORT, 'a run''s effect settings are never deleted');
END;

CREATE TABLE capability_calls (
  id integer primary key,
  run_id text not null references workflow_runs (id) on delete restrict,
  activity_id text not null references activities (id) on delete restrict,
  attempt_id text not null references activity_attempts (id) on delete restrict,
  position integer not null check (position >= 0),
  capability text not null check (
    length(capability) between 1 and 64
    and capability not glob '*[^a-z0-9_.]*'
  ),
  capability_version integer not null check (capability_version > 0),
  implementation text not null check (length(implementation) between 1 and 64),
  rule text not null check (rule in ('run_again', 'fresh', 'once')),
  input_digest text not null check (length(input_digest) = 64 and input_digest not glob '*[^0-9a-f]*'),
  input_json text check (input_json is null or json_valid(input_json)),
  output_json text check (output_json is null or json_valid(output_json)),
  output_is_value integer not null default 0 check (output_is_value in (0, 1)),
  capture text not null check (capture in ('full', 'metadata', 'ceiling', 'pruned')),
  state text not null check (state in ('started', 'finished', 'failed', 'memoized')),
  reuses integer references capability_calls (id) on delete restrict,
  started_at integer not null,
  finished_at integer,
  failure_json text check (failure_json is null or json_valid(failure_json)),
  check ((state = 'memoized') = (reuses is not null)),
  check ((state = 'started') = (finished_at is null)),
  check ((state = 'failed') = (failure_json is not null)),
  check (finished_at is null or finished_at >= started_at),
  check (capture = 'full' or (input_json is null and output_json is null)),
  check (output_json is null or state = 'finished'),
  check (output_is_value = 0 or state = 'finished'),
  unique (attempt_id, position)
);

CREATE INDEX capability_calls_by_run ON capability_calls (run_id, id);
CREATE INDEX capability_calls_by_activity ON capability_calls (activity_id, position);

-- A row finishes or fails once, and may then lose its payloads, to the
-- ceiling as it finishes or to retention later. Nothing else changes.
CREATE TRIGGER capability_calls_settle_once
BEFORE UPDATE ON capability_calls
WHEN NOT (
  NEW.id = OLD.id
  AND NEW.run_id = OLD.run_id
  AND NEW.activity_id = OLD.activity_id
  AND NEW.attempt_id = OLD.attempt_id
  AND NEW.position = OLD.position
  AND NEW.capability = OLD.capability
  AND NEW.capability_version = OLD.capability_version
  AND NEW.implementation = OLD.implementation
  AND NEW.rule = OLD.rule
  AND NEW.input_digest = OLD.input_digest
  AND NEW.reuses IS OLD.reuses
  AND NEW.started_at = OLD.started_at
  AND (
    (OLD.state = 'started' AND NEW.state IN ('finished', 'failed')
      AND (NEW.capture = OLD.capture OR NEW.capture = 'ceiling')
      AND (NEW.input_json IS OLD.input_json OR NEW.input_json IS NULL))
    OR (OLD.state <> 'started' AND NEW.state = OLD.state AND NEW.capture = 'pruned'
      AND NEW.input_json IS NULL AND NEW.output_json IS NULL AND NEW.output_is_value = OLD.output_is_value
      AND NEW.finished_at IS OLD.finished_at AND NEW.failure_json IS OLD.failure_json)
  )
)
BEGIN
  SELECT RAISE(ABORT, 'a capability call settles once, and afterwards only loses its payloads');
END;

CREATE TRIGGER capability_calls_not_deleted
BEFORE DELETE ON capability_calls
BEGIN
  SELECT RAISE(ABORT, 'capability calls are never deleted');
END;
