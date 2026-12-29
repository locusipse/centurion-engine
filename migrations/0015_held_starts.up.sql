-- Held starts: a root run that waits, before its first step, for a person's
-- answer to what its start asks for. The run holds one pending interaction and
-- one row here. Nothing but an admission lets such a run start: whoever writes,
-- the triggers below keep its status from moving on, and its question from
-- taking an answer, while it is held. They do not freeze its input or grants.
CREATE TABLE workflow_run_holds (
  run_id text primary key not null references workflow_runs (id) on delete restrict,
  interaction_id text not null unique references interactions (id) on delete restrict,
  state text not null check (state in ('held', 'admitted', 'refused', 'expired', 'cancelled'))
) without rowid;

CREATE TRIGGER workflow_run_holds_begin_held
BEFORE INSERT ON workflow_run_holds
WHEN new.state <> 'held'
BEGIN
  SELECT RAISE(ABORT, 'a held start begins held');
END;

CREATE TRIGGER workflow_run_holds_settle_once
BEFORE UPDATE ON workflow_run_holds
WHEN old.state <> 'held' OR new.run_id IS NOT old.run_id OR new.interaction_id IS NOT old.interaction_id
BEGIN
  SELECT RAISE(ABORT, 'a held start is settled once');
END;

CREATE TRIGGER workflow_run_holds_not_deleted
BEFORE DELETE ON workflow_run_holds
BEGIN
  SELECT RAISE(ABORT, 'a held start is never deleted');
END;

-- A run that is held, or whose start was not admitted, can only go on waiting,
-- be paused, or end without having run.
CREATE TRIGGER workflow_runs_held_do_not_start
BEFORE UPDATE OF status ON workflow_runs
WHEN new.status NOT IN ('waiting_user', 'paused', 'failed', 'cancelled')
  AND EXISTS (SELECT 1 FROM workflow_run_holds WHERE run_id = old.id AND state <> 'admitted')
BEGIN
  SELECT RAISE(ABORT, 'a run whose start was not admitted does not run');
END;

CREATE TRIGGER workflow_runs_cancelled_end_their_hold
AFTER UPDATE OF status ON workflow_runs
WHEN new.status = 'cancelled'
BEGIN
  UPDATE workflow_run_holds SET state = 'cancelled' WHERE run_id = new.id AND state = 'held';
END;

-- The question of a held start is answered only by settling the start, which
-- moves the hold first.
CREATE TRIGGER interactions_keep_held_starts
BEFORE UPDATE OF status ON interactions
WHEN new.status = 'answered'
  AND EXISTS (SELECT 1 FROM workflow_run_holds WHERE interaction_id = old.id AND state = 'held')
BEGIN
  SELECT RAISE(ABORT, 'a held start is not answered as an ordinary question');
END;
