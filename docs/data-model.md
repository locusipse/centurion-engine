# Data model

The engine's durable state: what each table holds, how the tables relate, and
the state machines the store enforces on them. The schema itself is
[`migrations/0001_engine_core.up.sql`](../migrations/0001_engine_core.up.sql);
how it is versioned, migrated and shared with consumers is in
[schema](schema.md). Four decisions shape it: the engine keeps its own record
of request identity for idempotency (`engine_requests`); a run's owners are
opaque principals in a generic table (`run_owners`), not a consumer's session
tables; a consumer composes its writes with the engine's in one transaction;
and the engine owns its schema and versions it apart from a consumer's.

Every diagram on this page was checked against the schema's foreign keys and
the store's transition rules; when either changes, update the diagram in the
same change.

## Overview

Thirty-nine tables in six areas. Arrows point from a table to the table it
references.

```mermaid
flowchart LR
  subgraph definitions [Definitions and bundles]
    workflow_definitions
    workflow_definition_modules
    lua_module_sources
    workflow_bundles
    workflow_bundle_lifecycle
    workflow_bundle_grants
    workflow_bundle_manifests
  end
  subgraph runs [Runs and history]
    workflow_runs
    workflow_events
    run_resource_budgets
    workflow_signals
    workflow_signal_waits
    run_capability_grants
    run_effect_settings
    workflow_child_groups
    workflow_child_items
    workflow_runs_before_manifests
    workflow_run_holds
    workflow_run_slots
  end
  subgraph activities [Activities]
    activities_t[activities]
    activity_attempts
    activity_contracts
    activity_effect_records
    capability_calls
    activity_lua_sources
    activity_lua_modules
    activity_park_deadlines
    durable_timers
    activity_attempt_resource_reservations
  end
  subgraph control [Control and interactions]
    run_control_outcomes
    interactions
  end
  subgraph pools [Pools of slots]
    resource_pools
    pool_requests
    pool_request_slots
    pool_workers
    workflow_bundle_pools
  end
  subgraph requests [Requests and ownership]
    engine_requests
    run_owners
    bundle_run_admissions
  end

  workflow_runs --> workflow_definitions
  workflow_definition_modules --> workflow_definitions
  workflow_definition_modules --> lua_module_sources
  workflow_child_groups --> workflow_runs
  workflow_child_items --> workflow_child_groups
  workflow_child_items --> workflow_runs
  workflow_events --> workflow_runs
  run_capability_grants --> workflow_runs
  workflow_run_holds --> workflow_runs
  workflow_run_slots --> workflow_runs
  workflow_run_slots --> lua_module_sources
  run_effect_settings --> workflow_runs
  capability_calls --> activity_attempts
  capability_calls --> capability_calls
  activity_lua_sources --> activities_t
  activity_lua_sources --> lua_module_sources
  activity_lua_modules --> activity_lua_sources
  activity_lua_modules --> lua_module_sources
  activity_park_deadlines --> activities_t
  activity_park_deadlines --> activity_attempts
  workflow_bundle_grants --> workflow_bundles
  workflow_bundle_manifests --> workflow_bundles
  workflow_runs_before_manifests --> workflow_runs
  workflow_child_groups --> workflow_runs
  workflow_child_items --> workflow_child_groups
  workflow_child_items --> workflow_runs
  workflow_events --> interactions
  run_resource_budgets --> workflow_runs
  pool_requests --> activities_t
  pool_requests --> activity_attempts
  pool_request_slots --> pool_requests
  workflow_bundle_pools --> workflow_bundles
  workflow_signals --> workflow_runs
  workflow_signal_waits --> workflow_runs
  workflow_signal_waits --> workflow_signals
  activities_t --> workflow_runs
  activities_t --> activity_contracts
  activity_attempts --> activities_t
  activity_effect_records --> activity_attempts
  durable_timers --> activities_t
  durable_timers --> workflow_runs
  activity_attempt_resource_reservations --> activity_attempts
  run_control_outcomes --> workflow_runs
  run_control_outcomes --> engine_requests
  interactions --> workflow_runs
  interactions --> activities_t
  workflow_bundles --> workflow_definitions
  workflow_bundle_lifecycle --> workflow_bundles
  bundle_run_admissions --> workflow_runs
  bundle_run_admissions --> workflow_bundles
  bundle_run_admissions --> engine_requests
  run_owners --> workflow_runs
```

## Definitions, runs and bundles

```mermaid
erDiagram
  workflow_definitions ||--o{ workflow_runs : "is run as"
  workflow_definitions ||--o{ workflow_definition_modules : "freezes"
  lua_module_sources ||--o{ workflow_definition_modules : "is named by"
  workflow_definitions ||--o| workflow_bundles : "is frozen into"
  workflow_bundles ||--|| workflow_bundle_lifecycle : "has admission state"
  workflow_runs ||--o{ workflow_runs : "parent, root, continuation, control origin"
  workflow_runs ||--|{ workflow_events : "records"
  workflow_events ||--o{ workflow_events : "causes"
  workflow_runs ||--o| run_resource_budgets : "root run is bounded by"
  workflow_runs ||--o{ workflow_child_groups : "waits on"
  workflow_child_groups ||--|{ workflow_child_items : "holds, in order"
  workflow_child_items |o--o| workflow_runs : "started as child run"
  workflow_runs ||--o{ workflow_signals : "inbox"
  workflow_runs ||--o{ run_capability_grants : "holds"
  workflow_runs ||--o| run_effect_settings : "records calls as"
  activity_attempts ||--o{ capability_calls : "made"
  workflow_bundles ||--o{ workflow_bundle_grants : "requests for its runs"
  workflow_bundles ||--o| workflow_bundle_manifests : "says of itself"
  workflow_runs ||--o| workflow_runs_before_manifests : "was open before"
  workflow_runs ||--o{ workflow_signal_waits : "receives"
  workflow_signals |o--o| workflow_signal_waits : "consumed by"

  workflow_definitions {
    text id PK "UUIDv7"
    text name "unique with version"
    integer version
    text source "frozen Lua"
    text source_sha256
    text lua_version
    text engine_version "host surface, e.g. lua-5.5-v4"
    text origin "builtin, file, generated, imported"
  }
  workflow_definition_modules {
    text definition_id PK "with name"
    text name PK "dotted, e.g. lib.batch"
    text source_sha256 FK
  }
  lua_module_sources {
    text source_sha256 PK
    text source "Lua"
  }
  workflow_runs {
    text id PK "UUIDv7"
    text definition_id FK
    text parent_run_id FK "child runs"
    text root_run_id FK "own id for a root"
    text continued_from_run_id FK "history generations"
    text status "see run states"
    text control_intent "pause, cancel, or null"
    integer control_generation
    integer cancellation_generation
    integer last_event_sequence
    text evaluation_owner "worker evaluating it, while running"
    integer evaluation_lease_expires_at "evaluation lease"
    text started_by_run_id FK "detached start"
    text started_by_command_key
  }
  workflow_child_groups {
    text parent_run_id PK, FK
    text command_key PK
    text on_failure "collect_all or fail_fast"
    integer concurrency "1 to 256"
    integer item_count "1 to 10,000"
    text group_digest "SHA-256 over ordered items"
    text status "open or resolved"
    integer settled_through "the outcome's last settlement"
    text triggered_by "item that resolved fail_fast"
  }
  workflow_child_items {
    text parent_run_id PK, FK
    text command_key PK, FK
    text item_key PK
    integer ordinal "start and result order"
    text workflow_ref "as the script named it"
    text definition_id FK "resolved; null when refused"
    text input_sha256
    text child_run_id FK "once started"
    text status "waiting, started, settled, skipped"
    integer settle_ordinal "settlement order in the group"
    text terminal_status "or refused"
    text grant_names_json "capabilities it may hold; null for all (lua-5.5-v11)"
    text run_input_json "input with options filled in; null when as given"
  }
  workflow_signals {
    text id PK "UUIDv7"
    text run_id FK "unique with ordinal"
    integer ordinal "delivery order in the run, from 1"
    text name "1 to 128 bytes of A-Za-z0-9 . : _ -"
    text payload_json "valid JSON, at most 64 KiB"
    text payload_sha256
    text status "pending, consumed"
    text consumed_by_command_key
  }
  workflow_signal_waits {
    text run_id PK, FK
    text command_key PK "the receive's key"
    text name
    integer timeout_ms "0 to 30 days, or null"
    integer timeout_at
    text status "open, received, timed_out, cancelled"
    text signal_id FK "when received"
  }
  workflow_events {
    text id PK
    text run_id FK "unique with sequence"
    integer sequence "1, 2, 3 ... per run"
    text event_type "e.g. workflow.started"
    text command_key
    text interaction_id FK
    text causation_event_id FK
    text payload_json
  }
  run_resource_budgets {
    text run_id PK, FK "root runs only"
    integer input_bytes_ceiling
    integer result_bytes_ceiling
    integer evidence_bytes_ceiling
    integer activity_concurrency_ceiling
    integer attempt_ceiling
    integer run_deadline_at
    integer child_ceiling "owned children over the tree's life"
    integer children_started
  }
  workflow_bundles {
    text id PK
    text definition_id FK
    text bundle_name "unique with version"
    integer bundle_version
    text authorized_principals_json "sorted, de-duplicated"
  }
  workflow_bundle_manifests {
    text bundle_id PK, FK
    text manifest_json "the whole manifest"
  }
  workflow_runs_before_manifests {
    text run_id PK, FK
  }
  workflow_bundle_lifecycle {
    text bundle_id PK, FK
    text bundle_name "one published per name"
    text admission_state "installed, published, retired"
  }
```

| Table | Holds | Key invariants |
|---|---|---|
| `workflow_definitions` | Immutable, versioned workflow source and the host surface it was frozen against | `(name, version)` unique; rows are never updated or deleted (schema triggers). Built-ins are reconciled, never rewritten. A bundle's definition keeps its [content digest](cli.md#content-digest) in `capabilities_json`, as `content_sha256` |
| `workflow_definition_modules` | A definition's module map: each module name `require` resolves, and the digest of its source | `(definition_id, name)` unique; written with the definition and never changed (schema triggers). Only `lua-5.5-v10` and later definitions have one |
| `lua_module_sources` | Module sources, stored once per digest however many definitions name them | Keyed by the source's SHA-256; never changed (schema triggers) |
| `workflow_runs` | The current projection of each run: status, lineage, control intent and fences, counters | Status moves only along the [run state machine](#runs); a child or continuation shares its root's policy and budget |
| `workflow_events` | The append-only history replay reads | `(run_id, sequence)` unique; each insert must take the next sequence, and events are never updated or deleted (schema triggers); the projection's `last_event_sequence` is the latest one |
| `run_resource_budgets` | The frozen resource ceilings of a root run and what has been used | One row per root run, written at creation. A claim passes over an activity whose run is at its concurrency ceiling, or whose bytes are reserved, and takes the next one in order |
| `run_effect_settings` | What a run records of its capability calls (capture, retention, byte ceiling) and what its unclear once calls do | One row per run, written at creation and fixed; only `bytes_recorded` grows. A descendant holds its lineage's settings; a run without a row has the defaults |
| `capability_calls` | The effect log: one row per capability call, beside the history and never read by replay | `(attempt_id, position)` unique; written `started` and settled once, or written `memoized` naming the row it reuses; payloads may later be dropped, nothing else changes, and no row is deleted (schema triggers) |
| `run_capability_grants` | The capabilities a run may call, each with the limits the capability enforces | `(run_id, capability)` unique; written with the run and never changed (schema triggers). A child or a continuation holds at most its lineage's grants, with the same limits |
| `workflow_signals` | A run's inbox: signals sent to it, outside its history | `(run_id, ordinal)` unique; a send never changes the run's event sequence; at most 1,000 pending per run; a receive consumes the oldest pending of its name, once |
| `workflow_signal_waits` | Each `workflow.receive` a run made, and how it settled | `(run_id, command_key)` unique; at most one `open` per run; `received` exactly when it names the signal it consumed |
| `workflow_bundles` | A host-installed bundle: its frozen definition, input contract and authorized principals | Immutable once installed; reinstalling identical content is idempotent |
| `workflow_bundle_lifecycle` | Whether new starts may use a bundle version | At most one `published` version per name; `retired` is terminal |
| `workflow_bundle_grants` | The grants every run started through a bundle requests | `(bundle_id, capability)` unique; immutable, and part of the bundle's frozen identity |
| `workflow_bundle_manifests` | Each bundle's manifest, which its starts, children and results are held to | One row per bundle; immutable and never deleted (schema triggers). A bundle without one starts no run |
| `workflow_runs_before_manifests` | The runs that were open when bundles gained manifests | Written once, by the migration. They and the runs they start may still start child bundles that have none |

## Activities

```mermaid
erDiagram
  workflow_runs ||--o{ activities : "schedules"
  activity_contracts ||--o{ activities : "pins"
  activities ||--o{ activity_attempts : "is tried by"
  activities ||--o{ durable_timers : "waits on"
  activity_attempts ||--o| activity_attempt_resource_reservations : "reserves"
  activity_attempts ||--o{ activity_effect_records : "records evidence of"
  activities ||--o{ activity_effect_records : "owns evidence"
  activities ||--o| activity_lua_sources : "runs pinned Lua"
  activity_lua_sources ||--o{ activity_lua_modules : "may require"
  activities ||--o{ activity_park_deadlines : "fails a park at"
  activity_attempts ||--o{ activity_park_deadlines : "parked by"

  activities {
    text id PK
    text run_id FK "unique with command_key"
    text command_key "the replay identity"
    text activity_type
    text effect_class "pure, idempotent, reconcilable, at_most_once, unsafe"
    text status "see activity states"
    integer lease_generation
    text lease_owner
    text contract_id FK "pinned contract, lua-5.5-v3+"
    text result_json
  }
  activity_attempts {
    text id PK
    text activity_id FK "unique with ordinal and with lease_generation"
    integer ordinal
    integer lease_generation
    text worker_id
    text status "see attempt states"
  }
  activity_contracts {
    text id PK
    text qualified_name "namespace.name@version"
    text input_schema_digest
    text result_schema_digest
    text effect_class
  }
  activity_effect_records {
    text id PK
    text activity_id FK
    text attempt_id FK "unique with operation_key"
    text operation_key
    text record_kind "intent, checkpoint, evidence"
    text content_json
  }
  durable_timers {
    text id PK
    text activity_id FK "a retry's activity; at most one pending per activity"
    text run_id FK "a sleep's run"
    text command_key "a sleep's key, unique in its run"
    text timer_type "activity_retry, workflow_sleep"
    integer fire_at
    text status "pending, fired, cancelled"
  }
  activity_lua_sources {
    text activity_id PK, FK
    text surface "lua-5.5-activity-v1"
    text source_sha256 FK "lua_module_sources"
    integer pinned_at
  }
  activity_lua_modules {
    text activity_id PK, FK
    text name PK
    text source_sha256 FK "lua_module_sources"
  }
  activity_park_deadlines {
    text activity_id PK, FK
    text attempt_id PK, FK
    integer expires_at
  }
  activity_attempt_resource_reservations {
    text attempt_id PK, FK
    text run_id FK
    integer input_bytes_reserved
    integer result_bytes_reserved
    integer evidence_bytes_reserved
    text status "reserved, settled, uncertain"
    integer overran "settled above the reservation"
  }
```

| Table | Holds | Key invariants |
|---|---|---|
| `activities` | Each effect a workflow requested, its effect class, lease and result | `(run_id, command_key)` unique, so a replayed command finds its activity instead of scheduling another; status moves along the [activity state machine](#activities-1) |
| `activity_attempts` | Each try at an activity, under one lease generation | Ordinals and lease generations are unique per activity; a late result from an old generation is fenced out |
| `activity_contracts` | The frozen contract an extension activity was registered with | Immutable; an activity pinned to a contract must agree with its effect class |
| `activity_effect_records` | Evidence of external effects: the intent before an effect, checkpoints while it runs, and evidence of what happened | One record per `(attempt_id, operation_key)`; repeating identical content is idempotent; changed content is refused |
| `durable_timers` | Timers that survive restarts: an activity's retry, or a run's `workflow.sleep` | A retry timer names its activity, at most one pending per activity; a sleep names its run and command key, unique in the run |
| `activity_lua_sources`, `activity_lua_modules` | The code a Lua activity's first attempt ran: its surface, source and modules | Written once by the first attempt, then read by every retry, so memoization by position compares the same code; sources are stored once per digest in `lua_module_sources`; immutable and never deleted (schema triggers) |
| `activity_park_deadlines` | When an activity parked for an unclear once call fails if nobody reconciles it | Written with the park, from the run's `park_timeout_ms`; the scheduler fails a still-parked activity with `effect_outcome_unknown` once it passes; immutable and never deleted |
| `activity_attempt_resource_reservations` | The bytes an attempt reserved against its root's budget, and how they settled | Settled exactly once; a completion whose result or evidence exceeds the reservation is refused, and the worker fails the activity with `result_exceeds_reservation`; an attempt whose usage is unknown stays `uncertain` until reconciled; a proven or reconciled outcome above its reservation settles in full and is marked `overran` |

## Pools

```mermaid
erDiagram
  activities ||--o{ pool_requests : "stands in line as"
  activity_attempts ||--o| pool_requests : "holds through"
  pool_requests ||--o{ pool_request_slots : "asks"
  workflow_bundles ||--o{ workflow_bundle_pools : "states"

  resource_pools {
    text name PK
    integer capacity
  }
  pool_requests {
    integer position PK "the order of the line"
    text activity_id FK "null for an outside caller"
    text attempt_id FK "while held by an activity"
    text holder_id "an outside caller's request"
    text label
    text state "waiting, held, released"
    integer blocked_since "while it waits for a slot and nothing else"
    integer waited_ms "how long it waited for one"
    integer earlier_waited_ms "and the activity's earlier requests"
    integer lease_expires_at "outside callers only"
  }
  pool_request_slots {
    integer position PK, FK
    text pool PK
    integer slots
  }
  pool_workers {
    text worker_id PK
    text served_json "what it serves"
    text room_json "what it has room for now"
    text contracts_json
    integer result_bytes "what it reserves, when it says"
    integer evidence_bytes
    integer expires_at
  }
  workflow_bundle_pools {
    text bundle_id PK, FK
    text pool PK
    integer slots "the most one step may take"
  }
```

A pool's held slots are those of its `held` requests. The claim takes them in
its own transaction, never past the capacity; after a capacity is lowered,
those already held stay until they end. An activity has one request, made and
released by triggers as its status changes, and it stays, released, with how
long the activity waited in all. `run_resource_budgets.pool_waiting_since` is set while
any request of a root run's tree is blocked; the run's deadline moves by that
long when the last one stops. A daemon marks the outside requests of its connected
callers in a temporary table of its own connection (`pool_attended`), which is
no part of the schema: this process extends such a lease instead of removing
the request. The queue's rule is in
[the CLI reference](cli.md#pools).

## Requests, ownership, control and interactions

```mermaid
erDiagram
  engine_requests ||--o| run_control_outcomes : "first delivery of"
  engine_requests ||--o| bundle_run_admissions : "admitted"
  workflow_runs ||--o{ run_control_outcomes : "is controlled by"
  workflow_runs ||--o| bundle_run_admissions : "was admitted by"
  workflow_bundles ||--o{ bundle_run_admissions : "admits"
  workflow_runs ||--o{ run_owners : "is owned by"
  workflow_runs ||--o{ interactions : "asks"
  workflow_runs ||--o| workflow_run_holds : "was held by"
  interactions ||--o| workflow_run_holds : "settles"
  workflow_runs ||--o{ workflow_run_slots : "holds code for"
  activities ||--o{ interactions : "may originate"

  engine_requests {
    integer id PK
    text scope "unique with request_key; the acting principal"
    text request_key
    text operation "run.start, bundle.start, run.control, interaction.answer, signal.send"
    text operation_digest "SHA-256 of the canonical request"
    text status "running, completed, failed"
    text outcome_ref "e.g. the run id"
    text outcome_kind "answered or achieved; delivered or queued, for signal.send"
    text error_code
    text error_message
  }
  run_owners {
    integer id PK
    text run_id FK
    text principal
    text lineage_kind "one kind per run, e.g. console or bundle"
    text lineage_ref "null for a direct owner"
  }
  run_control_outcomes {
    integer engine_request_id PK, FK
    text run_id FK
    text operation "pause, resume, cancel"
    integer achieved_state "no new event was needed"
    integer quiesced
  }
  workflow_run_holds {
    text run_id PK, FK
    text interaction_id FK "unique"
    text state "held, admitted, refused, expired, cancelled"
  }
  workflow_run_slots {
    text run_id PK, FK
    text name PK
    text surface "lua-5.5-activity-v1"
    text source_sha256 FK "in lua_module_sources"
  }
  bundle_run_admissions {
    text run_id PK, FK
    text bundle_id FK
    text principal "equals the request scope"
    integer engine_request_id FK
  }
  interactions {
    text id PK
    text run_id FK "at most one pending per run"
    text command_key "unique per run"
    text activity_id FK
    text requester_ref "opaque, e.g. an agent session"
    text interaction_type "question, approval, choice"
    text status "pending, answered, expired, cancelled"
    text response_json
  }
```

| Table | Holds | Key invariants |
|---|---|---|
| `engine_requests` | One row per operation admitted with an idempotency key | `(scope, request_key)` unique; a retry replays the recorded outcome; another operation or digest under the same key is a conflict; `running` exists only inside the admitting transaction |
| `run_owners` | Who may control a run and answer its interactions | One `lineage_kind` per run; unique per `(run, principal, ref)` and per `(run, principal)` without a ref; immutable |
| `run_control_outcomes` | The first-delivery result of each pause, resume or cancel, so a replay returns it unchanged | Keyed by the request row it answered |
| `bundle_run_admissions` | Which bundle admitted a run, for whom, under which request | The principal must equal the request's scope (schema trigger) |
| `interactions` | Questions, approvals and choices a workflow asked, and their answers | `(run_id, command_key)` unique; one pending per run; answered once; an answer releases a `waiting_user` run |
| `workflow_run_holds` | The starts a host held for a person's answer | One per held root run, written with the run. It leaves `held` once. While it is not `admitted`, its run stays `waiting_user` or `paused`, or ends `failed` or `cancelled`; while it is `held`, its interaction takes no answer (schema triggers) |
| `workflow_run_slots` | Each run's copy of the code for a [slot](cli.md#slots) | Written with the run: a root run's from its start, any other's from the run that started it. Never updated or deleted (schema triggers) |

### Who may act on a run

Run control, interaction answers, interaction paging and signal sends all authorize with
one predicate over `run_owners`. The request's scope is the principal, and
its optional `lineage_ref` selects the arm:

```mermaid
flowchart TD
  request["Request: principal = request scope, optional lineage_ref"]
  request --> names{"Names a lineage_ref?"}
  names -- yes --> with["Match owner rows with<br/>run_id, principal and that exact lineage_ref<br/>(e.g. a consumer's session arm)"]
  names -- no --> without["Match owner rows with<br/>run_id, principal and no lineage_ref<br/>(e.g. a bundle admission)"]
  with --> found{"A row matches?"}
  without --> found
  found -- yes --> allow["Authorized"]
  found -- no --> deny["not_found<br/>(the other arm is never tried)"]
```

In SQL this is `run_owners.lineage_ref IS ?`: binding NULL matches only rows
without a ref, binding a ref matches only that ref.

## State machines

### Runs

`workflow_repository::transition_run` refuses any other edge; run control,
activity results and interaction answers move runs along the same edges.

```mermaid
stateDiagram-v2
  [*] --> pending: create_run
  pending --> runnable
  pending --> cancelled
  runnable --> running
  runnable --> paused
  runnable --> cancelled
  running --> waiting_activity
  running --> waiting_retry
  running --> waiting_user
  running --> paused
  running --> suspended: interrupted (restart, scheduler stop, or evaluation lease expired)
  running --> completed
  running --> failed
  running --> cancelled
  running --> nondeterministic: replay diverged
  running --> waiting_children: child group requested
  running --> waiting_children: finished, owned children live (workflow.closing)
  waiting_children --> runnable: group resolved
  waiting_children --> paused
  waiting_children --> completed: closed, owned children ended
  waiting_children --> failed: closed, owned children ended
  waiting_children --> cancelled
  paused --> waiting_children: resume, a group open or closing
  running --> waiting_timer: workflow.sleep
  waiting_timer --> runnable: timer fired
  waiting_timer --> paused
  waiting_timer --> cancelled
  paused --> waiting_timer: resume, a sleep pending
  running --> waiting_signal: workflow.receive, inbox empty
  running --> runnable: workflow.receive, a signal waiting or a zero timeout
  waiting_signal --> runnable: signal delivered, or receive timed out
  waiting_signal --> paused
  waiting_signal --> cancelled
  paused --> waiting_signal: resume, a receive open
  waiting_activity --> runnable: activity result
  waiting_activity --> paused
  waiting_activity --> suspended
  waiting_activity --> failed
  waiting_activity --> cancelled
  waiting_retry --> runnable
  waiting_retry --> paused
  waiting_retry --> cancelled
  waiting_user --> runnable: interaction answered
  pending --> waiting_user: start held (in create_run's transaction)
  waiting_user --> pending: held start admitted
  waiting_user --> failed: held start refused or unanswered
  paused --> failed: held start unanswered
  waiting_user --> paused
  waiting_user --> cancelled
  paused --> runnable: resume
  paused --> waiting_activity: resume, an activity outstanding
  paused --> waiting_user: resume, an interaction pending
  paused --> cancelled
  suspended --> runnable: recovery, scheduler stop or lease expiry, if auto_resume
  suspended --> failed
  suspended --> cancelled
  completed --> [*]
  failed --> [*]
  cancelled --> [*]
  nondeterministic --> [*]
```

A run is `running` only while one worker evaluates it, and that worker holds
an evaluation lease on it: the
claim sets `evaluation_owner` and `evaluation_lease_expires_at`, the worker
renews the lease every third of a lease while a slow evaluation runs, and a
trigger clears both as the run leaves `running`. Recovery (`recover()`, as a
restart or a `--wait` command runs it) takes a `running` run only when its
lease has expired or it has none. Every scheduler pass also hands back a run
whose lease expired, with reason `evaluation_lease_expired`, so a crashed
process's runs move again within one lease. A pass doesn't take a `running`
run that has no lease: no worker claimed it, so it is left to recovery.

A run that starts owned children waits on them as one command. Its evaluation
records a group, `workflow_child_groups`, and the group's items,
`workflow_child_items`, and the run becomes `waiting_children`. A scheduler
pass starts children for waiting items, in ordinal order and within the
group's concurrency, as runs in the parent's tree that share its root's
owners, policy and budget. A child's terminal transition settles its item
with the group's next settlement ordinal, in the same transaction, through a
trigger. Once the group's condition holds (every item settled, or for
`fail_fast` the first that didn't complete), a pass resolves it: it records
`settled_through` and `children.resolved` and makes the parent runnable. A
replay sees only the items settled through that ordinal, so children that end
afterwards never change it. An item a run can't start (too deep, past the
tree's child ceiling, or unresolvable) settles `refused`.

A run whose script finishes while owned children it no longer waits on are
still live (a `fail_fast` group's others) doesn't end at once: it records
`workflow.closing` with the outcome and its result or error, and waits in
`waiting_children`. Passes cancel those children, as one of their owners,
and once none is live write the recorded outcome. A resume of a closing run
returns it to `waiting_children`, and a resume of a run with a pending
interaction returns it to `waiting_user`.

A **held start** is a root bundle run whose host asked for a person's answer
before it runs. The run is created in `waiting_user` with its question, an
approval under the command key `start.grants`, and its hold, in one
transaction; nothing of it has been evaluated. It leaves that wait in one of
four ways: admitted, it becomes `pending` and its deadline moves by the time it
was held; refused, or unanswered at its question's expiry, it ends `failed`
with `grant_refused` or `grant_unanswered` and a `workflow.failed` event;
cancelled, it ends `cancelled`. A pause leaves the expiry running. Replay
finds nothing to reproduce in a run that was never admitted, and passes over
the held start's question in one that was.

A run that sleeps records a
`workflow_sleep` timer and `timer.scheduled`, and waits in `waiting_timer`
with no worker and no lease. A scheduler pass fires a due timer whose run
still waits on it and has no control intent: it records `timer.fired` with the
fire time, which the sleep returns to the script, and makes the run
runnable. A paused run's timer waits, a resume returns the run to
`waiting_timer` while its timer is pending, and a cancel cancels it.

A run receives signals through its inbox.
A send, authorized by the run's owners and idempotent through
`engine_requests`, adds a `pending` row to `workflow_signals` and never
touches the run's history, so it can't conflict with an evaluation in flight.
`workflow.receive` records a wait and `signal.requested`, then settles in the
same transaction when it can: with the oldest pending signal of its name
(`signal.received`, which carries the payload replay reads) or, with a zero
timeout and none, `signal.timed_out`. Otherwise the run waits in
`waiting_signal`. A send to a run waiting on its name with no control intent
delivers in the send's own transaction; a scheduler pass settles the rest,
preferring a waiting signal to a due timeout. Signals sent while a run is
paused stay in its inbox, a resume returns it to `waiting_signal`, and the
next pass delivers them. A cancel closes the open wait; the inbox stays as a
record.

Durable operator intent (`control_intent`: pause or cancel) is held apart
from the status, with its own generations, so a pause can be requested while
a run is mid-evaluation and applied at the next safe point. A pause can settle
while an activity is scheduled but not yet claimed, since nothing runs; resume
then returns the run to `waiting_activity`, and the activity's result makes it
runnable as usual.

### Activities

```mermaid
stateDiagram-v2
  [*] --> pending: schedule
  pending --> running: claim (new lease generation)
  running --> completed: complete
  running --> failed: non-retryable failure
  running --> waiting_retry: retryable failure, safe effect
  running --> reconciliation_required: unresolved failure, unsafe effect
  running --> reconciliation_required: handler parks it, any effect
  running --> pending: lease expired or released, safe to repeat
  running --> reconciliation_required: lease expired or released, unsafe to repeat
  waiting_retry --> pending: retry timer fires
  pending --> failed: timeout_at passed
  waiting_retry --> failed: timeout_at passed
  reconciliation_required --> completed: reconciled outcome accepted
  reconciliation_required --> failed: park deadline passed
  pending --> cancelled
  running --> cancelled
  waiting_retry --> cancelled
  completed --> [*]
  failed --> [*]
  cancelled --> [*]
```

The schema also allows `waiting_user` and `abandoned` for an activity; the
store does not enter them today.

A `lua-5.5-v7` call can freeze a retry policy and timeouts in
`retry_policy_json`.
The worker then decides each retry from the policy: the failure must be
retryable, the call must have attempts left, and the delay follows the
call's backoff. The call's `timeout_ms` becomes `timeout_at` when the
activity is scheduled:

- **Running:** the worker fails the activity, for good, with
  `activity_timed_out`. An effect that isn't safe to repeat goes to
  `reconciliation_required` instead.
- **Pending or retrying:** a scheduler pass fails it.

An `attempt_timeout_ms` fails only the attempt, as a retryable
`attempt_timed_out`.

A Lua activity whose once call's outcome is unclear parks, whatever its
effect class. If
its run sets `park_timeout_ms`, a scheduler pass fails it with
`effect_outcome_unknown` once the deadline in `activity_park_deadlines`
passes, unless the run's owner reconciled it first.

### Attempts, timers and reservations

```mermaid
stateDiagram-v2
  state "Attempt" as attempt {
    [*] --> a_running
    a_running --> a_completed
    a_running --> a_failed
    a_running --> a_cancelled
    a_running --> a_abandoned: lease expired
  }
  state "Retry or sleep timer" as timer {
    [*] --> t_pending
    t_pending --> t_fired
    t_pending --> t_cancelled
  }
  state "Resource reservation" as reservation {
    [*] --> r_reserved
    r_reserved --> r_settled: completed within the reservation
    r_reserved --> r_uncertain: usage unknown
    r_uncertain --> r_settled: reconciled, overran if above the reservation
  }
```

A worker completion above its reservation is refused and the reservation stays
`reserved` until the worker records a failure. A proven or reconciled outcome
describes an effect that already happened, so it settles even above the
reservation, charged in full and marked `overran`.

(The `a_`, `t_` and `r_` prefixes only keep the diagram's state names apart;
the stored values are the plain names.)

### Interactions, bundles and requests

```mermaid
stateDiagram-v2
  state "Interaction" as interaction {
    [*] --> i_pending: admit
    i_pending --> i_answered: answer (releases the run)
    i_pending --> i_expired: deadline passed
    i_pending --> i_cancelled: run cancelled
  }
  state "Bundle version" as bundle {
    [*] --> b_installed: install
    b_installed --> b_published: publish
    b_published --> b_installed: another version published
    b_installed --> b_retired: retire, uninstall
    b_published --> b_retired: retire, uninstall
  }
  state "Engine request" as request {
    [*] --> q_running: admit (inside the transaction)
    q_running --> q_completed
    q_running --> q_failed: recorded refusal
  }
```

## Consumers

A consumer's own tables live in the same file and may reference engine
tables; engine tables never reference consumer tables. For
example, a consumer that runs workflows for its own sessions links a run to
a session and records the run's owner in the same transaction (the table
names are illustrative):

```mermaid
erDiagram
  workflow_runs ||--o{ session_run_links : "consumer table references"
  workflow_runs ||--o{ run_owners : "engine table"
  session_run_links {
    text run_id FK "the consumer's table"
    text session_id
  }
  run_owners {
    text run_id FK
    text lineage_kind "session"
    text lineage_ref "the session"
  }
```
