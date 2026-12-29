-- Slots: the code a run was started with for a slot its bundle names, kept with
-- the run and with every run it starts. The file a host read it from is not read
-- again, and `surface` is the version of the Lua activity functions it was
-- written for, which stays served. A copy never changes and is never deleted, so
-- it must hold no password.
CREATE TABLE workflow_run_slots (
  run_id text not null references workflow_runs (id) on delete restrict,
  name text not null check (length(name) between 1 and 128),
  surface text not null check (
    length(surface) between 1 and 64
    and surface glob 'lua-5.5-activity-v[1-9]*'
  ),
  source_sha256 text not null references lua_module_sources (source_sha256) on delete restrict,
  primary key (run_id, name)
) without rowid;

CREATE TRIGGER workflow_run_slots_immutable
BEFORE UPDATE ON workflow_run_slots
BEGIN
  SELECT RAISE(ABORT, 'a run''s copy of a slot''s code is immutable');
END;

CREATE TRIGGER workflow_run_slots_not_deleted
BEFORE DELETE ON workflow_run_slots
BEGIN
  SELECT RAISE(ABORT, 'a run''s copy of a slot''s code is never deleted');
END;
