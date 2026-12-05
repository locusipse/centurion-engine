-- ADR-0015: owned child workflow groups, and detached starts.
--
-- A parent waiting on a group is `waiting_children`. The group's items live in `workflow_child_items`, one row per
-- child; `workflow_child_groups` holds what the scheduler needs to run the group. A child's terminal transition
-- settles its item in the same transaction (the trigger below); a scheduler pass resolves the group once its
-- condition holds. A detached run records the run and command that started it.
-- Rebuilt, because SQLite can't change a check constraint in place. Foreign keys into these tables are
-- checked once the file has run (the migration runner's `foreign_key_check`), and `legacy_alter_table` keeps
-- the rename from re-checking triggers that name `workflow_runs` while it is briefly missing.
PRAGMA defer_foreign_keys = ON;
PRAGMA legacy_alter_table = ON;

CREATE TABLE workflow_runs_rebuilt (
  id text primary key not null check (
    length(id) = 36
    and id = lower(id)
    and substr(id, 9, 1) = '-'
    and substr(id, 14, 1) = '-'
    and substr(id, 15, 1) = '7'
    and substr(id, 19, 1) = '-'
    and substr(id, 20, 1) glob '[89ab]'
    and substr(id, 24, 1) = '-'
    and length(replace(id, '-', '')) = 32
    and replace(id, '-', '') not glob '*[^0-9a-f]*'
  ),
  definition_id text not null references workflow_definitions (id) on delete restrict,
  parent_run_id text references workflow_runs (id) on delete restrict,
  root_run_id text not null references workflow_runs (id) on delete restrict,
  continued_from_run_id text references workflow_runs (id) on delete restrict,
  history_generation integer not null default 0 check (history_generation >= 0),
  parent_command_key text,
  status text not null check (status in (
    'pending',
    'runnable',
    'running',
    'waiting_activity',
    'waiting_children',
    'waiting_retry',
    'waiting_user',
    'paused',
    'suspended',
    'completed',
    'failed',
    'cancelled',
    'nondeterministic'
  )),
  input_json text not null check (json_valid(input_json)),
  result_json text check (result_json is null or json_valid(result_json)),
  error_json text check (error_json is null or json_valid(error_json)),
  policy_snapshot_json text not null check (json_valid(policy_snapshot_json)),
  budget_snapshot_json text not null check (json_valid(budget_snapshot_json)),
  auto_resume integer not null check (auto_resume in (0, 1)),
  replay_count integer not null default 0 check (replay_count >= 0),
  resume_count integer not null default 0 check (resume_count >= 0),
  last_event_sequence integer not null default 0 check (last_event_sequence >= 0),
  started_at integer,
  suspended_at integer,
  completed_at integer,
  created_at integer not null,
  updated_at integer not null, control_intent text
check (control_intent is null or control_intent in ('pause', 'cancel')), control_generation integer not null default 0
check (control_generation >= 0), control_origin_run_id text
references workflow_runs (id) on delete restrict, control_requested_at integer, cancellation_generation integer not null default 0
check ((
  cancellation_generation >= 0
  and (
    (
      control_intent is null
      and control_origin_run_id is null
      and control_requested_at is null
      and status <> 'paused'
      and status <> 'cancelled'
    )
    or (
      control_intent = 'pause'
      and control_origin_run_id is not null
      and control_requested_at is not null
      and status <> 'cancelled'
    )
    or (
      control_intent = 'cancel'
      and control_origin_run_id is not null
      and control_requested_at is not null
      and status = 'cancelled'
    )
  )
  and (status <> 'paused' or control_intent = 'pause')
  and (status <> 'cancelled' or control_intent = 'cancel')
  and (
    status not in ('completed', 'failed', 'nondeterministic')
    or control_intent is null
  )
) is true),
  evaluation_owner text,
  evaluation_lease_expires_at integer,
  started_by_run_id text references workflow_runs (id) on delete restrict,
  started_by_command_key text check (
    started_by_command_key is null or length(cast(started_by_command_key as blob)) between 1 and 256
  ),
  check (parent_run_id is null or parent_run_id <> id),
  check (continued_from_run_id is null or continued_from_run_id <> id),
  check ((started_by_run_id is null) = (started_by_command_key is null)),
  check (started_by_run_id is null or parent_run_id is null)
);;

INSERT INTO workflow_runs_rebuilt (id, definition_id, parent_run_id, root_run_id, continued_from_run_id, history_generation, parent_command_key, status, input_json, result_json, error_json, policy_snapshot_json, budget_snapshot_json, auto_resume, replay_count, resume_count, last_event_sequence, started_at, suspended_at, completed_at, created_at, updated_at, control_intent, control_generation, control_origin_run_id, control_requested_at, cancellation_generation, evaluation_owner, evaluation_lease_expires_at)
SELECT id, definition_id, parent_run_id, root_run_id, continued_from_run_id, history_generation, parent_command_key, status, input_json, result_json, error_json, policy_snapshot_json, budget_snapshot_json, auto_resume, replay_count, resume_count, last_event_sequence, started_at, suspended_at, completed_at, created_at, updated_at, control_intent, control_generation, control_origin_run_id, control_requested_at, cancellation_generation, evaluation_owner, evaluation_lease_expires_at FROM workflow_runs;

DROP TABLE workflow_runs;
ALTER TABLE workflow_runs_rebuilt RENAME TO workflow_runs;

CREATE INDEX workflow_runs_status_updated_at_idx
on workflow_runs (status, updated_at);

CREATE INDEX workflow_runs_root_created_at_idx
on workflow_runs (root_run_id, created_at);

CREATE INDEX workflow_runs_parent_created_at_idx
on workflow_runs (parent_run_id, created_at);

CREATE INDEX workflow_runs_control_recovery_idx
on workflow_runs (control_intent, root_run_id, parent_run_id, id)
where control_intent is not null;

CREATE INDEX workflow_runs_owned_tree_idx
on workflow_runs (root_run_id, parent_run_id, id);

CREATE TRIGGER workflow_runs_clear_evaluation_lease
after update of status on workflow_runs
for each row
when old.status = 'running' and new.status <> 'running'
begin
  update workflow_runs
  set evaluation_owner = null, evaluation_lease_expires_at = null
  where id = new.id;
end;

CREATE INDEX workflow_runs_evaluation_lease_idx
on workflow_runs (evaluation_lease_expires_at)
where status = 'running';

CREATE TABLE run_control_outcomes_rebuilt (
  engine_request_id integer primary key references engine_requests (id) on delete restrict,
  run_id text not null references workflow_runs (id) on delete restrict,
  operation text not null check (operation in ('pause', 'resume', 'cancel')),
  definition_id text not null,
  parent_run_id text,
  root_run_id text not null,
  continued_from_run_id text,
  history_generation integer not null check (history_generation >= 0),
  parent_command_key text,
  run_status text not null check (run_status in (
    'pending', 'runnable', 'running', 'waiting_activity', 'waiting_children', 'waiting_retry',
    'waiting_user', 'paused', 'suspended', 'completed', 'failed', 'cancelled',
    'nondeterministic'
  )),
  input_json text not null,
  result_json text,
  error_json text,
  policy_snapshot_json text not null,
  budget_snapshot_json text not null,
  auto_resume integer not null check (auto_resume in (0, 1)),
  control_intent text check (control_intent is null or control_intent in ('pause', 'cancel')),
  control_generation integer not null check (control_generation >= 0),
  control_origin_run_id text references workflow_runs (id) on delete restrict,
  control_requested_at integer,
  cancellation_generation integer not null check (cancellation_generation >= 0),
  replay_count integer not null check (replay_count >= 0),
  resume_count integer not null check (resume_count >= 0),
  event_sequence integer not null check (event_sequence >= 0),
  started_at integer,
  suspended_at integer,
  completed_at integer,
  created_at integer not null,
  updated_at integer not null,
  achieved_state integer not null check (achieved_state in (0, 1)),
  quiesced integer not null check (quiesced in (0, 1)),
  check (
    (control_intent is null and control_origin_run_id is null and control_requested_at is null)
    or (
      control_intent is not null
      and control_origin_run_id is not null
      and control_requested_at is not null
    )
  )
);;

INSERT INTO run_control_outcomes_rebuilt (engine_request_id, run_id, operation, definition_id, parent_run_id, root_run_id, continued_from_run_id, history_generation, parent_command_key, run_status, input_json, result_json, error_json, policy_snapshot_json, budget_snapshot_json, auto_resume, control_intent, control_generation, control_origin_run_id, control_requested_at, cancellation_generation, replay_count, resume_count, event_sequence, started_at, suspended_at, completed_at, created_at, updated_at, achieved_state, quiesced)
SELECT engine_request_id, run_id, operation, definition_id, parent_run_id, root_run_id, continued_from_run_id, history_generation, parent_command_key, run_status, input_json, result_json, error_json, policy_snapshot_json, budget_snapshot_json, auto_resume, control_intent, control_generation, control_origin_run_id, control_requested_at, cancellation_generation, replay_count, resume_count, event_sequence, started_at, suspended_at, completed_at, created_at, updated_at, achieved_state, quiesced FROM run_control_outcomes;

DROP TABLE run_control_outcomes;
ALTER TABLE run_control_outcomes_rebuilt RENAME TO run_control_outcomes;

CREATE INDEX run_control_outcomes_run_idx
on run_control_outcomes (run_id, engine_request_id);

PRAGMA legacy_alter_table = OFF;

CREATE UNIQUE INDEX workflow_runs_started_by_idx
on workflow_runs (started_by_run_id, started_by_command_key)
where started_by_run_id is not null;

CREATE TABLE workflow_child_groups (
  parent_run_id text not null references workflow_runs (id) on delete restrict,
  command_key text not null check (length(cast(command_key as blob)) between 1 and 256),
  on_failure text not null check (on_failure in ('collect_all', 'fail_fast')),
  concurrency integer not null check (concurrency between 1 and 256),
  item_count integer not null check (item_count between 1 and 10000),
  group_digest text not null check (length(group_digest) = 64 and group_digest not glob '*[^0-9a-f]*'),
  status text not null check (status in ('open', 'resolved')),
  settled_through integer check (settled_through is null or settled_through >= 0),
  triggered_by text,
  created_at integer not null,
  resolved_at integer,
  primary key (parent_run_id, command_key),
  check ((status = 'open') = (settled_through is null and resolved_at is null))
);

CREATE INDEX workflow_child_groups_open_idx
on workflow_child_groups (status, created_at)
where status = 'open';

CREATE TABLE workflow_child_items (
  parent_run_id text not null,
  command_key text not null,
  item_key text not null check (length(cast(item_key as blob)) between 1 and 128),
  ordinal integer not null check (ordinal >= 0),
  workflow_ref text not null check (length(cast(workflow_ref as blob)) between 1 and 256),
  definition_id text references workflow_definitions (id) on delete restrict,
  input_json text not null check (json_valid(input_json)),
  input_sha256 text not null check (length(input_sha256) = 64),
  child_run_id text unique references workflow_runs (id) on delete restrict,
  status text not null check (status in ('waiting', 'started', 'settled', 'skipped')),
  settle_ordinal integer check (settle_ordinal is null or settle_ordinal > 0),
  terminal_status text check (
    terminal_status is null
    or terminal_status in ('completed', 'failed', 'cancelled', 'nondeterministic', 'refused')
  ),
  refusal_json text check (refusal_json is null or json_valid(refusal_json)),
  primary key (parent_run_id, command_key, item_key),
  unique (parent_run_id, command_key, ordinal),
  unique (parent_run_id, command_key, settle_ordinal),
  foreign key (parent_run_id, command_key) references workflow_child_groups (parent_run_id, command_key)
    on delete restrict,
  check (
    (status = 'waiting' and child_run_id is null and settle_ordinal is null and terminal_status is null)
    or (status = 'started' and child_run_id is not null and settle_ordinal is null and terminal_status is null)
    or (status = 'settled' and settle_ordinal is not null and terminal_status is not null
        and (child_run_id is not null) = (terminal_status <> 'refused'))
    or (status = 'skipped' and settle_ordinal is null and terminal_status is null)
  ),
  check ((terminal_status = 'refused') = (refusal_json is not null)),
  check (definition_id is not null or terminal_status = 'refused')
);

CREATE INDEX workflow_child_items_status_idx
on workflow_child_items (parent_run_id, command_key, status, ordinal);

-- A child's terminal transition settles its item, with the group's next settlement ordinal, in the same
-- transaction, whichever path wrote it: an evaluation, a cancel, a recovery.
CREATE TRIGGER workflow_child_items_settle
after update of status on workflow_runs
for each row
when new.status in ('completed', 'failed', 'cancelled', 'nondeterministic')
  and old.status not in ('completed', 'failed', 'cancelled', 'nondeterministic')
  and new.parent_run_id is not null
begin
  update workflow_child_items
  set status = 'settled',
      terminal_status = new.status,
      settle_ordinal = (
        select coalesce(max(sibling.settle_ordinal), 0) + 1
        from workflow_child_items as sibling
        where sibling.parent_run_id = workflow_child_items.parent_run_id
          and sibling.command_key = workflow_child_items.command_key
      )
  where child_run_id = new.id and status = 'started';
end;

-- A parent that ends (cancelled, or failed while closing) starts no more children: its waiting items are skipped.
CREATE TRIGGER workflow_child_items_skip_on_parent_end
after update of status on workflow_runs
for each row
when new.status in ('completed', 'failed', 'cancelled', 'nondeterministic')
  and old.status not in ('completed', 'failed', 'cancelled', 'nondeterministic')
begin
  update workflow_child_items
  set status = 'skipped'
  where parent_run_id = new.id and status = 'waiting';
end;

ALTER TABLE run_resource_budgets ADD COLUMN child_ceiling integer
check (child_ceiling is null or child_ceiling between 1 and 65536);
ALTER TABLE run_resource_budgets ADD COLUMN children_started integer not null default 0
check (children_started >= 0);
UPDATE run_resource_budgets SET child_ceiling = 64 WHERE legacy_unbounded = 0;
