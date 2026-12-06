-- Lua activities (ADR-0031): the source each one runs, pinned at its first
-- attempt, and the deadline of a park nobody reconciles.
--
-- A Lua activity's retries memoize capability calls by their position, so
-- every attempt must run the same code. The first attempt pins the activity's
-- source and the modules it may require, stored once per SHA-256 beside the
-- workflow modules of ADR-0029; a retry runs the pinned code even if the host
-- has registered another since. A pin never changes and is never deleted.
CREATE TABLE activity_lua_sources (
  activity_id text primary key not null references activities (id) on delete restrict,
  surface text not null check (
    length(surface) between 1 and 64
    and surface glob 'lua-5.5-activity-v[1-9]*'
  ),
  source_sha256 text not null references lua_module_sources (source_sha256) on delete restrict,
  pinned_at integer not null
) without rowid;

CREATE TABLE activity_lua_modules (
  activity_id text not null references activity_lua_sources (activity_id) on delete restrict,
  name text not null check (
    length(name) between 1 and 128
    and name not glob '*[^a-z0-9_.]*'
  ),
  source_sha256 text not null references lua_module_sources (source_sha256) on delete restrict,
  primary key (activity_id, name)
) without rowid;

CREATE TRIGGER activity_lua_sources_immutable
BEFORE UPDATE ON activity_lua_sources
BEGIN
  SELECT RAISE(ABORT, 'a Lua activity''s pinned source is immutable');
END;

CREATE TRIGGER activity_lua_sources_not_deleted
BEFORE DELETE ON activity_lua_sources
BEGIN
  SELECT RAISE(ABORT, 'a Lua activity''s pinned source is never deleted');
END;

CREATE TRIGGER activity_lua_modules_immutable
BEFORE UPDATE ON activity_lua_modules
BEGIN
  SELECT RAISE(ABORT, 'a Lua activity''s pinned modules are immutable');
END;

CREATE TRIGGER activity_lua_modules_not_deleted
BEFORE DELETE ON activity_lua_modules
BEGIN
  SELECT RAISE(ABORT, 'a Lua activity''s pinned modules are never deleted');
END;

-- An activity parked because a once call's outcome is unclear fails with
-- `effect_outcome_unknown` at this time unless its run's owner reconciles it
-- first. The run's park timeout sets it; a run without one waits for ever.
CREATE TABLE activity_park_deadlines (
  activity_id text not null references activities (id) on delete restrict,
  attempt_id text not null references activity_attempts (id) on delete restrict,
  expires_at integer not null,
  primary key (activity_id, attempt_id)
) without rowid;

CREATE INDEX activity_park_deadlines_by_time ON activity_park_deadlines (expires_at);

CREATE TRIGGER activity_park_deadlines_immutable
BEFORE UPDATE ON activity_park_deadlines
BEGIN
  SELECT RAISE(ABORT, 'a park deadline is immutable');
END;

CREATE TRIGGER activity_park_deadlines_not_deleted
BEFORE DELETE ON activity_park_deadlines
BEGIN
  SELECT RAISE(ABORT, 'a park deadline is never deleted');
END;
