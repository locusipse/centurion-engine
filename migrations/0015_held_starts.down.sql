-- Reverts 0015_held_starts: no start is held any more. Refused while one is,
-- since its run could then be started by an ordinary answer: answer or cancel
-- the held starts first. Settled starts leave their runs and interactions.
CREATE TEMP TABLE held_starts_left (
  held integer NOT NULL CONSTRAINT answer_or_cancel_the_held_starts_first CHECK (held = 0)
);
INSERT INTO held_starts_left SELECT count(*) FROM workflow_run_holds WHERE state = 'held';
DROP TABLE held_starts_left;

DROP TRIGGER interactions_keep_held_starts;
DROP TRIGGER workflow_runs_cancelled_end_their_hold;
DROP TRIGGER workflow_runs_held_do_not_start;
DROP TRIGGER workflow_run_holds_not_deleted;
DROP TRIGGER workflow_run_holds_settle_once;
DROP TRIGGER workflow_run_holds_begin_held;
DROP TABLE workflow_run_holds;
