-- centurion-engine schema 0001: the engine's core tables in their final shape.
--
-- Consolidated from Centurion's core migrations (0001 to 0003, 0009, 0010 and
-- 0023 to 0028 at b98cb4aa), with the couplings to Centurion tables removed:
-- engine_requests replaces rpc_requests (ADR-0002), run_owners replaces the
-- console joins and the bundle/console mutual-exclusion triggers (ADR-0003),
-- and interactions.session_id becomes the opaque requester_ref (ADR-0003).
-- Recorded in _engine_migrations (ADR-0005).

CREATE TABLE workflow_definitions (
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
  name text not null check (length(name) > 0),
  version integer not null check (version > 0),
  source text not null check (length(source) > 0),
  source_sha256 text not null check (
    length(source_sha256) = 64
    and source_sha256 = lower(source_sha256)
    and lower(source_sha256) not glob '*[^0-9a-f]*'
  ),
  lua_version text not null check (length(lua_version) > 0),
  engine_version text not null check (length(engine_version) > 0),
  capabilities_json text not null default '{}' check (json_valid(capabilities_json)),
  default_policy_json text not null default '{}' check (json_valid(default_policy_json)),
  origin text not null check (origin in ('builtin', 'file', 'generated', 'imported')),
  created_by_session_id text,
  created_at integer not null,
  unique (name, version)
);

CREATE TABLE workflow_runs (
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
  check (parent_run_id is null or parent_run_id <> id),
  check (continued_from_run_id is null or continued_from_run_id <> id)
);

CREATE TABLE workflow_events (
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
  run_id text not null references workflow_runs (id) on delete restrict,
  sequence integer not null check (sequence > 0),
  event_type text not null check (length(event_type) > 0),
  command_key text,
  activity_id text,
  causation_event_id text references workflow_events (id) on delete restrict,
  correlation_id text not null check (
    length(correlation_id) = 36
    and correlation_id = lower(correlation_id)
    and substr(correlation_id, 9, 1) = '-'
    and substr(correlation_id, 14, 1) = '-'
    and substr(correlation_id, 15, 1) = '7'
    and substr(correlation_id, 19, 1) = '-'
    and substr(correlation_id, 20, 1) glob '[89ab]'
    and substr(correlation_id, 24, 1) = '-'
    and length(replace(correlation_id, '-', '')) = 32
    and replace(correlation_id, '-', '') not glob '*[^0-9a-f]*'
  ),
  payload_json text not null check (json_valid(payload_json)),
  created_at integer not null, interaction_id text
references interactions (id) on delete restrict,
  unique (run_id, sequence)
);

CREATE TABLE activities (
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
  run_id text not null references workflow_runs (id) on delete restrict,
  command_key text not null check (length(command_key) > 0),
  activity_type text not null check (length(activity_type) > 0),
  effect_class text not null check (effect_class in (
    'pure', 'idempotent', 'reconcilable', 'at_most_once', 'unsafe'
  )),
  idempotency_key text,
  reconciliation_policy_json text not null check (json_valid(reconciliation_policy_json)),
  late_result_policy_json text not null check (json_valid(late_result_policy_json)),
  status text not null check (status in (
    'pending',
    'running',
    'waiting_retry',
    'waiting_user',
    'completed',
    'failed',
    'cancelled',
    'abandoned',
    'reconciliation_required'
  )),
  input_json text not null check (json_valid(input_json)),
  input_sha256 text not null check (
    length(input_sha256) = 64
    and input_sha256 = lower(input_sha256)
    and input_sha256 not glob '*[^0-9a-f]*'
  ),
  result_json text check (result_json is null or json_valid(result_json)),
  error_json text check (error_json is null or json_valid(error_json)),
  retry_policy_json text not null check (json_valid(retry_policy_json)),
  timeout_at integer,
  next_attempt_at integer,
  lease_owner text,
  lease_expires_at integer,
  heartbeat_at integer,
  lease_generation integer not null default 0 check (lease_generation >= 0),
  attempt_count integer not null default 0 check (attempt_count >= 0),
  created_at integer not null,
  started_at integer,
  completed_at integer, cancellation_generation integer not null default 0
check (cancellation_generation >= 0), contract_id text references activity_contracts (id) on delete restrict,
  unique (run_id, command_key),
  check (
    status = 'running'
    or (lease_owner is null and lease_expires_at is null and heartbeat_at is null)
  ),
  check (
    status <> 'completed'
    or (result_json is not null and completed_at is not null)
  )
);

CREATE TABLE activity_attempts (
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
  activity_id text not null references activities (id) on delete restrict,
  ordinal integer not null check (ordinal > 0),
  worker_id text not null check (length(worker_id) > 0),
  lease_generation integer not null check (lease_generation > 0),
  dispatch_state text not null check (dispatch_state in (
    'not_dispatched', 'dispatched', 'acknowledged', 'ambiguous'
  )),
  status text not null check (status in (
    'running', 'completed', 'failed', 'cancelled', 'abandoned'
  )),
  error_class text,
  error_message text,
  retry_after_at integer,
  started_at integer not null,
  heartbeat_at integer,
  completed_at integer,
  unique (activity_id, ordinal),
  unique (activity_id, lease_generation),
  check (
    status = 'running'
    or completed_at is not null
  )
);

CREATE TABLE durable_timers (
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
  activity_id text not null references activities (id) on delete restrict,
  timer_type text not null check (timer_type in ('activity_retry')),
  fire_at integer not null,
  status text not null check (status in ('pending', 'fired', 'cancelled')),
  created_at integer not null,
  fired_at integer,
  check (status <> 'fired' or fired_at is not null)
);

CREATE TABLE run_control_outcomes (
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
    'pending', 'runnable', 'running', 'waiting_activity', 'waiting_retry',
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
);

CREATE TABLE interactions (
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
  run_id text not null references workflow_runs (id) on delete restrict,
  command_key text not null check (length(cast(command_key as blob)) between 1 and 256),
  activity_id text references activities (id) on delete restrict,
  requester_ref text check (requester_ref is null or length(cast(requester_ref as blob)) between 1 and 256),
  interaction_version integer not null check (interaction_version = 1),
  interaction_type text not null check (interaction_type in ('question', 'approval', 'choice')),
  status text not null check (status in ('pending', 'answered', 'expired', 'cancelled')),
  prompt text not null check (length(cast(prompt as blob)) between 1 and 16384),
  options_json text check (
    options_json is null
    or (
      json_valid(options_json)
      and json_type(options_json) = 'array'
      and length(cast(options_json as blob)) <= 65536
    )
  ),
  spec_json text not null check (
    json_valid(spec_json)
    and json_type(spec_json) = 'object'
    and length(cast(spec_json as blob)) between 1 and 65536
  ),
  spec_sha256 text not null check (
    length(spec_sha256) = 64
    and spec_sha256 = lower(spec_sha256)
    and spec_sha256 not glob '*[^0-9a-f]*'
  ),
  response_json text check (
    response_json is null
    or (
      json_valid(response_json)
      and json_type(response_json) = 'text'
      and length(cast(response_json as blob)) between 1 and 16384
    )
  ),
  response_sha256 text check (
    response_sha256 is null
    or (
      length(response_sha256) = 64
      and response_sha256 = lower(response_sha256)
      and response_sha256 not glob '*[^0-9a-f]*'
    )
  ),
  requested_event_sequence integer not null check (requested_event_sequence > 0),
  terminal_event_sequence integer check (terminal_event_sequence is null or terminal_event_sequence > 0),
  requested_at integer not null,
  resolved_at integer,
  expires_at integer,
  unique (run_id, command_key),
  unique (run_id, requested_event_sequence),
  unique (run_id, terminal_event_sequence),
  check (
    (interaction_type in ('question', 'approval') and options_json is null)
    or (interaction_type = 'choice' and options_json is not null)
  ),
  check (
    (
      status = 'pending'
      and response_json is null
      and response_sha256 is null
      and terminal_event_sequence is null
      and resolved_at is null
    )
    or (
      status = 'answered'
      and response_json is not null
      and response_sha256 is not null
      and terminal_event_sequence is not null
      and resolved_at is not null
    )
    or (
      status in ('expired', 'cancelled')
      and response_json is null
      and response_sha256 is null
      and terminal_event_sequence is not null
      and resolved_at is not null
    )
  )
);

CREATE TABLE run_resource_budgets (
  run_id text primary key not null references workflow_runs (id) on delete restrict,
  policy_fingerprint text not null check (length(policy_fingerprint) > 0),
  legacy_unbounded integer not null check (legacy_unbounded in (0, 1)),
  input_bytes_ceiling integer check (input_bytes_ceiling is null or input_bytes_ceiling >= 0),
  result_bytes_ceiling integer check (result_bytes_ceiling is null or result_bytes_ceiling >= 0),
  evidence_bytes_ceiling integer check (evidence_bytes_ceiling is null or evidence_bytes_ceiling >= 0),
  activity_concurrency_ceiling integer check (activity_concurrency_ceiling is null or activity_concurrency_ceiling > 0),
  attempt_ceiling integer check (attempt_ceiling is null or attempt_ceiling > 0),
  run_deadline_at integer check (run_deadline_at is null or run_deadline_at > 0),
  input_bytes_used integer not null default 0 check (input_bytes_used >= 0),
  result_bytes_used integer not null default 0 check (result_bytes_used >= 0),
  evidence_bytes_used integer not null default 0 check (evidence_bytes_used >= 0),
  settled_attempts integer not null default 0 check (settled_attempts >= 0),
  check (
    (
      legacy_unbounded = 1 and input_bytes_ceiling is null and result_bytes_ceiling is null
      and evidence_bytes_ceiling is null and activity_concurrency_ceiling is null and attempt_ceiling is null
      and run_deadline_at is null
    )
    or legacy_unbounded = 0
  )
);

CREATE TABLE activity_attempt_resource_reservations (
  attempt_id text primary key not null references activity_attempts (id) on delete restrict,
  run_id text not null references workflow_runs (id) on delete restrict,
  input_bytes_reserved integer not null check (input_bytes_reserved >= 0),
  result_bytes_reserved integer not null check (result_bytes_reserved >= 0),
  evidence_bytes_reserved integer not null check (evidence_bytes_reserved >= 0),
  status text not null check (status in ('reserved', 'settled', 'uncertain')),
  input_bytes_used integer check (input_bytes_used is null or input_bytes_used >= 0),
  result_bytes_used integer check (result_bytes_used is null or result_bytes_used >= 0),
  evidence_bytes_used integer check (evidence_bytes_used is null or evidence_bytes_used >= 0),
  completion_evidence_json text check (completion_evidence_json is null or json_valid(completion_evidence_json)),
  settled_at integer,
  check (
    (
      status = 'settled' and input_bytes_used is not null and result_bytes_used is not null
      and evidence_bytes_used is not null and completion_evidence_json is not null and settled_at is not null
    )
    or (
      status in ('reserved', 'uncertain') and input_bytes_used is null and result_bytes_used is null
      and evidence_bytes_used is null and completion_evidence_json is null and settled_at is null
    )
  )
);

CREATE TABLE activity_contracts (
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
  contract_namespace text not null check (length(contract_namespace) > 0),
  contract_name text not null check (length(contract_name) > 0),
  contract_version integer not null check (contract_version > 0),
  qualified_name text not null check (
    qualified_name = contract_namespace || '.' || contract_name || '@' || contract_version
  ),
  input_schema_digest text not null check (
    length(input_schema_digest) = 64
    and input_schema_digest = lower(input_schema_digest)
    and input_schema_digest not glob '*[^0-9a-f]*'
  ),
  result_schema_digest text not null check (
    length(result_schema_digest) = 64
    and result_schema_digest = lower(result_schema_digest)
    and result_schema_digest not glob '*[^0-9a-f]*'
  ),
  result_nullable integer not null check (result_nullable in (0, 1)),
  effect_class text not null check (effect_class in (
    'pure', 'idempotent', 'reconcilable', 'at_most_once', 'unsafe'
  )),
  required_capabilities_json text not null check (
    json_valid(required_capabilities_json)
    and json_type(required_capabilities_json) = 'array'
  ),
  max_concurrent_attempts integer not null check (max_concurrent_attempts > 0),
  recorded_at integer not null,
  -- The whole frozen tuple is the identity: two contracts that differ in any
  -- field are two rows, so a redefined implementation never overwrites the
  -- contract an older activity already resolved.
  unique (
    qualified_name, input_schema_digest, result_schema_digest, result_nullable,
    effect_class, required_capabilities_json, max_concurrent_attempts
  )
);

CREATE TABLE activity_effect_records (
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
  activity_id text not null references activities (id) on delete restrict,
  attempt_id text not null references activity_attempts (id) on delete restrict,
  -- Caller-chosen and attempt-scoped: a later attempt reusing the same logical
  -- key gets its own row, so a retry can never inherit an earlier attempt's
  -- intent and skip the commit that makes absence provable.
  operation_key text not null check (length(operation_key) between 1 and 512),
  record_kind text not null check (record_kind in (
    'intent', 'checkpoint', 'evidence'
  )),
  content_json text not null check (json_valid(content_json)),
  content_sha256 text not null check (
    length(content_sha256) = 64
    and content_sha256 = lower(content_sha256)
    and content_sha256 not glob '*[^0-9a-f]*'
  ),
  cancellation_generation integer not null check (cancellation_generation >= 0),
  lease_generation integer not null check (lease_generation >= 0),
  -- An obsolete generation may document a prior effect but may never admit a
  -- new one, so only evidence is ever recorded as documentary.
  disposition text not null check (
    disposition in ('admitted', 'documentary')
    and (disposition = 'admitted' or record_kind = 'evidence')
  ),
  -- Terminality is a durable, constrained column rather than a convention
  -- buried in the content, so recovery can prove an outcome without parsing
  -- caller-defined JSON.
  terminal integer not null check (
    terminal in (0, 1)
    and (terminal = 0 or record_kind = 'evidence')
  ),
  -- Process identity is typed and complete or wholly absent. A pid alone is
  -- never ownership: the start token separates a reused pid from the original
  -- process, the group establishes process-tree ownership, and operation_key
  -- above names the operation the process was started for.
  process_pid integer check (process_pid is null or process_pid > 0),
  process_start_token text check (
    process_start_token is null
    or length(process_start_token) between 1 and 256
  ),
  process_group text check (
    process_group is null
    or length(process_group) between 1 and 256
  ),
  staged_object_key text check (
    staged_object_key is null
    or length(staged_object_key) between 1 and 512
  ),
  published_at integer not null,
  unique (attempt_id, operation_key),
  -- A table constraint, because it spans columns: process identity is either
  -- wholly recorded on a checkpoint or wholly absent, so a partial identity can
  -- never be mistaken for a complete one.
  check (
    (
      process_pid is null
      and process_start_token is null
      and process_group is null
    )
    or (
      process_pid is not null
      and process_start_token is not null
      and process_group is not null
      and record_kind = 'checkpoint'
    )
  )
);

CREATE TABLE workflow_bundles (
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
  bundle_name text not null check (length(bundle_name) > 0),
  bundle_version integer not null check (bundle_version > 0),
  qualified_name text not null check (
    qualified_name = bundle_name || '@' || bundle_version
  ),
  definition_id text not null references workflow_definitions (id) on delete restrict,
  -- The bounded declared input contract, not a general schema language: a
  -- canonical object naming required top-level fields, their JSON types, and
  -- whether further top-level fields are admitted.
  input_contract_json text not null check (
    json_valid(input_contract_json)
    and json_type(input_contract_json) = 'object'
  ),
  input_contract_sha256 text not null check (
    length(input_contract_sha256) = 64
    and input_contract_sha256 = lower(input_contract_sha256)
    and input_contract_sha256 not glob '*[^0-9a-f]*'
  ),
  -- Canonical sorted JSON array of exactly the principals allowed to start this
  -- bundle. An empty array authorizes nobody; there is no wildcard, so a bundle
  -- installed without principals is inert rather than open.
  authorized_principals_json text not null check (
    json_valid(authorized_principals_json)
    and json_type(authorized_principals_json) = 'array'
  ),
  installed_at integer not null,
  -- A caller selects a bundle by name and version, so that pair must resolve to
  -- exactly one row. Reinstalling an identical bundle is idempotent in the
  -- repository; reinstalling a changed one is a refused redefinition, never a
  -- second row that would make selection ambiguous.
  unique (bundle_name, bundle_version),
  unique (qualified_name)
);

CREATE TABLE bundle_run_admissions (
  run_id text primary key not null references workflow_runs (id) on delete restrict,
  bundle_id text not null references workflow_bundles (id) on delete restrict,
  principal text not null check (length(principal) > 0),
  engine_request_id integer not null references engine_requests (id) on delete restrict,
  admitted_at integer not null
);

CREATE TABLE workflow_bundle_lifecycle (
  bundle_id text primary key not null references workflow_bundles (id) on delete restrict,
  -- Denormalized from the immutable row so the single-published-version index can
  -- be a partial unique index on a real column rather than a correlated lookup.
  -- A trigger below keeps both columns equal to the row they name.
  bundle_name text not null check (length(bundle_name) > 0),
  bundle_version integer not null check (bundle_version > 0),
  -- installed: startable by name and version, but not the name's selection.
  -- published: the version a start selects when it names no version.
  -- retired: admits no new run under any selector, and stays readable forever.
  admission_state text not null check (
    admission_state in ('installed', 'published', 'retired')
  ),
  updated_at integer not null
);

CREATE TABLE engine_requests (
  -- One row per admitted engine operation that carried an idempotency key
  -- (ADR-0002). A retried request with the same scope and key replays the
  -- recorded outcome; a different operation or digest is a conflict.
  id integer primary key,
  scope text not null check (length(cast(scope as blob)) between 1 and 512),
  request_key text not null check (length(cast(request_key as blob)) between 1 and 256),
  operation text not null check (
    operation in ('run.start', 'bundle.start', 'run.control', 'interaction.answer')
  ),
  operation_digest text not null check (
    length(operation_digest) = 64
    and operation_digest = lower(operation_digest)
    and operation_digest not glob '*[^0-9a-f]*'
  ),
  status text not null check (status in ('running', 'completed', 'failed')),
  outcome_ref text,
  -- What a completed operation achieved, when the operation distinguishes
  -- outcomes a replay must reproduce (interaction.answer: 'answered' or
  -- 'achieved', an identical answer already committed).
  outcome_kind text check (outcome_kind is null or length(cast(outcome_kind as blob)) between 1 and 64),
  error_code text,
  error_message text,
  created_at integer not null,
  completed_at integer,
  unique (scope, request_key),
  check (
    (
      status = 'running' and completed_at is null and outcome_ref is null and outcome_kind is null
      and error_code is null and error_message is null
    )
    or (
      status = 'completed' and completed_at is not null and outcome_ref is not null
      and error_code is null and error_message is null
    )
    or (
      status = 'failed' and completed_at is not null and outcome_ref is null and outcome_kind is null
      and error_code is not null and error_message is not null
    )
  )
);

CREATE TABLE run_owners (
  -- Who may control a run and answer its interactions (ADR-0003). A row with a
  -- lineage_ref is matched only by requests naming that ref (for example a
  -- console session); a row without one only by requests naming none (for
  -- example a bundle admission). A run's owners share one lineage_kind.
  id integer primary key,
  run_id text not null references workflow_runs (id) on delete restrict,
  principal text not null check (length(cast(principal as blob)) between 1 and 512),
  lineage_kind text not null check (length(cast(lineage_kind as blob)) between 1 and 64),
  lineage_ref text check (lineage_ref is null or length(cast(lineage_ref as blob)) between 1 and 256),
  created_at integer not null
);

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

CREATE INDEX workflow_events_run_created_at_idx
on workflow_events (run_id, created_at);

CREATE INDEX activities_ready_idx
on activities (status, next_attempt_at, created_at);

CREATE INDEX activities_expired_lease_idx
on activities (status, lease_expires_at)
where status = 'running';

CREATE INDEX activities_run_created_at_idx
on activities (run_id, created_at);

CREATE INDEX activities_run_control_idx
on activities (run_id, cancellation_generation, status, id);

CREATE INDEX activities_contract_idx
on activities (contract_id, status)
where contract_id is not null;

CREATE INDEX activity_attempts_activity_started_at_idx
on activity_attempts (activity_id, started_at);

CREATE UNIQUE INDEX durable_timers_one_pending_per_activity_idx
on durable_timers (activity_id)
where status = 'pending';

CREATE INDEX durable_timers_due_idx
on durable_timers (status, fire_at)
where status = 'pending';

CREATE INDEX run_control_outcomes_run_idx
on run_control_outcomes (run_id, engine_request_id);

CREATE UNIQUE INDEX interactions_one_pending_per_run_idx
on interactions (run_id)
where status = 'pending';

CREATE INDEX interactions_run_status_requested_idx
on interactions (run_id, status, requested_at, id);

CREATE INDEX interactions_pending_requested_idx
on interactions (status, requested_at, id, run_id);

CREATE INDEX interactions_pending_expiry_idx
on interactions (expires_at, id)
where status = 'pending' and expires_at is not null;

CREATE INDEX activity_attempt_resource_reservations_run_status_idx
on activity_attempt_resource_reservations (run_id, status);

CREATE INDEX activity_contracts_qualified_name_idx
on activity_contracts (qualified_name, recorded_at);

CREATE INDEX activity_effect_records_activity_idx
on activity_effect_records (activity_id, published_at, id);

CREATE INDEX activity_effect_records_attempt_kind_idx
on activity_effect_records (attempt_id, record_kind, disposition);

CREATE INDEX activity_effect_records_staged_object_idx
on activity_effect_records (staged_object_key)
where staged_object_key is not null;

CREATE INDEX workflow_bundles_definition_idx
on workflow_bundles (definition_id);

CREATE INDEX bundle_run_admissions_principal_idx
on bundle_run_admissions (principal, admitted_at, run_id);

CREATE INDEX bundle_run_admissions_bundle_idx
on bundle_run_admissions (bundle_id);

CREATE UNIQUE INDEX workflow_bundle_lifecycle_published_idx
on workflow_bundle_lifecycle (bundle_name)
where admission_state = 'published';

CREATE INDEX workflow_bundle_lifecycle_name_idx
on workflow_bundle_lifecycle (bundle_name, bundle_version);

CREATE UNIQUE INDEX run_owners_with_lineage_idx
on run_owners (run_id, principal, lineage_ref)
where lineage_ref is not null;

CREATE UNIQUE INDEX run_owners_without_lineage_idx
on run_owners (run_id, principal)
where lineage_ref is null;

CREATE INDEX run_owners_principal_idx
on run_owners (principal, run_id);

CREATE TRIGGER workflow_definitions_are_not_updated
before update on workflow_definitions
begin
  select raise(abort, 'workflow definitions are immutable');
end;

CREATE TRIGGER workflow_definitions_are_not_deleted
before delete on workflow_definitions
begin
  select raise(abort, 'workflow definitions are immutable');
end;

CREATE TRIGGER workflow_events_require_next_sequence
before insert on workflow_events
for each row
when
  new.sequence <> (
    select workflow_runs.last_event_sequence + 1
    from workflow_runs
    where workflow_runs.id = new.run_id
  )
begin
  select raise(abort, 'workflow event sequence is not next');
end;

CREATE TRIGGER workflow_events_advance_run_sequence
after insert on workflow_events
for each row
begin
  update workflow_runs
  set last_event_sequence = new.sequence
  where id = new.run_id;
end;

CREATE TRIGGER workflow_events_are_not_updated
before update on workflow_events
begin
  select raise(abort, 'workflow events are append-only');
end;

CREATE TRIGGER workflow_events_are_not_deleted
before delete on workflow_events
begin
  select raise(abort, 'workflow events are append-only');
end;

CREATE TRIGGER workflow_events_validate_interaction
before insert on workflow_events
when
  (
    new.event_type in (
      'interaction.requested', 'interaction.answered',
      'interaction.expired', 'interaction.cancelled'
    )
    and (
      new.interaction_id is null
      or not exists (
        select 1 from interactions
        where
          interactions.id = new.interaction_id
          and interactions.run_id = new.run_id
          and (
            (
              new.event_type = 'interaction.requested'
              and interactions.status = 'pending'
              and interactions.requested_event_sequence = new.sequence
            )
            or (
              new.event_type = 'interaction.answered'
              and interactions.status = 'answered'
              and interactions.terminal_event_sequence = new.sequence
            )
            or (
              new.event_type = 'interaction.expired'
              and interactions.status = 'expired'
              and interactions.terminal_event_sequence = new.sequence
            )
            or (
              new.event_type = 'interaction.cancelled'
              and interactions.status = 'cancelled'
              and interactions.terminal_event_sequence = new.sequence
            )
          )
      )
    )
  )
  or (
    new.event_type not in (
      'interaction.requested', 'interaction.answered',
      'interaction.expired', 'interaction.cancelled'
    )
    and new.interaction_id is not null
  )
begin
  select raise(abort, 'workflow event has invalid interaction lineage');
end;

CREATE TRIGGER completed_activities_are_immutable
before update on activities
when old.status = 'completed'
begin
  select raise(abort, 'completed activities are immutable');
end;

CREATE TRIGGER activities_contract_reference_is_consistent
before insert on activities
when
  new.contract_id is not null
  and not exists (
    select 1 from activity_contracts
    where
      activity_contracts.id = new.contract_id
      and activity_contracts.qualified_name = new.activity_type
      and activity_contracts.effect_class = new.effect_class
  )
begin
  select raise(abort, 'activity contract reference must match its activity type and effect class');
end;

CREATE TRIGGER activities_contract_reference_is_immutable
before update on activities
when old.contract_id is not new.contract_id
begin
  select raise(abort, 'activity contract reference is immutable');
end;

CREATE TRIGGER terminal_activity_attempts_are_immutable
before update on activity_attempts
when old.status <> 'running'
begin
  select raise(abort, 'terminal activity attempts are immutable');
end;

CREATE TRIGGER terminal_durable_timers_are_immutable
before update on durable_timers
when old.status <> 'pending'
begin
  select raise(abort, 'terminal durable timers are immutable');
end;

CREATE TRIGGER interactions_validate_lineage
before insert on interactions
when
  (
    new.activity_id is not null
    and not exists (
      select 1 from activities
      where activities.id = new.activity_id and activities.run_id = new.run_id
    )
  )
begin
  select raise(abort, 'interaction has invalid run or activity lineage');
end;

CREATE TRIGGER interactions_keep_command_identity
before update on interactions
when
  new.id is not old.id
  or new.run_id is not old.run_id
  or new.command_key is not old.command_key
  or new.activity_id is not old.activity_id
  or new.requester_ref is not old.requester_ref
  or new.interaction_version is not old.interaction_version
  or new.interaction_type is not old.interaction_type
  or new.prompt is not old.prompt
  or new.options_json is not old.options_json
  or new.spec_json is not old.spec_json
  or new.spec_sha256 is not old.spec_sha256
  or new.requested_event_sequence is not old.requested_event_sequence
  or new.requested_at is not old.requested_at
  or new.expires_at is not old.expires_at
begin
  select raise(abort, 'interaction command identity is immutable');
end;

CREATE TRIGGER terminal_interactions_are_immutable
before update on interactions
when old.status <> 'pending'
begin
  select raise(abort, 'terminal interactions are immutable');
end;

CREATE TRIGGER interactions_are_not_deleted
before delete on interactions
begin
  select raise(abort, 'interactions are durable command history');
end;

CREATE TRIGGER activity_attempt_resource_reservations_same_root
before insert on activity_attempt_resource_reservations
when
  not exists (
    select 1 from activity_attempts
    inner join activities on activity_attempts.activity_id = activities.id
    inner join workflow_runs on activities.run_id = workflow_runs.id
    where activity_attempts.id = new.attempt_id and workflow_runs.root_run_id = new.run_id
  )
begin
  select raise(abort, 'attempt resource reservation must use the activity root run');
end;

CREATE TRIGGER activity_attempt_resource_reservations_settlement_is_fenced
before update on activity_attempt_resource_reservations
when
  old.status = 'settled'
  or old.attempt_id <> new.attempt_id
  or old.run_id <> new.run_id
  or old.input_bytes_reserved <> new.input_bytes_reserved
  or old.result_bytes_reserved <> new.result_bytes_reserved
  or old.evidence_bytes_reserved <> new.evidence_bytes_reserved
  or (old.status = 'uncertain' and new.status = 'reserved')
begin
  select raise(abort, 'resource reservation transition is immutable or invalid');
end;

CREATE TRIGGER activity_contracts_are_immutable
before update on activity_contracts
begin
  select raise(abort, 'activity contracts are immutable');
end;

CREATE TRIGGER activity_effect_records_attempt_matches_activity
before insert on activity_effect_records
when
  not exists (
    select 1 from activity_attempts
    where
      activity_attempts.id = new.attempt_id
      and activity_attempts.activity_id = new.activity_id
  )
begin
  select raise(abort, 'an effect record attempt must belong to its activity');
end;

CREATE TRIGGER activity_effect_records_require_admitted_intent
before insert on activity_effect_records
when
  new.record_kind <> 'intent'
  and not exists (
    select 1 from activity_effect_records
    where
      activity_effect_records.attempt_id = new.attempt_id
      and activity_effect_records.record_kind = 'intent'
      and activity_effect_records.disposition = 'admitted'
  )
begin
  select raise(abort, 'an effect record requires an admitted intent for its attempt');
end;

CREATE TRIGGER activity_effect_records_are_immutable
before update on activity_effect_records
begin
  select raise(abort, 'activity effect records are immutable');
end;

CREATE TRIGGER activity_effect_records_are_not_deleted
before delete on activity_effect_records
begin
  select raise(abort, 'activity effect records are durable evidence and are not deleted');
end;

CREATE TRIGGER workflow_bundles_are_immutable
before update on workflow_bundles
begin
  select raise(abort, 'workflow bundles are immutable');
end;

CREATE TRIGGER workflow_bundles_are_not_deleted
before delete on workflow_bundles
begin
  select raise(abort, 'workflow bundles are immutable');
end;

CREATE TRIGGER bundle_run_admissions_validate_request_scope
before insert on bundle_run_admissions
when
  not exists (
    select 1 from engine_requests
    where
      engine_requests.id = new.engine_request_id
      and engine_requests.scope = new.principal
  )
begin
  select raise(abort, 'a bundle run admission must match its request scope');
end;

CREATE TRIGGER bundle_run_admissions_are_immutable
before update on bundle_run_admissions
begin
  select raise(abort, 'bundle run admissions are immutable');
end;

CREATE TRIGGER bundle_run_admissions_are_not_deleted
before delete on bundle_run_admissions
begin
  select raise(abort, 'bundle run admissions are durable admission evidence and are not deleted');
end;

CREATE TRIGGER bundle_run_admissions_validate_bundle_authorization
before insert on bundle_run_admissions
when
  not exists (
    select 1
    from workflow_bundles, json_each(workflow_bundles.authorized_principals_json)
    where
      workflow_bundles.id = new.bundle_id
      and json_each.value = new.principal
  )
begin
  select raise(abort, 'a bundle run admission must name a principal the bundle authorizes');
end;

CREATE TRIGGER bundle_run_admissions_reject_withdrawn_bundles
before insert on bundle_run_admissions
when
  not exists (
    select 1 from workflow_bundle_lifecycle
    where
      workflow_bundle_lifecycle.bundle_id = new.bundle_id
      and workflow_bundle_lifecycle.admission_state in ('installed', 'published')
  )
begin
  select raise(abort, 'a bundle run admission requires a bundle that still admits new runs');
end;

CREATE TRIGGER workflow_bundle_lifecycle_validate_insert_selector
before insert on workflow_bundle_lifecycle
when
  not exists (
    select 1 from workflow_bundles
    where
      workflow_bundles.id = new.bundle_id
      and workflow_bundles.bundle_name = new.bundle_name
      and workflow_bundles.bundle_version = new.bundle_version
  )
begin
  select raise(abort, 'a bundle lifecycle row must name its installed bundle');
end;

CREATE TRIGGER workflow_bundle_lifecycle_validate_update_selector
before update on workflow_bundle_lifecycle
when
  new.bundle_id <> old.bundle_id
  or new.bundle_name <> old.bundle_name
  or new.bundle_version <> old.bundle_version
begin
  select raise(abort, 'a bundle lifecycle row cannot be repointed at another bundle');
end;

CREATE TRIGGER workflow_bundle_lifecycle_retirement_is_terminal
before update on workflow_bundle_lifecycle
when old.admission_state = 'retired' and new.admission_state <> 'retired'
begin
  select raise(abort, 'a retired workflow bundle cannot admit new runs again');
end;

CREATE TRIGGER workflow_bundle_lifecycle_rows_are_not_deleted
before delete on workflow_bundle_lifecycle
begin
  select raise(abort, 'workflow bundle lifecycle rows are not deleted');
end;

CREATE TRIGGER run_owners_one_lineage_kind
before insert on run_owners
when exists (
  select 1 from run_owners
  where run_owners.run_id = new.run_id and run_owners.lineage_kind <> new.lineage_kind
)
begin
  select raise(abort, 'a run has owners of exactly one lineage kind');
end;

CREATE TRIGGER run_owners_are_immutable
before update on run_owners
begin
  select raise(abort, 'run owners are immutable');
end;
