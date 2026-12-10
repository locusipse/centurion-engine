# Store split map: `centurion.store` → engine + Centurion

> **Decided 2026-11-29.** The owner accepted the recommendations for D1 to D6:
> [ADR-0002](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0002-engine-owned-request-idempotency.md) (D1),
> [ADR-0003](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0003-generic-run-ownership.md) (D2),
> [ADR-0004](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0004-composable-engine-transactions.md) (D3),
> [ADR-0005](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0005-engine-schema-ownership-and-sqlite-layer.md) (D4, D5),
> [ADR-0006](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0006-consumer-registered-builtin-workflows.md) (D6).
> This map is the analysis behind them, as of Centurion `b98cb4aa`.

Source: `~/projects/github/rdrsss/centurion` @ `b98cb4aa` (main). `git diff --stat src/lib/store migrations tests/store` is **empty**: the checkout's unstaged changes do not touch the store, its migrations or its tests [verified]. All `store.cpp:N` / `store.cppm:N` line numbers refer to `src/lib/store/`. Facts are marked [verified file:line] or [inferred].

Method: a Python scanner (comment/string/raw-string aware brace tracker) extracted **453** function bodies from `store.cpp` (every `^auto`/`^X::X(` definition head is covered; the 32 heads it skips are forward declarations or `= default` members) [verified]. Tables come from regexes over each body's string literals (`insert into/update/delete from` = write; `from/join/references`/mention = read). The call graph comes from identifiers followed by `(`, matched against free-function names and same-class methods. Each helper's side is the set of repository classes that reach it transitively. Then I hand-checked every cross-boundary hit below by reading the code.

## 0. Summary

**Function counts (store.cpp, 453 definitions):**

| side | repo methods | private helpers | total | body lines |
|---|---|---|---|---|
| ENGINE (`database`, `migrator`, workflow, activity, run_control, interaction, bundle) | 76 | 70 | 146 | ~7,740 |
| CENTURION (console, model_registry, workspace, tool_registry, tool_call, agent_turn, rpc_request, rpc_audit, artifact) | 115 | 142 (+2 seed fns) | 259 | ~11,710 |
| SHARED-HELPER (called from both sides) | – | 35 | 35 | ~755 |
| SHARED-INFRA (`statement`, `writer_transaction`, `snapshot_transaction`, `database::impl`) | – | 12 | 12 | ~75 |
| ENGINE? (`ensure_builtin_workflow_definition`, fake-echo seed) | – | 1 | 1 | 23 |

Core tables: the 15 you listed are exactly the core tables the migrations create [verified: every `create table` in `migrations/*.up.sql`]. No core table is missing. The one extra engine-owned table is **`_sqlx_migrations`**, which the migrator creates in code (`store.cpp:171-183`). That table is the shared version table plan §3.3 step 2 needs to split. `console_run_links` is Centurion's, but it acts as the run-ownership table that engine authorization reads (X5/X6/X16).

**Cross-boundary items: 25** (section 2). By kind: 9 transaction/runtime crossings (X1–X9), 3 shared-helper groups (X10–X12), 6 schema couplings (X13–X18), 7 public-API/type crossings (X19–X25). **15 need an engine ADR** (X1–X8, X13–X16, X21, X22, X24). They collapse into **4 ADRs**: D1, D2, D3 and D6 below. Addendum: built-ins from `centurion.identity` are covered in §2.5. The store has **no** `io_executor` or libuv reference [verified: grep].

**Decisions the owner must make (D1–D6):**

1. **Idempotency/request identity (ADR, plan §3.3 step 4).** Engine methods write Centurion's `rpc_requests` ledger inside their own transactions: `create_run`, `run_control::control`, `interaction::answer` and `bundle::fail_request/replay_start`. Two FKs make it structural: `run_control_outcomes.rpc_request_id` (PK) and `bundle_run_admissions.rpc_request_id`, plus a principal-check trigger. The options: (a) an engine-owned `engine_requests` table keyed by an opaque `(scope, caller_key)` with an operation digest and outcome; (b) a consumer **ledger callback** that runs inside the engine transaction; (c) drop idempotency from the engine and wrap engine calls in Centurion's `rpc_request_repository::execute` SAVEPOINT pattern (`store.cpp:9921-9975`). The engine-side ledger helpers carry Centurion wire names (`centurion.v1.*Response`).
2. **Run authorization/ownership (ADR).** Engine code authorizes run control and interaction paging and answering by joining `console_sessions` with `console_run_links`. A 0026 trigger pair keeps bundle-admitted runs and console-linked runs mutually exclusive. The options: (a) a generic engine `run_owners`/admission table holding an opaque principal plus an opaque lineage kind, with the console link becoming one kind; (b) a consumer-supplied authorization predicate called inside the transaction; (c) move all authorization out of the store into the service layer, so the store takes an already-authorized run id. The same decision covers the `console_session_id_` fields on engine request types and `interactions.session_id → agent_sessions`.
3. **Cross-side atomic composition (ADR).** Centurion's console admission inserts `workflow_runs`, `workflow_events` and `run_resource_budgets` rows with raw SQL in its own transaction, which ADR-0011 requires to be atomic. Agent completion `UPDATE`s `activities.result_json` (ADR-0015). The engine must either (a) expose a transaction/unit-of-work handle with transaction-scoped engine operations (`create_run_in(tx, …)`, `checkpoint_activity_result(tx, …)`), or (b) declare its schema a public, versioned contract for consumer writes (not recommended).
4. **Schema ownership and versioning (plan open decision 4 / G6).** Choose between a separate version table and a prefix. Choose whether consumer SQL may read core tables and reference them by FK: 28 Centurion methods read core tables, and 7 Centurion tables hold FKs to `workflow_runs`/`activities`. Decide where the 0026 `console_run_links` trigger moves. Core and Centurion migrations interleave (0001-3, 0009-10, 0023-28 are core).
5. **Shared SQLite layer and `etc` replacement.** Either the engine exports a small `centurion.engine.store.sqlite` partition (`statement`, `writer_transaction`, bind/read helpers, `error`), or Centurion copies the ~35 shared helpers. Also decide whether the shared `error_code` enum stays one type for both sides. `etc` usage is tiny: one import, one alias (§5).
6. **Consumer built-ins (ADR).** `store.cppm` imports `centurion.identity` only to define Centurion's built-in workflow ids (fake-echo, interactive.chat.turn v1-v3, workflow-agent v1-v2), and `store.cpp` reconciles those definitions at startup (`ensure_*`, called from `runtime/engine.cpp:2312-2320`). The proposal: move them to Centurion, and give the engine a generic idempotent `reconcile_builtin(definition)` or a composition-time built-in list (§2.5).


## 1. Function inventory (store.cpp)

Legend: tables in **bold** are non-core (Centurion), plain ones are core. *reads* lists tables named only in read position, *writes* lists tables that receive insert, update or delete. The figures are direct, from this function's own SQL literals. *store calls* lists the free helpers and same-class methods called directly. `+Np` means N calls to generic primitives (`sqlite_error`, `bind_text`, `required_text`, `to_milliseconds`, …), which are not listed. `†` marks a callee that is SHARED-HELPER or on the other side. Member calls such as `statement::prepare` and `writer_transaction::begin` are not in the graph; see the infra table. Every method of a repository class takes that class's side.

### 1.0 Shared infrastructure (hand-checked)

| definition | lines | used by | class |
|---|---|---|---|
| `struct loaded_migration/migration_pair/applied_migration` | 22–43 | migrator only | ENGINE |
| `class statement` (`~statement`, `prepare`, `get`) | 132–154 | every repository on both sides, and the helpers [verified: grep `statement `] | SHARED-INFRA |
| `struct database::impl` (`sqlite3* connection`, `path`) | 1356–1365 | every repository reads `_database->_impl->connection` via `friend` (store.cppm:70-90) | SHARED-INFRA |
| `class writer_transaction` (ctor, dtor→`rollback`, `begin`, `commit`) | 1369–1408 | ENGINE: bundle, interaction, run_control. CENTURION: agent_turn, artifact, console, model_registry, rpc_audit, rpc_request, tool_call, tool_registry, workspace. workflow and activity use raw `BEGIN IMMEDIATE` through `execute_sql` instead [verified: script grep] | SHARED-INFRA |
| `class snapshot_transaction` | 7330–7367 | model_registry_repository only [verified] | CENTURION (generic) |
| `struct ledger_admission` | 9757–9761 | ledger helpers (X10) | SHARED |
| `struct control_tree_entry` | 10226–10229 | run_control | ENGINE |
| `database_connection_factory` (inline in store.cppm:147-178) | – | daemon | ENGINE |

### 1.1 Repository methods

#### `database` — ENGINE (5 definitions, lines 2777–2839)

| method | lines | reads | writes | store calls |
|---|---|---|---|---|
| database | 2777–2778 | - | - | - |
| open | 2784–2819 | - | - | configure_journal, database +2p |
| is_open | 2821–2823 | - | - | - |
| path | 2825–2828 | - | - | - |
| close | 2830–2839 | - | - | is_open +1p |

#### `migrator` — ENGINE (6 definitions, lines 2841–3021)

| method | lines | reads | writes | store calls |
|---|---|---|---|---|
| migrator | 2841–2842 | - | - | - |
| load | 2848–2932 | - | - | migration_filename, migrator, read_file |
| run | 2934–2960 | - | - | apply_one, ensure_migrations_table, read_applied, validate_applied |
| revert | 2962–2989 | - | - | ensure_migrations_table, find_migration, read_applied, revert_one, validate_applied |
| status | 2991–3016 | - | - | ensure_migrations_table, read_applied, validate_applied |
| source | 3018–3021 | - | - | - |

#### `workflow_repository` — ENGINE (12 definitions, lines 3023–16644)

| method | lines | reads | writes | store calls |
|---|---|---|---|---|
| workflow_repository | 3023–3025 | - | - | - |
| insert_definition | 3027–3094 | - | workflow_definitions | origin_name +6p |
| definition | 3096–3134 | workflow_definitions | - | read_definition_row +2p |
| definitions_page | 3136–3239 | workflow_definitions | - | read_definition_summary_row +4p |
| create_run | 3241–3715 | - | bundle_run_admissions, **rpc_requests**, workflow_runs | bounded_default_admission_snapshots†, definition, initial_run_projection†, insert_event†, insert_run_resource_budget†, run +10p |
| transition_run | 3717–3874 | - | workflow_runs | insert_event†, is_terminal†, run, status_name, transition_allowed +8p |
| append_run_event | 3876–3961 | - | - | insert_event†, is_terminal†, run +3p |
| run | 3963–3998 | workflow_runs | - | read_run_row† +2p |
| non_terminal_runs | 4000–4036 | workflow_runs | - | read_run_row† +1p |
| runnable_runs | 4038–4074 | workflow_runs | - | read_run_row† +1p |
| events | 4076–4120 | workflow_events | - | read_event_row +3p |
| clear_event_hook | 16641–16644 | - | - | - |

#### `activity_repository` — ENGINE (26 definitions, lines 4122–16649)

| method | lines | reads | writes | store calls |
|---|---|---|---|---|
| activity_repository | 4122–4124 | - | - | - |
| find | 4126–4160 | activities | - | read_activity_row† +2p |
| attempts | 4162–4198 | activity_attempts | - | read_attempt_row +2p |
| timers | 4200–4234 | durable_timers | - | read_timer_row +2p |
| schedule | 4236–4445 | - | activities, workflow_runs | effect_name, find, insert_event†, read_activity_row†, validate_canonical_json_value +9p |
| record_contract | 4472–4585 | - | activity_contracts | effect_name, read_contract_row, validate_contract +7p |
| find_contract | 4587–4611 | - | - | read_contract_row +2p |
| unavailable_contracts | 4613–4660 | activities, activity_contracts | - | contract_id_array, read_contract_row +2p |
| claim_next | 4662–4950 | run_resource_budgets, workflow_runs | activities, activity_attempt_resource_reservations, activity_attempts | activity_status_name†, attempts, contract_id_array, find, read_activity_row†, resource_reservation +8p |
| heartbeat | 4952–5040 | - | activities, activity_attempts | find +6p |
| record_dispatch | 5042–5129 | activities | activity_attempts | dispatch_name +6p |
| complete | 5131–5437 | workflow_events | activities, activity_attempt_resource_reservations, activity_attempts, run_resource_budgets, workflow_runs | find, insert_event†, validate_canonical_json_value +7p |
| fail | 5439–5797 | - | activities, activity_attempt_resource_reservations, activity_attempts, durable_timers, run_resource_budgets, workflow_runs | activity_status_name†, find, insert_event†, parse_dispatch, status_name +9p |
| cancel | 5799–6021 | - | activities, activity_attempt_resource_reservations, activity_attempts, durable_timers, workflow_runs | activity_status_name†, find, insert_event† +6p |
| fire_due_timers | 6023–6122 | workflow_runs | activities, durable_timers | read_timer_row +5p |
| resource_budget | 6124–6171 | run_resource_budgets | - | +4p |
| reconcile_resource | 6173–6276 | - | activity_attempt_resource_reservations, run_resource_budgets | validate_canonical_json_value +5p |
| resource_reservation | 6278–6311 | activity_attempt_resource_reservations | - | +3p |
| publish_effect_record | 6466–6714 | activities | activity_effect_records | effect_record_disposition_name, effect_record_kind_name, parse_activity_status†, read_effect_record_row, validate_effect_record +8p |
| effect_records | 6716–6732 | - | - | read_effect_records +1p |
| attempt_effect_records | 6734–6750 | - | - | read_effect_records +1p |
| reclaimable_staged_objects | 6752–6794 | activity_effect_records | - | contract_id_array +3p |
| recover_expired | 6796–7007 | activity_effect_records | activities, activity_attempt_resource_reservations, activity_attempts | activity_status_name†, parse_dispatch, read_activity_row† +7p |
| activities_requiring_reconciliation | 7009–7057 | activities | - | read_activity_row† +2p |
| accept_reconciled_outcome | 7059–7326 | activity_effect_records | activities, activity_attempt_resource_reservations, run_resource_budgets, workflow_runs | find, insert_event†, validate_canonical_json_value +7p |
| clear_event_hook | 16646–16649 | - | - | - |

#### `run_control_repository` — ENGINE (6 definitions, lines 10467–11098)

| method | lines | reads | writes | store calls |
|---|---|---|---|---|
| run_control_repository | 10467–10469 | - | - | - |
| control | 10471–10939 | workflow_events | activities, activity_attempts, durable_timers, interactions, workflow_runs | admit_ledger†, append_interaction_event, authorized_control_target, complete_ledger†, control_response_type, fail_ledger†, find_interaction, insert_event†, is_terminal†, load_control_tree, replay_control_outcome, store_control_outcome +6p |
| quiesce | 10941–11035 | activities | workflow_runs | insert_event†, load_control_tree +4p |
| probe | 11037–11050 | workflow_runs | - | +1p |
| controlled_runs | 11052–11093 | workflow_runs | - | read_run_row† +1p |
| clear_event_hook | 11095–11098 | - | - | - |

#### `interaction_repository` — ENGINE (8 definitions, lines 11324–11894)

| method | lines | reads | writes | store calls |
|---|---|---|---|---|
| interaction_repository | 11324–11326 | - | - | - |
| admit | 11328–11403 | interactions | workflow_runs | append_interaction_event, get, insert_interaction, read_interaction_row, same_interaction_command, validate_interaction_spec +3p |
| get | 11405–11409 | - | - | find_interaction |
| page | 11411–11538 | **console_run_links**, **console_sessions**, interactions | - | get, interaction_status_name, parse_interaction_status, parse_interaction_type +7p |
| answer | 11540–11696 | **rpc_requests** | interactions, workflow_runs | admit_ledger†, append_interaction_event, authorized_interaction, complete_ledger†, fail_ledger†, get, validate_interaction_answer +5p |
| expire_due | 11698–11805 | - | interactions, workflow_runs | append_interaction_event, find_interaction, get, is_terminal† +5p |
| pending_for_recovery | 11807–11889 | interactions, workflow_events | - | get, interaction_type_name, is_terminal†, read_interaction_row +4p |
| clear_event_hook | 11891–11894 | - | - | - |

#### `bundle_repository` — ENGINE (13 definitions, lines 20408–21086)

| method | lines | reads | writes | store calls |
|---|---|---|---|---|
| bundle_repository | 20408–20409 | - | - | - |
| install | 20411–20621 | - | workflow_bundle_lifecycle, workflow_bundles | canonical_principals_json, insert_bundle_definition, is_lowercase_sha256, read_bundle_row, read_definition_by_id, read_definition_by_name, same_definition_content +8p |
| find | 20623–20658 | workflow_bundles | - | read_bundle_row +3p |
| find_by_id | 20660–20685 | workflow_bundles | - | read_bundle_row +2p |
| authorized_bundles | 20687–20759 | workflow_bundle_lifecycle, workflow_bundles | - | parse_admission_state, read_bundle_row +3p |
| admission_state | 20761–20767 | - | - | read_admission_state |
| published | 20769–20804 | workflow_bundle_lifecycle, workflow_bundles | - | read_bundle_row +2p |
| publish | 20806–20879 | - | workflow_bundle_lifecycle | read_admission_state, read_bundle_by_selector, write_admission_state +4p |
| retire | 20881–20924 | - | - | read_admission_state, read_bundle_by_selector, write_admission_state +1p |
| uninstall | 20926–20962 | - | workflow_bundle_lifecycle | +3p |
| fail_request | 20964–20988 | - | - | admit_ledger†, fail_ledger† |
| replay_start | 20990–21047 | **rpc_requests** | - | +4p |
| admission | 21049–21086 | bundle_run_admissions | - | +4p |

#### `console_repository` — CENTURION (36 definitions, lines 11896–16639)

| method | lines | reads | writes | store calls |
|---|---|---|---|---|
| console_repository | 11896–11897 | - | - | - |
| session | 11899–11905 | - | - | find_console_session |
| turn_for_entry | 11907–11936 | **console_turns** | - | read_console_turn_row +2p |
| run_links_for_entry | 11938–11986 | **console_run_links**, **console_turns** | - | +4p |
| linked_run | 11988–12022 | **console_run_links**, **console_sessions**, workflow_runs | - | read_console_linked_run_row +2p |
| authorizes_workspace | 12024–12068 | **console_run_links**, **console_session_workspaces**, **console_sessions**, **workspaces** | - | +2p |
| run_lineage | 12070–12097 | **console_run_links**, **console_sessions** | - | +2p |
| linked_runs_page | 12099–12174 | **console_run_links**, **console_sessions**, workflow_runs | - | read_console_linked_run_row +2p |
| create_session | 12176–12265 | - | **console_model_selections**, **console_sessions** | admit_ledger†, complete_ledger†, find_console_session +4p |
| sessions | 12267–12298 | **console_sessions** | - | read_console_session_row +2p |
| sessions_page | 12300–12343 | **console_sessions** | - | read_console_session_row +2p |
| close_session | 12345–12440 | **console_turns** | **console_session_workspaces**, **console_sessions** | admit_ledger†, complete_ledger†, find_console_session +4p |
| append_entry | 12442–12472 | - | - | find_console_session, insert_console_entry |
| entry | 12474–12490 | - | - | find_console_entry, find_console_session |
| link_run | 12492–12574 | - | **console_run_links** | console_relationship_name, find_console_session +6p |
| admit_turn | 12576–12796 | **console_model_selections**, **model_route_generations** | **console_run_links**, **console_turn_route_candidates**, **console_turn_routing_snapshots**, **console_turns** | admit_ledger†, complete_ledger†, console_turn_route_candidate_set_digest, find_console_session, find_console_turn, insert_console_entry, insert_root_run +5p |
| replay_turn | 12798–12867 | **rpc_requests** | - | find_console_turn +4p |
| admit_noop | 12869–12904 | - | - | admit_ledger†, complete_ledger†, find_console_session |
| fail_request | 12906–12930 | - | - | admit_ledger†, fail_ledger† |
| admit_workflow | 12932–13014 | - | **console_run_links** | admit_ledger†, complete_ledger†, find_console_session, insert_console_entry, insert_root_run, workflow_admission_result +3p |
| admit_command | 13016–13093 | **console_entries** | - | admit_ledger†, complete_ledger†, find_console_entry, find_console_session, insert_console_entry, read_console_entry_row +1p |
| replay_command | 13095–13169 | **console_entries**, **rpc_requests** | - | find_console_entry, read_console_entry_row +4p |
| commit_response | 13171–13280 | **console_entries**, workflow_runs | **console_turns** | find_console_turn, insert_console_entry, is_terminal†, parse_status† +4p |
| commit_activity_response | 13282–13467 | activities, **agent_sessions**, **model_attempts**, **model_effects**, workflow_runs | **console_turns** | find_console_entry, find_console_turn, insert_console_entry, is_terminal†, parse_status† +5p |
| commit_terminal | 13469–13580 | workflow_runs | **console_turns** | console_turn_status_name, find_console_turn, insert_console_entry, parse_status† +5p |
| watch_page | 13582–13643 | **console_entries** | - | find_console_session, read_console_entry_row +3p |
| reconcile | 13645–13819 | **console_entries**, workflow_runs | **console_turns** | commit_terminal, console_turn_status_name, find_console_entry, parse_status†, read_console_turn_row +4p |
| prepare_agent_context | 14090–14480 | activities, **console_entries**, **console_run_links**, **console_sessions**, **console_turns**, workflow_definitions, workflow_runs | **agent_context_snapshot_entries**, **agent_context_snapshots** | console_entry_kind_name, context_snapshot_manifest, estimated_context_tokens, load_agent_context_snapshot, read_console_entry_row, rehydrate_agent_context, render_context +6p |
| agent_context_ready | 14482–14499 | **agent_context_snapshot_entries**, **agent_context_snapshots** | - | +1p |
| start_agent_session | 15651–15696 | **agent_context_snapshots** | **agent_sessions** | select_agent_session +3p |
| admit_agent_session | 15698–15943 | **agent_context_snapshots**, **artifacts**, **console_session_workspaces**, **console_sessions**, **tool_calls**, workflow_definitions, workflow_runs, **workspace_grants**, **workspaces** | - | agent_context_kind_name, agent_turn_checkpoint_source_digest, freeze_tool_snapshot_row, json_string_array, load_agent_context_snapshot, read_agent_tool_snapshot, reconciled_workspace_read_definition, select_agent_session, start_agent_session, tool_json_string†, valid_sha256, valid_tool_limits, validate_canonical_json† +4p |
| start_model_attempt | 15945–16055 | **agent_sessions** | **model_attempts**, **model_effects** | model_routing_reason_name, select_model_attempt +4p |
| finish_model_attempt | 16057–16285 | **agent_sessions** | activities, **model_attempts**, **model_effects**, **model_usage** | model_attempt_status_name, model_effect_kind_name, select_model_attempt +7p |
| finish_agent_session | 16287–16330 | **model_attempts** | **agent_sessions** | agent_session_status_name, select_agent_session +3p |
| inspect_agent_execution | 16332–16462 | activities, **agent_turns**, **model_attempts**, **model_effects**, **model_usage**, workflow_definitions, workflow_runs | - | read_model_attempt_row, read_model_effect_row, select_agent_session, select_agent_turn +5p |
| inspect_chat_lineage | 16464–16639 | activities, **console_sessions**, **console_turns**, **model_attempts**, **model_effects**, **model_usage** | - | activity_status_name†, entry, load_agent_context_snapshot, read_activity_row†, read_console_turn_row, read_model_attempt_row, read_model_effect_row, select_agent_session +4p |

#### `model_registry_repository` — CENTURION (26 definitions, lines 15123–17599)

| method | lines | reads | writes | store calls |
|---|---|---|---|---|
| model_registry_repository | 15123–15125 | - | - | - |
| notify_catalog_revision | 15127–15135 | - | - | - |
| reconcile | 15137–15250 | - | **model_registry_entries** | append_catalog_revision, insert_registry_entry, notify_catalog_revision +7p |
| registry_entries | 15252–15317 | **model_registry_entries**, **tool_calls** | - | parse_capability_review +5p |
| replay_refresh | 15319–15365 | **rpc_requests** | - | find_discovery_snapshot +4p |
| record_failed_refresh | 15367–15372 | - | - | record_failed_refresh_impl |
| record_failed_refresh | 15374–15378 | - | - | record_failed_refresh_impl |
| record_failed_refresh_impl | 15380–15429 | - | **model_route_generations** | admit_ledger†, append_catalog_revision, complete_ledger†, find_discovery_snapshot, insert_discovery_snapshot, latest_registry_generation, notify_catalog_revision +1p |
| activate_refresh | 15431–15436 | - | - | activate_refresh_impl |
| activate_refresh | 15438–15441 | - | - | activate_refresh_impl |
| activate_refresh_impl | 15443–15570 | - | **model_discovery_entries**, **model_qualified_routes**, **model_route_generations** | admit_ledger†, append_catalog_revision, complete_ledger†, find_discovery_snapshot, insert_discovery_snapshot, notify_catalog_revision, qualification_status_name +6p |
| active_generation | 15572–15592 | **model_route_generations** | - | read_generation +1p |
| generation_for_snapshot | 15594–15619 | **model_route_generations** | - | read_generation +3p |
| qualified_routes | 15621–15649 | **model_qualified_routes** | - | +2p |
| current_console_selection | 16809–16819 | - | - | find_console_model_selection |
| select_console_model | 16821–16939 | **console_sessions**, **model_registry_entries** | **console_model_selections** | admit_ledger†, complete_ledger†, fail_ledger†, find_console_model_selection +6p |
| compatible_routes | 16941–16996 | **model_qualified_routes**, **model_registry_entries**, **model_route_generations**, **tool_calls** | - | +2p |
| create_turn_routing_snapshot | 17018–17103 | **model_route_generations** | **console_turn_route_candidates**, **console_turn_routing_snapshots** | console_turn_route_candidate_set_digest +4p |
| turn_routing_snapshot | 17105–17165 | **console_turn_route_candidates**, **console_turn_routing_snapshots** | - | console_turn_route_candidate_set_digest +4p |
| catalog | 17167–17409 | **model_catalog_revisions**, **model_discovery_entries**, **model_qualified_routes**, **model_registry_entries**, **model_route_generations** | - | catalog_page_token, catalog_revision_source_name, catalog_state_name, parse_capability_review, parse_catalog_page_token +4p |
| explain_model | 17411–17424 | - | - | catalog |
| explain_model | 17426–17509 | **console_model_selections**, **console_sessions**, **console_turn_route_candidates**, **console_turn_routing_snapshots**, **console_turns** | - | explain_model +4p |
| catalog_revisions_after | 17511–17542 | **model_catalog_revisions** | - | +3p |
| latest_catalog_revision_sequence | 17544–17557 | **model_catalog_revisions** | - | +1p |
| catalog_revision_for_snapshot | 17559–17594 | **model_catalog_revisions** | - | +6p |
| clear_catalog_revision_hook | 17596–17599 | - | - | - |

#### `workspace_repository` — CENTURION (9 definitions, lines 7515–7994)

| method | lines | reads | writes | store calls |
|---|---|---|---|---|
| workspace_repository | 7515–7516 | - | - | - |
| probe_registry | 7555–7573 | **workspace_grants**, **workspaces** | - | probe_schema, qualified_workspace_columns |
| probe_selection | 7575–7582 | **console_session_workspaces** | - | probe_schema |
| register_root | 7584–7736 | - | **workspace_grants**, **workspaces** | find_authorized_workspace, get, read_workspace_grant_row, read_workspace_row, workspace_mount_mode_name, workspace_registration_mode_name +5p |
| get | 7738–7743 | - | - | find_authorized_workspace |
| list | 7745–7776 | **workspace_grants**, **workspaces** | - | get, read_workspace_row +2p |
| select | 7778–7887 | **console_sessions**, **workspace_grants**, **workspaces** | **console_session_workspaces** | get, read_workspace_selection_row +5p |
| release_selection | 7889–7934 | **console_sessions** | **console_session_workspaces** | get, read_workspace_selection_row +4p |
| transition | 7936–7994 | - | **workspace_grants**, **workspaces** | find_authorized_workspace, get, workspace_status_name +4p |

#### `tool_registry_repository` — CENTURION (4 definitions, lines 8360–8447)

| method | lines | reads | writes | store calls |
|---|---|---|---|---|
| tool_registry_repository | 8360–8361 | - | - | - |
| definition | 8363–8385 | **tool_definitions** | - | read_tool_definition_row +2p |
| reconcile | 8387–8440 | - | **tool_definitions** | compiled_workspace_read_file_definition, definition, same_tool_definition, tool_definition_manifest, tool_effect_class_name, tool_limits_json +4p |
| snapshot_for_session | 8442–8447 | - | - | read_agent_tool_snapshot |

#### `tool_call_repository` — CENTURION (13 definitions, lines 8808–9588)

| method | lines | reads | writes | store calls |
|---|---|---|---|---|
| tool_call_repository | 8808–8809 | - | - | - |
| get | 8811–8815 | - | - | read_tool_call |
| for_session | 8817–8841 | **tool_calls** | - | get, read_tool_call_row +2p |
| admit | 8843–9000 | **agent_tool_snapshot_entries**, **agent_tool_snapshots**, **model_attempts**, **tool_definitions**, **workspace_grants**, **workspaces** | **tool_calls** | canonical_workspace_read_arguments, get, parse_tool_limits, read_tool_call +8p |
| admit_batch | 9002–9178 | **agent_tool_snapshot_entries**, **agent_tool_snapshots**, **agent_turn_checkpoints**, **agent_turns**, **model_attempts**, **tool_definitions**, workflow_runs, **workspace_grants**, **workspaces** | **tool_calls** | canonical_workspace_read_arguments, get, parse_tool_limits, read_tool_call +8p |
| mark_pending | 9180–9205 | **agent_turns**, workflow_runs | **tool_calls** | get, require_updated_tool_call +2p |
| record_dispatch | 9207–9316 | **agent_context_snapshots**, **agent_sessions**, **agent_tool_snapshots**, **agent_turns**, **console_sessions**, workflow_runs, **workspace_grants**, **workspaces** | **tool_call_attempts**, **tool_calls** | get, read_tool_call_attempt +7p |
| fence_generation | 9318–9359 | - | **tool_call_attempts**, **tool_calls** | get, require_updated_tool_call +3p |
| succeed | 9361–9423 | **agent_turns**, workflow_runs | **tool_call_attempts**, **tool_calls** | get, require_updated_tool_call, tool_call_limits +4p |
| fail | 9425–9503 | **agent_turns**, workflow_runs | **tool_call_attempts**, **tool_calls** | get, require_updated_tool_call, tool_call_attempt_outcome_name, tool_call_attempt_state_name +5p |
| attempts | 9505–9529 | **tool_call_attempts** | - | get, read_tool_call_attempt_row +2p |
| advance_retention | 9531–9568 | **agent_sessions**, workflow_runs | **tool_calls** | get, require_updated_tool_call, tool_call_retention_name +2p |
| set_audit_hold | 9570–9588 | - | **tool_calls** | get, require_updated_tool_call +3p |

#### `agent_turn_repository` — CENTURION (10 definitions, lines 1411–2770)

| method | lines | reads | writes | store calls |
|---|---|---|---|---|
| agent_turn_repository | 1411–1412 | - | - | - |
| admit | 1414–1555 | **agent_sessions** | **agent_turn_checkpoints**, **agent_turns** | json_string_array, select_agent_turn, select_agent_turn_checkpoint, valid_sha256, validate_canonical_json†, validate_checkpoint, validate_checkpoint_authority +7p |
| append_checkpoint | 1557–1677 | workflow_runs | **agent_turn_checkpoints**, **agent_turns** | agent_turn_checkpoint_kind_name, is_terminal_agent_turn_status, json_string_array, select_agent_turn, select_agent_turn_checkpoint, validate_checkpoint, validate_checkpoint_authority, validate_checkpoint_predecessor, verify_live_turn_fence +4p |
| freeze_model_attempt | 1679–1893 | **agent_sessions**, **agent_turn_checkpoints**, **agent_turns**, workflow_runs | **model_attempt_adapter_snapshots**, **model_attempts** | model_routing_reason_name, select_frozen_model_attempt, valid_sha256, validate_canonical_json†, verify_live_turn_fence +7p |
| dispatch_frozen_model_attempt | 1895–1979 | - | **model_attempts**, **model_effects** | select_frozen_model_attempt, verify_live_turn_fence +8p |
| transition | 1981–2018 | workflow_runs | **agent_turns** | agent_turn_status_name, legal_agent_turn_transition, select_agent_turn +4p |
| commit_terminal | 2020–2141 | activities, **agent_context_snapshots**, **agent_sessions**, **console_entries**, **console_turns**, workflow_runs | **agent_turns** | agent_turn_status_name, is_terminal_agent_turn_status, select_agent_turn, valid_sha256, verify_live_turn_fence +6p |
| inspect | 2143–2220 | **agent_context_snapshots**, **agent_sessions**, **agent_turn_checkpoints**, **agent_turns**, **console_sessions**, **model_attempts** | - | read_agent_turn_checkpoint_row, select_agent_turn, select_frozen_model_attempt +4p |
| compile_tool_results | 2222–2405 | **agent_context_snapshots**, **agent_sessions**, **agent_turns**, **console_sessions**, **model_attempts**, **model_usage**, **tool_calls**, workflow_runs | - | agent_turn_checkpoint_source_digest, checkpoint_source_manifest, select_agent_turn, select_agent_turn_checkpoint, tool_json_string†, validate_canonical_json†, validate_checkpoint +5p |
| compile_handoff | 2407–2770 | **agent_context_snapshots**, **agent_sessions**, **agent_turn_checkpoints**, **agent_turns**, **artifacts**, **console_entries**, **console_sessions**, **console_turns**, **model_attempt_adapter_snapshots**, **model_attempts**, **model_usage**, **rpc_requests**, **tool_calls** | - | agent_turn_checkpoint_source_digest, checkpoint_source_manifest, is_terminal_agent_turn_status, load_agent_context_snapshot, rehydrate_agent_context, select_agent_turn, select_agent_turn_checkpoint, tool_json_string†, valid_sha256, validate_canonical_json†, validate_checkpoint +7p |

#### `rpc_request_repository` — CENTURION (2 definitions, lines 9918–9977)

| method | lines | reads | writes | store calls |
|---|---|---|---|---|
| rpc_request_repository | 9918–9919 | - | - | - |
| execute | 9921–9977 | - | - | admit_ledger†, complete_ledger†, fail_ledger† +1p |

#### `rpc_audit_repository` — CENTURION (3 definitions, lines 20011–20094)

| method | lines | reads | writes | store calls |
|---|---|---|---|---|
| rpc_audit_repository | 20011–20012 | - | - | - |
| record | 20014–20070 | - | **rpc_audit_entries** | rpc_audit_authorization_text, rpc_audit_cancellation_text, rpc_audit_deadline_text, rpc_audit_stream_termination_text, rpc_audit_transport_text +5p |
| entries | 20072–20094 | **rpc_audit_entries** | - | read_rpc_audit_row +1p |

#### `artifact_repository` — CENTURION (12 definitions, lines 19296–19836)

| method | lines | reads | writes | store calls |
|---|---|---|---|---|
| artifact_repository | 19296–19297 | - | - | - |
| begin_upload | 19299–19371 | - | **artifact_uploads** | admit_ledger†, artifact_kind_text, complete_ledger†, read_artifact_upload_by_id +5p |
| linked_upload | 19373–19408 | **artifact_uploads**, **console_run_links**, **console_sessions** | - | read_artifact_upload_row +2p |
| advance_offset | 19410–19449 | - | **artifact_uploads** | read_artifact_upload_by_id +5p |
| begin_committing | 19451–19503 | - | **artifact_uploads** | read_artifact_upload_by_id +5p |
| publish | 19505–19574 | - | **artifact_uploads**, **artifacts** | artifact_kind_text, read_artifact_upload_by_id +6p |
| abort_upload | 19576–19624 | - | **artifact_uploads** | read_artifact_upload_by_id +5p |
| pending_uploads | 19626–19650 | **artifact_uploads** | - | read_artifact_upload_row +1p |
| fail_upload | 19652–19687 | - | **artifact_uploads** | read_artifact_upload_by_id +5p |
| expire_staging | 19689–19728 | - | **artifact_uploads** | read_artifact_upload_by_id +5p |
| linked_artifact | 19730–19763 | **artifacts**, **console_run_links**, **console_sessions** | - | read_artifact_record_row +2p |
| linked_artifacts_page | 19765–19836 | **artifacts**, **console_run_links**, **console_sessions** | - | artifact_kind_text, read_artifact_record_row +2p |

### 1.2 Free helpers (anonymous-namespace and file-scope)

Each helper's side is the set of repository classes that reach it transitively. Callers are listed in full when there are 14 or fewer, otherwise as counts per side. `roots` lists the repositories that reach the helper.

#### SHARED-HELPER helpers (35)

| helper | lines | reads | writes | direct callers (by side) | reaching repositories |
|---|---|---|---|---|---|
| sqlite_error | 45–48 | - | - | CENTURION: 96; ENGINE: 67; SHARED-HELPER: 9; SHARED-INFRA: 1 (173 direct) | activity, agent_turn, artifact, bundle, console, database, interaction, migrator, model_registry, rpc_audit, rpc_request, run_control, tool_call, tool_registry, workflow, workspace |
| execute_sql | 50–61 | - | - | CENTURION: 5; ENGINE: 22; SHARED-INFRA: 6 (33 direct) | activity, agent_turn, bundle, database, migrator, model_registry, rpc_request, workflow |
| is_lower_hex | 63–65 | - | - | SHARED-HELPER: is_canonical_uuid_v7 | agent_turn, artifact, bundle, console, interaction, model_registry, rpc_request, run_control, tool_call, workflow |
| is_canonical_uuid_v7 | 67–81 | - | - | CENTURION: 27; ENGINE: 4; SHARED-HELPER: 1 (32 direct) | agent_turn, artifact, bundle, console, interaction, model_registry, rpc_request, run_control, tool_call, workflow |
| rollback | 128–130 | - | - | ENGINE: 19; SHARED-INFRA: 2 (21 direct) | activity, bundle, migrator, workflow |
| constraint_error | 355–369 | - | - | CENTURION: 47; ENGINE: 17; SHARED-HELPER: 2 (66 direct) | activity, agent_turn, artifact, bundle, console, interaction, model_registry, rpc_audit, rpc_request, run_control, tool_call, tool_registry, workflow, workspace |
| bind_text | 371–377 | - | - | CENTURION: 116; ENGINE: 62; SHARED-HELPER: 10 (188 direct) | activity, agent_turn, artifact, bundle, console, interaction, model_registry, rpc_audit, rpc_request, run_control, tool_call, tool_registry, workflow, workspace |
| bind_optional_text | 379–388 | - | - | CENTURION: 16; ENGINE: 8; SHARED-HELPER: 1 (25 direct) | activity, agent_turn, artifact, bundle, console, interaction, model_registry, rpc_audit, run_control, tool_call, workflow, workspace |
| sqlite_integer | 390–395 | - | - | CENTURION: 8; ENGINE: 30; SHARED-HELPER: 1 (39 direct) | activity, artifact, bundle, console, interaction, run_control, workflow |
| insert_run_resource_budget | 402–431 | workflow_runs | run_resource_budgets | CENTURION: insert_root_run; ENGINE: workflow_repo::create_run | console, workflow |
| to_milliseconds | 433–435 | - | - | CENTURION: 52; ENGINE: 32; SHARED-HELPER: 5 (89 direct) | activity, agent_turn, artifact, bundle, console, interaction, model_registry, rpc_audit, rpc_request, run_control, tool_call, tool_registry, workflow, workspace |
| bind_optional_timestamp | 437–444 | - | - | CENTURION: agent_turn_repo::admit, insert_discovery_snapshot, insert_registry_entry, model_registry_repo::activate_refresh_impl, model_registry_repo::reconcile; ENGINE: activity_repo::fail, activity_repo::schedule, store_control_outcome | activity, agent_turn, model_registry, run_control |
| from_milliseconds | 446–448 | - | - | CENTURION: 35; ENGINE: 12; SHARED-HELPER: 3 (50 direct) | activity, agent_turn, artifact, bundle, console, interaction, model_registry, run_control, tool_call, tool_registry, workflow, workspace |
| required_text | 450–456 | - | - | CENTURION: 69; ENGINE: 29; SHARED-HELPER: 5 (103 direct) | activity, agent_turn, artifact, bundle, console, interaction, model_registry, rpc_request, run_control, tool_call, tool_registry, workflow, workspace |
| optional_text | 458–467 | - | - | CENTURION: 27; ENGINE: 9; SHARED-HELPER: 2 (38 direct) | activity, agent_turn, artifact, bundle, console, interaction, model_registry, run_control, tool_call, workflow, workspace |
| parse_status | 529–549 | - | - | CENTURION: console_repo::commit_activity_response, console_repo::commit_response, console_repo::commit_terminal, console_repo::reconcile, read_console_linked_run_row; SHARED-HELPER: read_run_row | console, run_control, workflow |
| parse_control_intent | 555–561 | - | - | SHARED-HELPER: read_run_row | console, run_control, workflow |
| is_terminal | 563–566 | - | - | CENTURION: console_repo::commit_activity_response, console_repo::commit_response; ENGINE: interaction_repo::expire_due, interaction_repo::pending_for_recovery, run_control_repo::control, transition_allowed, workflow_repo::append_run_event, workflow_repo::transition_run | console, interaction, run_control, workflow |
| read_run_row | 659–714 | workflow_runs | - | ENGINE: load_control_tree, replay_control_outcome, run_control_repo::controlled_runs, workflow_repo::non_terminal_runs, workflow_repo::run, workflow_repo::runnable_runs; SHARED-HELPER: initial_run_projection | console, run_control, workflow |
| initial_run_projection | 747–775 | workflow_runs | - | CENTURION: workflow_admission_result; ENGINE: workflow_repo::create_run | console, workflow |
| valid_utf8 | 854–889 | - | - | CENTURION: agent_turn_repo::dispatch_frozen_model_attempt, agent_turn_repo::freeze_model_attempt, canonical_workspace_read_arguments; ENGINE: validate_interaction_answer, validate_interaction_spec; SHARED-HELPER: valid_bounded_json | activity, agent_turn, console, interaction, tool_call, workflow |
| insert_event | 954–1009 | - | workflow_events | CENTURION: insert_root_run; ENGINE: activity_repo::accept_reconciled_outcome, activity_repo::cancel, activity_repo::complete, activity_repo::fail, activity_repo::schedule, append_interaction_event, run_control_repo::control, run_control_repo::quiesce, workflow_repo::append_run_event, workflow_repo::create_run, workflow_repo::transition_run | activity, console, interaction, run_control, workflow |
| parse_effect | 1027–1040 | - | - | ENGINE: read_contract_row; SHARED-HELPER: read_activity_row | activity, console |
| activity_status_name | 1042–1064 | - | - | CENTURION: console_repo::inspect_chat_lineage; ENGINE: activity_repo::cancel, activity_repo::claim_next, activity_repo::fail, activity_repo::recover_expired | activity, console |
| parse_activity_status | 1066–1083 | - | - | ENGINE: activity_repo::publish_effect_record; SHARED-HELPER: read_activity_row | activity, console |
| column_timestamp | 1141–1144 | - | - | CENTURION: 14; ENGINE: 2; SHARED-HELPER: 1 (17 direct) | activity, agent_turn, console, model_registry, tool_call, workspace |
| read_activity_row | 1146–1198 | activities | - | CENTURION: console_repo::inspect_chat_lineage; ENGINE: activity_repo::activities_requiring_reconciliation, activity_repo::claim_next, activity_repo::find, activity_repo::recover_expired, activity_repo::schedule | activity, console |
| tool_json_string | 8546–8587 | - | - | CENTURION: agent_turn_repo::compile_handoff, agent_turn_repo::compile_tool_results, canonical_workspace_read_arguments, console_repo::admit_agent_session, json_string_array; ENGINE: canonical_principals_json | agent_turn, bundle, console, tool_call |
| valid_bounded_json | 8616–8630 | - | - | CENTURION: agent_turn_repo::compile_handoff, tool_call_repo::admit, tool_call_repo::admit_batch, tool_call_repo::fail, tool_call_repo::record_dispatch, tool_call_repo::succeed; ENGINE: validate_canonical_json_value; SHARED-HELPER: validate_canonical_json | activity, agent_turn, console, tool_call, workflow |
| admit_ledger | 9763–9861 | - | **rpc_requests** | CENTURION: 12; ENGINE: 3 (15 direct) | artifact, bundle, console, interaction, model_registry, rpc_request, run_control |
| complete_ledger | 9863–9886 | - | **rpc_requests** | CENTURION: artifact_repo::begin_upload, console_repo::admit_command, console_repo::admit_noop, console_repo::admit_turn, console_repo::admit_workflow, console_repo::close_session, console_repo::create_session, model_registry_repo::activate_refresh_impl, model_registry_repo::record_failed_refresh_impl, model_registry_repo::select_console_model, rpc_request_repo::execute; ENGINE: interaction_repo::answer, run_control_repo::control | artifact, console, interaction, model_registry, rpc_request, run_control |
| fail_ledger | 9888–9914 | - | **rpc_requests** | CENTURION: console_repo::fail_request, model_registry_repo::select_console_model, rpc_request_repo::execute; ENGINE: bundle_repo::fail_request, interaction_repo::answer, run_control_repo::control | bundle, console, interaction, model_registry, rpc_request, run_control |
| validate_canonical_json | 17729–17747 | - | - | CENTURION: agent_turn_repo::admit, agent_turn_repo::compile_handoff, agent_turn_repo::compile_tool_results, agent_turn_repo::freeze_model_attempt, console_repo::admit_agent_session, select_frozen_model_attempt, validate_checkpoint, validate_checkpoint_authority; SHARED-HELPER: validate_admission_snapshots | agent_turn, console, workflow |
| bounded_default_admission_snapshots | 17750–17758 | - | - | CENTURION: insert_root_run; ENGINE: workflow_repo::create_run | console, workflow |
| validate_admission_snapshots | 17760–17822 | - | - | SHARED-HELPER: insert_run_resource_budget | console, workflow |

#### ENGINE helpers (70)

| helper | lines | reads | writes | direct callers (by side) | reaching repositories |
|---|---|---|---|---|---|
| read_file | 83–94 | - | - | ENGINE: migrator::load | migrator |
| migration_filename | 96–126 | - | - | ENGINE: migrator::load | migrator |
| configure_journal | 156–169 | - | - | ENGINE: database::open | database |
| ensure_migrations_table | 171–183 | _sqlx_migrations | - | ENGINE: migrator::revert, migrator::run, migrator::status | migrator |
| read_applied | 185–218 | _sqlx_migrations | - | ENGINE: migrator::revert, migrator::run, migrator::status | migrator |
| find_migration | 220–223 | - | - | ENGINE: migrator::revert, validate_applied | migrator |
| validate_applied | 225–243 | - | - | ENGINE: migrator::revert, migrator::run, migrator::status | migrator |
| bind_metadata | 245–265 | - | _sqlx_migrations | ENGINE: apply_one | migrator |
| update_execution_time | 267–279 | - | _sqlx_migrations | ENGINE: apply_one | migrator |
| finalize_migration_foreign_keys | 281–299 | - | - | ENGINE: apply_one, revert_one | migrator |
| apply_one | 301–324 | - | - | ENGINE: migrator::run | migrator |
| revert_one | 326–353 | - | _sqlx_migrations | ENGINE: migrator::revert | migrator |
| origin_name | 469–481 | - | - | ENGINE: insert_bundle_definition, workflow_repo::insert_definition | bundle, workflow |
| parse_origin | 483–497 | - | - | ENGINE: read_definition_row, read_definition_summary_row | bundle, workflow |
| status_name | 499–527 | - | - | ENGINE: activity_repo::fail, store_control_outcome, workflow_repo::transition_run | activity, run_control, workflow |
| control_intent_name | 551–553 | - | - | ENGINE: store_control_outcome | run_control |
| transition_allowed | 568–597 | - | - | ENGINE: workflow_repo::transition_run | workflow |
| read_definition_row | 599–631 | workflow_definitions | - | ENGINE: read_definition_by_id, read_definition_by_name, workflow_repo::definition | bundle, workflow |
| read_definition_summary_row | 633–657 | workflow_definitions | - | ENGINE: workflow_repo::definitions_page | workflow |
| read_event_row | 777–799 | workflow_events | - | ENGINE: workflow_repo::events | workflow |
| interaction_type_name | 806–816 | - | - | ENGINE: insert_interaction, interaction_event_payload, interaction_repo::pending_for_recovery, validate_interaction_spec | interaction, run_control |
| parse_interaction_type | 818–826 | - | - | ENGINE: interaction_repo::page, read_interaction_row | interaction, run_control |
| interaction_status_name | 828–840 | - | - | ENGINE: interaction_repo::page | interaction |
| parse_interaction_status | 842–852 | - | - | ENGINE: interaction_repo::page, read_interaction_row | interaction, run_control |
| read_interaction_row | 891–934 | interactions | - | ENGINE: authorized_interaction, find_interaction, interaction_repo::admit, interaction_repo::pending_for_recovery | interaction, run_control |
| find_interaction | 936–952 | interactions | - | ENGINE: interaction_repo::expire_due, interaction_repo::get, run_control_repo::control | interaction, run_control |
| effect_name | 1011–1025 | - | - | ENGINE: activity_repo::record_contract, activity_repo::schedule | activity |
| parse_dispatch | 1085–1097 | - | - | ENGINE: activity_repo::fail, activity_repo::recover_expired, read_attempt_row | activity |
| dispatch_name | 1099–1111 | - | - | ENGINE: activity_repo::record_dispatch | activity |
| parse_attempt_status | 1113–1126 | - | - | ENGINE: read_attempt_row | activity |
| parse_timer_status | 1128–1139 | - | - | ENGINE: read_timer_row | activity |
| read_contract_row | 1200–1234 | activity_contracts | - | ENGINE: activity_repo::find_contract, activity_repo::record_contract, activity_repo::unavailable_contracts | activity |
| contract_id_array | 1238–1259 | - | - | ENGINE: activity_repo::claim_next, activity_repo::reclaimable_staged_objects, activity_repo::unavailable_contracts | activity |
| read_attempt_row | 1261–1293 | activity_attempts | - | ENGINE: activity_repo::attempts | activity |
| read_timer_row | 1295–1314 | durable_timers | - | ENGINE: activity_repo::fire_due_timers, activity_repo::timers | activity |
| validate_contract | 4456–4468 | - | - | ENGINE: activity_repo::record_contract | activity |
| effect_record_kind_name | 6323–6333 | - | - | ENGINE: activity_repo::publish_effect_record | activity |
| parse_effect_record_kind | 6335–6346 | - | - | ENGINE: read_effect_record_row | activity |
| effect_record_disposition_name | 6348–6350 | - | - | ENGINE: activity_repo::publish_effect_record | activity |
| parse_effect_record_disposition | 6352–6360 | - | - | ENGINE: read_effect_record_row | activity |
| read_effect_record_row | 6362–6413 | activity_effect_records | - | ENGINE: activity_repo::publish_effect_record, read_effect_records | activity |
| read_effect_records | 6415–6433 | - | - | ENGINE: activity_repo::attempt_effect_records, activity_repo::effect_records | activity |
| validate_effect_record | 6435–6462 | - | - | ENGINE: activity_repo::publish_effect_record | activity |
| control_operation_name | 10231–10241 | - | - | ENGINE: store_control_outcome | run_control |
| control_response_type | 10243–10253 | - | - | ENGINE: run_control_repo::control | run_control |
| load_control_tree | 10255–10294 | workflow_runs | - | ENGINE: run_control_repo::control, run_control_repo::quiesce | run_control |
| authorized_control_target | 10296–10344 | bundle_run_admissions, **console_run_links**, **console_sessions** | - | ENGINE: run_control_repo::control | run_control |
| store_control_outcome | 10346–10427 | - | run_control_outcomes | ENGINE: run_control_repo::control | run_control |
| replay_control_outcome | 10429–10459 | run_control_outcomes | - | ENGINE: run_control_repo::control | run_control |
| validate_interaction_spec | 11102–11170 | - | - | ENGINE: interaction_repo::admit | interaction |
| insert_interaction | 11172–11223 | - | interactions | ENGINE: interaction_repo::admit | interaction |
| interaction_event_payload | 11225–11231 | - | - | ENGINE: append_interaction_event | interaction, run_control |
| append_interaction_event | 11233–11247 | - | - | ENGINE: interaction_repo::admit, interaction_repo::answer, interaction_repo::expire_due, run_control_repo::control | interaction, run_control |
| same_interaction_command | 11249–11255 | - | - | ENGINE: interaction_repo::admit | interaction |
| authorized_interaction | 11257–11288 | **console_run_links**, **console_sessions**, interactions | - | ENGINE: interaction_repo::answer | interaction |
| validate_interaction_answer | 11290–11320 | - | - | ENGINE: interaction_repo::answer | interaction |
| validate_canonical_json_value | 17824–17841 | - | - | ENGINE: activity_repo::accept_reconciled_outcome, activity_repo::complete, activity_repo::reconcile_resource, activity_repo::schedule | activity |
| admission_state_name | 20114–20124 | - | - | ENGINE: write_admission_state | bundle |
| parse_admission_state | 20126–20134 | - | - | ENGINE: bundle_repo::authorized_bundles, read_admission_state | bundle |
| is_lowercase_sha256 | 20136–20140 | - | - | ENGINE: bundle_repo::install | bundle |
| canonical_principals_json | 20143–20156 | - | - | ENGINE: bundle_repo::install | bundle |
| read_principals | 20159–20183 | workflow_bundles | - | ENGINE: read_bundle_row | bundle |
| read_bundle_row | 20185–20214 | workflow_bundles | - | ENGINE: bundle_repo::authorized_bundles, bundle_repo::find, bundle_repo::find_by_id, bundle_repo::install, bundle_repo::published, read_bundle_by_selector | bundle |
| same_definition_content | 20217–20222 | - | - | ENGINE: bundle_repo::install | bundle |
| read_definition_by_id | 20224–20250 | workflow_definitions | - | ENGINE: bundle_repo::install | bundle |
| read_definition_by_name | 20252–20282 | workflow_definitions | - | ENGINE: bundle_repo::install | bundle |
| insert_bundle_definition | 20284–20323 | - | workflow_definitions | ENGINE: bundle_repo::install | bundle |
| read_bundle_by_selector | 20326–20353 | workflow_bundles | - | ENGINE: bundle_repo::publish, bundle_repo::retire | bundle |
| read_admission_state | 20356–20382 | workflow_bundle_lifecycle | - | ENGINE: bundle_repo::admission_state, bundle_repo::publish, bundle_repo::retire | bundle |
| write_admission_state | 20385–20404 | - | workflow_bundle_lifecycle | ENGINE: bundle_repo::publish, bundle_repo::retire | bundle |

#### ENGINE? (seed) helpers (1)

| helper | lines | reads | writes | direct callers (by side) | reaching repositories |
|---|---|---|---|---|---|
| ensure_builtin_workflow_definition | 16651–16673 | - | - | - | - |

#### CENTURION (seed) helpers (2)

| helper | lines | reads | writes | direct callers (by side) | reaching repositories |
|---|---|---|---|---|---|
| ensure_interactive_chat_workflow_definition | 16675–16746 | - | - | - | - |
| ensure_workflow_agent_run_definition | 19094–19146 | - | - | - | - |

#### CENTURION helpers (142)

| helper | lines | reads | writes | direct callers (by side) | reaching repositories |
|---|---|---|---|---|---|
| read_console_linked_run_row | 716–745 | workflow_runs | - | CENTURION: console_repo::linked_run, console_repo::linked_runs_page | console |
| workspace_registration_mode_name | 7369–7371 | - | - | CENTURION: workspace_repo::register_root | workspace |
| workspace_mount_mode_name | 7373–7375 | - | - | CENTURION: workspace_repo::register_root | workspace |
| workspace_status_name | 7377–7386 | - | - | CENTURION: workspace_repo::transition | workspace |
| parse_workspace_registration_mode | 7388–7394 | - | - | CENTURION: read_workspace_row | workspace |
| parse_workspace_mount_mode | 7396–7402 | - | - | CENTURION: read_workspace_row | workspace |
| parse_workspace_status | 7404–7416 | - | - | CENTURION: read_workspace_row | workspace |
| read_workspace_row | 7422–7451 | **workspaces** | - | CENTURION: find_authorized_workspace, workspace_repo::list, workspace_repo::register_root | workspace |
| read_workspace_grant_row | 7453–7470 | **workspace_grants** | - | CENTURION: workspace_repo::register_root | workspace |
| read_workspace_selection_row | 7472–7488 | **console_session_workspaces** | - | CENTURION: workspace_repo::release_selection, workspace_repo::select | workspace |
| find_authorized_workspace | 7490–7511 | **workspace_grants**, **workspaces** | - | CENTURION: workspace_repo::get, workspace_repo::register_root, workspace_repo::transition | workspace |
| probe_schema | 7524–7531 | - | - | CENTURION: workspace_repo::probe_registry, workspace_repo::probe_selection | workspace |
| qualified_workspace_columns | 7536–7551 | - | - | CENTURION: workspace_repo::probe_registry | workspace |
| tool_effect_class_name | 8004–8010 | - | - | CENTURION: tool_definition_manifest, tool_registry_repo::reconcile | tool_registry |
| tool_limits_json | 8012–8019 | - | - | CENTURION: freeze_tool_snapshot_row, snapshot_manifest, tool_definition_manifest, tool_registry_repo::reconcile | console, tool_registry |
| parse_tool_limits | 8021–8056 | - | - | CENTURION: read_agent_tool_snapshot, read_tool_definition_row, tool_call_limits, tool_call_repo::admit, tool_call_repo::admit_batch | console, tool_call, tool_registry |
| tool_definition_manifest | 8058–8064 | - | - | CENTURION: tool_registry_repo::reconcile | tool_registry |
| read_tool_definition_row | 8066–8096 | **tool_definitions** | - | CENTURION: reconciled_workspace_read_definition, tool_registry_repo::definition | console, tool_registry |
| same_tool_definition | 8098–8104 | - | - | CENTURION: reconciled_workspace_read_definition, tool_registry_repo::reconcile | console, tool_registry |
| valid_tool_limits | 8106–8118 | - | - | CENTURION: console_repo::admit_agent_session | console |
| snapshot_manifest | 8120–8133 | - | - | CENTURION: freeze_tool_snapshot_row, read_agent_tool_snapshot | console, tool_registry |
| read_agent_tool_snapshot | 8135–8239 | **agent_context_snapshots**, **agent_sessions**, **agent_tool_snapshot_entries**, **agent_tool_snapshots**, **console_sessions**, **workspace_grants** | - | CENTURION: console_repo::admit_agent_session, freeze_tool_snapshot_row, tool_registry_repo::snapshot_for_session | console, tool_registry |
| reconciled_workspace_read_definition | 8241–8262 | **tool_definitions** | - | CENTURION: console_repo::admit_agent_session | console |
| freeze_tool_snapshot_row | 8264–8338 | - | **agent_tool_snapshot_entries**, **agent_tool_snapshots** | CENTURION: console_repo::admit_agent_session | console |
| compiled_workspace_read_file_definition | 8342–8358 | - | - | CENTURION: read_agent_tool_snapshot, reconciled_workspace_read_definition, tool_registry_repo::reconcile | console, tool_registry |
| parse_tool_call_status | 8458–8470 | - | - | CENTURION: read_tool_call_row | tool_call |
| tool_call_retention_name | 8472–8482 | - | - | CENTURION: tool_call_repo::advance_retention | tool_call |
| parse_tool_call_retention | 8484–8492 | - | - | CENTURION: read_tool_call_row | tool_call |
| tool_call_attempt_state_name | 8494–8506 | - | - | CENTURION: tool_call_repo::fail | tool_call |
| parse_tool_call_attempt_state | 8508–8518 | - | - | CENTURION: read_tool_call_attempt_row | tool_call |
| tool_call_attempt_outcome_name | 8520–8532 | - | - | CENTURION: tool_call_repo::fail | tool_call |
| parse_tool_call_attempt_outcome | 8534–8544 | - | - | CENTURION: read_tool_call_attempt_row | tool_call |
| canonical_workspace_read_arguments | 8589–8614 | - | - | CENTURION: tool_call_repo::admit, tool_call_repo::admit_batch | tool_call |
| read_tool_call_row | 8632–8697 | **tool_calls** | - | CENTURION: read_tool_call, tool_call_repo::for_session | tool_call |
| read_tool_call | 8699–8720 | **tool_calls** | - | CENTURION: require_updated_tool_call, tool_call_repo::admit, tool_call_repo::admit_batch, tool_call_repo::get | tool_call |
| read_tool_call_attempt_row | 8722–8752 | **tool_call_attempts** | - | CENTURION: read_tool_call_attempt, tool_call_repo::attempts | tool_call |
| read_tool_call_attempt | 8754–8774 | **tool_call_attempts** | - | CENTURION: tool_call_repo::record_dispatch | tool_call |
| tool_call_limits | 8776–8794 | **agent_tool_snapshots**, **tool_calls** | - | CENTURION: tool_call_repo::succeed | tool_call |
| require_updated_tool_call | 8796–8804 | - | - | CENTURION: tool_call_repo::advance_retention, tool_call_repo::fail, tool_call_repo::fence_generation, tool_call_repo::mark_pending, tool_call_repo::set_audit_hold, tool_call_repo::succeed | tool_call |
| console_entry_kind_name | 9592–9606 | - | - | CENTURION: console_repo::prepare_agent_context, context_snapshot_manifest, insert_console_entry | agent_turn, console |
| console_turn_status_name | 9608–9624 | - | - | CENTURION: console_repo::commit_terminal, console_repo::reconcile | console |
| console_relationship_name | 9626–9628 | - | - | CENTURION: console_repo::link_run | console |
| parse_console_session_status | 9630–9638 | - | - | CENTURION: read_console_session_row | console |
| parse_console_entry_kind | 9640–9653 | - | - | CENTURION: load_agent_context_snapshot, read_console_entry_row | agent_turn, console |
| parse_console_turn_status | 9655–9669 | - | - | CENTURION: read_console_turn_row | console |
| read_console_session_row | 9671–9692 | **console_sessions** | - | CENTURION: console_repo::sessions, console_repo::sessions_page, find_console_session | console |
| read_console_entry_row | 9694–9716 | **console_entries** | - | CENTURION: console_repo::admit_command, console_repo::prepare_agent_context, console_repo::replay_command, console_repo::watch_page, find_console_entry, insert_console_entry | agent_turn, console |
| read_console_turn_row | 9718–9747 | **console_turns** | - | CENTURION: console_repo::inspect_chat_lineage, console_repo::reconcile, console_repo::turn_for_entry, find_console_turn | console |
| find_console_session | 9981–10008 | **console_sessions** | - | CENTURION: console_repo::admit_command, console_repo::admit_noop, console_repo::admit_turn, console_repo::admit_workflow, console_repo::append_entry, console_repo::close_session, console_repo::create_session, console_repo::entry, console_repo::link_run, console_repo::session, console_repo::watch_page | console |
| find_console_turn | 10010–10031 | **console_turns** | - | CENTURION: console_repo::admit_turn, console_repo::commit_activity_response, console_repo::commit_response, console_repo::commit_terminal, console_repo::replay_turn | console |
| find_console_entry | 10033–10055 | **console_entries** | - | CENTURION: console_repo::admit_command, console_repo::commit_activity_response, console_repo::entry, console_repo::reconcile, console_repo::replay_command, rehydrate_agent_context, workflow_admission_result | agent_turn, console |
| workflow_admission_result | 10057–10103 | **console_entries**, **console_run_links** | - | CENTURION: console_repo::admit_workflow | console |
| insert_console_entry | 10105–10163 | **console_sessions** | **console_entries** | CENTURION: console_repo::admit_command, console_repo::admit_turn, console_repo::admit_workflow, console_repo::append_entry, console_repo::commit_activity_response, console_repo::commit_response, console_repo::commit_terminal | console |
| insert_root_run | 10165–10220 | - | workflow_runs | CENTURION: console_repo::admit_turn, console_repo::admit_workflow | console |
| context_component | 13823–13825 | - | - | CENTURION: context_snapshot_manifest | agent_turn, console |
| rendered_context_entry | 13827–13831 | - | - | CENTURION: render_context | agent_turn, console |
| render_context | 13833–13843 | - | - | CENTURION: console_repo::prepare_agent_context, rehydrate_agent_context | agent_turn, console |
| estimated_context_tokens | 13845–13847 | - | - | CENTURION: console_repo::prepare_agent_context, rehydrate_agent_context | agent_turn, console |
| agent_context_kind_name | 13849–13851 | - | - | CENTURION: console_repo::admit_agent_session, context_snapshot_manifest | agent_turn, console |
| parse_agent_context_kind | 13853–13859 | - | - | CENTURION: load_agent_context_snapshot | agent_turn, console |
| context_snapshot_manifest | 13861–13892 | - | - | CENTURION: console_repo::prepare_agent_context, rehydrate_agent_context | agent_turn, console |
| load_agent_context_snapshot | 13894–14003 | **agent_context_snapshot_entries**, **agent_context_snapshots** | - | CENTURION: agent_turn_repo::compile_handoff, console_repo::admit_agent_session, console_repo::inspect_chat_lineage, console_repo::prepare_agent_context | agent_turn, console |
| rehydrate_agent_context | 14005–14086 | activities, workflow_definitions, workflow_runs | - | CENTURION: agent_turn_repo::compile_handoff, console_repo::prepare_agent_context | agent_turn, console |
| agent_session_status_name | 14503–14515 | - | - | CENTURION: console_repo::finish_agent_session | console |
| parse_agent_session_status | 14517–14527 | - | - | CENTURION: read_agent_session_row | console |
| model_attempt_status_name | 14529–14543 | - | - | CENTURION: console_repo::finish_model_attempt | console |
| parse_model_attempt_status | 14545–14557 | - | - | CENTURION: read_model_attempt_row | agent_turn, console |
| model_routing_reason_name | 14559–14571 | - | - | CENTURION: agent_turn_repo::freeze_model_attempt, console_repo::start_model_attempt | agent_turn, console |
| parse_model_routing_reason | 14573–14583 | - | - | CENTURION: read_model_attempt_row | agent_turn, console |
| model_effect_kind_name | 14585–14597 | - | - | CENTURION: console_repo::finish_model_attempt | console |
| parse_model_effect_kind | 14599–14609 | - | - | CENTURION: read_model_effect_row | console |
| read_agent_session_row | 14611–14636 | **agent_sessions** | - | CENTURION: select_agent_session | console |
| read_model_attempt_row | 14638–14686 | **model_attempts** | - | CENTURION: console_repo::inspect_agent_execution, console_repo::inspect_chat_lineage, select_model_attempt | agent_turn, console |
| read_model_effect_row | 14688–14708 | **model_effects** | - | CENTURION: console_repo::inspect_agent_execution, console_repo::inspect_chat_lineage | console |
| select_agent_session | 14710–14730 | **agent_sessions** | - | CENTURION: console_repo::admit_agent_session, console_repo::finish_agent_session, console_repo::inspect_agent_execution, console_repo::inspect_chat_lineage, console_repo::start_agent_session | console |
| select_model_attempt | 14732–14754 | **model_attempts** | - | CENTURION: console_repo::finish_model_attempt, console_repo::start_model_attempt, select_frozen_model_attempt | agent_turn, console |
| registry_status_name | 14760–14762 | - | - | CENTURION: insert_registry_entry | model_registry |
| chat_support_name | 14764–14766 | - | - | CENTURION: insert_registry_entry | model_registry |
| interaction_mode_name | 14768–14770 | - | - | CENTURION: insert_registry_entry | model_registry |
| capability_review_name | 14772–14782 | - | - | CENTURION: insert_registry_entry | model_registry |
| parse_capability_review | 14784–14790 | - | - | CENTURION: model_registry_repo::catalog, model_registry_repo::registry_entries | model_registry |
| discovery_source_name | 14792–14794 | - | - | CENTURION: insert_discovery_snapshot | model_registry |
| discovery_status_name | 14796–14806 | - | - | CENTURION: insert_discovery_snapshot | model_registry |
| qualification_status_name | 14808–14810 | - | - | CENTURION: model_registry_repo::activate_refresh_impl | model_registry |
| latest_registry_generation | 14812–14821 | **model_registry_entries** | - | CENTURION: model_registry_repo::record_failed_refresh_impl | model_registry |
| catalog_state_name | 14823–14839 | - | - | CENTURION: catalog_page_token, model_registry_repo::catalog | model_registry |
| catalog_revision_source_name | 14841–14845 | - | - | CENTURION: catalog_page_token, model_registry_repo::catalog | model_registry |
| catalog_page_token | 14847–14868 | - | - | CENTURION: model_registry_repo::catalog | model_registry |
| parse_catalog_page_token | 14870–14888 | - | - | CENTURION: model_registry_repo::catalog | model_registry |
| append_catalog_revision | 14890–14926 | - | **model_catalog_revisions** | CENTURION: model_registry_repo::activate_refresh_impl, model_registry_repo::reconcile, model_registry_repo::record_failed_refresh_impl | model_registry |
| insert_registry_entry | 14928–15023 | **tool_calls** | **model_registry_entries** | CENTURION: model_registry_repo::reconcile | model_registry |
| insert_discovery_snapshot | 15025–15059 | - | **model_discovery_snapshots** | CENTURION: model_registry_repo::activate_refresh_impl, model_registry_repo::record_failed_refresh_impl | model_registry |
| find_discovery_snapshot | 15061–15099 | **model_discovery_snapshots** | - | CENTURION: model_registry_repo::activate_refresh_impl, model_registry_repo::record_failed_refresh_impl, model_registry_repo::replay_refresh | model_registry |
| read_generation | 15101–15119 | **model_route_generations** | - | CENTURION: model_registry_repo::active_generation, model_registry_repo::generation_for_snapshot | model_registry |
| read_console_model_selection | 16750–16768 | **console_model_selections** | - | CENTURION: find_console_model_selection | model_registry |
| find_console_model_selection | 16770–16805 | **console_model_selections**, **console_sessions** | - | CENTURION: model_registry_repo::current_console_selection, model_registry_repo::select_console_model | model_registry |
| console_turn_route_candidate_set_digest | 16998–17016 | - | - | CENTURION: console_repo::admit_turn, model_registry_repo::create_turn_routing_snapshot, model_registry_repo::turn_routing_snapshot | console, model_registry |
| agent_turn_status_name | 17603–17629 | - | - | CENTURION: agent_turn_repo::commit_terminal, agent_turn_repo::transition | agent_turn |
| parse_agent_turn_status | 17631–17649 | - | - | CENTURION: read_agent_turn_row | agent_turn, console |
| agent_turn_checkpoint_kind_name | 17651–17663 | - | - | CENTURION: agent_turn_repo::append_checkpoint, validate_checkpoint | agent_turn |
| parse_agent_turn_checkpoint_kind | 17665–17675 | - | - | CENTURION: read_agent_turn_checkpoint_row | agent_turn |
| is_terminal_agent_turn_status | 17677–17681 | - | - | CENTURION: agent_turn_repo::append_checkpoint, agent_turn_repo::commit_terminal, agent_turn_repo::compile_handoff, legal_agent_turn_transition | agent_turn |
| legal_agent_turn_transition | 17683–17706 | - | - | CENTURION: agent_turn_repo::transition | agent_turn |
| json_string_array | 17708–17717 | - | - | CENTURION: agent_turn_checkpoint_source_digest, agent_turn_repo::admit, agent_turn_repo::append_checkpoint, checkpoint_source_manifest, console_repo::admit_agent_session | agent_turn, console |
| checkpoint_source_manifest | 17719–17723 | **artifacts**, **tool_calls** | - | CENTURION: agent_turn_repo::compile_handoff, agent_turn_repo::compile_tool_results, validate_checkpoint | agent_turn |
| valid_sha256 | 17725–17727 | - | - | CENTURION: agent_turn_repo::admit, agent_turn_repo::commit_terminal, agent_turn_repo::compile_handoff, agent_turn_repo::freeze_model_attempt, console_repo::admit_agent_session, select_frozen_model_attempt, validate_checkpoint, validate_checkpoint_authority | agent_turn, console |
| validate_reference_list | 17843–17852 | - | - | CENTURION: validate_checkpoint | agent_turn |
| json_object_has_exact_keys | 17854–17879 | - | - | CENTURION: json_array_objects_have_exact_keys, validate_checkpoint | agent_turn |
| json_array_objects_have_exact_keys | 17881–17900 | - | - | CENTURION: validate_checkpoint | agent_turn |
| checkpoint_json_references | 17902–17922 | - | - | CENTURION: validate_checkpoint | agent_turn |
| validate_checkpoint | 17924–18172 | **artifacts**, **tool_calls** | - | CENTURION: agent_turn_repo::admit, agent_turn_repo::append_checkpoint, agent_turn_repo::compile_handoff, agent_turn_repo::compile_tool_results, read_agent_turn_checkpoint_row | agent_turn |
| validate_checkpoint_predecessor | 18174–18216 | **agent_turn_checkpoints**, **agent_turns** | - | CENTURION: agent_turn_repo::append_checkpoint | agent_turn |
| checkpoint_embedded_ids | 18218–18236 | - | - | CENTURION: validate_checkpoint_authority | agent_turn |
| validate_checkpoint_authority | 18238–18618 | activities, **agent_context_snapshot_entries**, **agent_context_snapshots**, **agent_sessions**, **agent_turns**, **artifacts**, **console_entries**, **console_run_links**, **console_turns**, **model_attempt_adapter_snapshots**, **rpc_requests**, **tool_calls**, workflow_definitions, workflow_runs | - | CENTURION: agent_turn_repo::admit, agent_turn_repo::append_checkpoint, read_agent_turn_checkpoint_row | agent_turn |
| verify_live_turn_fence | 18620–18644 | **agent_turns**, workflow_runs | - | CENTURION: agent_turn_repo::append_checkpoint, agent_turn_repo::commit_terminal, agent_turn_repo::dispatch_frozen_model_attempt, agent_turn_repo::freeze_model_attempt | agent_turn |
| read_json_string_array | 18646–18662 | - | - | CENTURION: checkpoint_json_references, read_agent_turn_checkpoint_row | agent_turn |
| read_agent_turn_row | 18664–18702 | **agent_turns** | - | CENTURION: select_agent_turn | agent_turn, console |
| select_agent_turn | 18709–18725 | **agent_turns** | - | CENTURION: agent_turn_repo::admit, agent_turn_repo::append_checkpoint, agent_turn_repo::commit_terminal, agent_turn_repo::compile_handoff, agent_turn_repo::compile_tool_results, agent_turn_repo::inspect, agent_turn_repo::transition, console_repo::inspect_agent_execution | agent_turn, console |
| read_agent_turn_checkpoint_row | 18727–18811 | **agent_turn_checkpoints** | - | CENTURION: agent_turn_repo::inspect, select_agent_turn_checkpoint | agent_turn |
| select_agent_turn_checkpoint | 18817–18834 | **agent_turn_checkpoints** | - | CENTURION: agent_turn_repo::admit, agent_turn_repo::append_checkpoint, agent_turn_repo::compile_handoff, agent_turn_repo::compile_tool_results, select_frozen_model_attempt | agent_turn |
| read_adapter_snapshot_row | 18836–18895 | **model_attempt_adapter_snapshots** | - | CENTURION: select_adapter_snapshot | agent_turn |
| select_adapter_snapshot | 18903–18920 | **model_attempt_adapter_snapshots** | - | CENTURION: select_frozen_model_attempt | agent_turn |
| select_frozen_model_attempt | 18922–19081 | **agent_sessions**, **agent_turn_checkpoints**, **agent_turns**, **console_turn_route_candidates**, **model_attempts**, **model_effects**, **model_usage** | - | CENTURION: agent_turn_repo::dispatch_frozen_model_attempt, agent_turn_repo::freeze_model_attempt, agent_turn_repo::inspect | agent_turn |
| agent_turn_checkpoint_source_digest | 19085–19092 | **artifacts**, **tool_calls** | - | CENTURION: agent_turn_repo::compile_handoff, agent_turn_repo::compile_tool_results, console_repo::admit_agent_session | agent_turn, console |
| artifact_kind_text | 19150–19160 | - | - | CENTURION: artifact_repo::begin_upload, artifact_repo::linked_artifacts_page, artifact_repo::publish | artifact |
| artifact_kind_from_text | 19162–19170 | - | - | CENTURION: read_artifact_record_row, read_artifact_upload_row | artifact |
| artifact_upload_status_from_text | 19172–19186 | - | - | CENTURION: read_artifact_upload_row | artifact |
| read_artifact_upload_row | 19194–19234 | **artifact_uploads** | - | CENTURION: artifact_repo::linked_upload, artifact_repo::pending_uploads, read_artifact_upload_by_id | artifact |
| read_artifact_upload_by_id | 19236–19254 | **artifact_uploads** | - | CENTURION: artifact_repo::abort_upload, artifact_repo::advance_offset, artifact_repo::begin_committing, artifact_repo::begin_upload, artifact_repo::expire_staging, artifact_repo::fail_upload, artifact_repo::publish | artifact |
| read_artifact_record_row | 19261–19292 | **artifacts** | - | CENTURION: artifact_repo::linked_artifact, artifact_repo::linked_artifacts_page | artifact |
| rpc_audit_transport_text | 19840–19854 | - | - | CENTURION: rpc_audit_repo::record | rpc_audit |
| rpc_audit_authorization_text | 19856–19858 | - | - | CENTURION: rpc_audit_repo::record | rpc_audit |
| rpc_audit_deadline_text | 19860–19870 | - | - | CENTURION: rpc_audit_repo::record | rpc_audit |
| rpc_audit_cancellation_text | 19872–19882 | - | - | CENTURION: rpc_audit_repo::record | rpc_audit |
| rpc_audit_stream_termination_text | 19884–19898 | - | - | CENTURION: rpc_audit_repo::record | rpc_audit |
| parse_rpc_audit_transport | 19900–19912 | - | - | CENTURION: read_rpc_audit_row | rpc_audit |
| parse_rpc_audit_deadline | 19914–19922 | - | - | CENTURION: read_rpc_audit_row | rpc_audit |
| parse_rpc_audit_cancellation | 19924–19932 | - | - | CENTURION: read_rpc_audit_row | rpc_audit |
| parse_rpc_audit_stream_termination | 19934–19946 | - | - | CENTURION: read_rpc_audit_row | rpc_audit |
| read_optional_column_text | 19948–19953 | - | - | CENTURION: read_rpc_audit_row | rpc_audit |
| read_column_text | 19955–19958 | - | - | CENTURION: read_rpc_audit_row | rpc_audit |
| read_rpc_audit_row | 19964–20007 | - | - | CENTURION: rpc_audit_repo::entries | rpc_audit |

## 2. Cross-boundary items (the important section)

"ADR" marks items that need an engine ADR. D1–D5 refer to the decisions in §0.

### 2.1 Transactions and runtime crossings

| # | where | what crosses | why it exists | candidate resolutions | ADR |
|---|---|---|---|---|---|
| X1 | `workflow_repository::create_run` store.cpp:3241-3715. Ledger failure lambda 3266-3306, replay read of `rpc_requests` 3307-3426, success insert 3606-3649, `bundle_run_admissions` insert 3650-3690 | An **engine** method opens `BEGIN IMMEDIATE` (3262) and, in one transaction, inserts or reads Centurion's **`rpc_requests`** together with `workflow_runs`, `workflow_events`, `run_resource_budgets` and `bundle_run_admissions`. It duplicates `admit_ledger`'s logic inline and hardcodes the wire names `'centurion.v1.StartRunResponse'` and `'centurion.v1.StartBundleRunResponse'` (3616, 3623) [verified] | ADR-0005: one `(principal, request_id)` ledger row per mutating RPC, written in the same writer transaction as the domain change, so a replay rebuilds the exact outcome. ADR-0047 fences each bundle admission to its ledger row | (a) An engine-owned idempotency table: `create_run(req, idempotency_key{scope, key, op_digest})` stores the outcome in `engine_requests`, and Centurion maps `(principal, request_id)` onto it. (b) Consumer callback: `create_run(req, tx_hook)`, where Centurion writes its ledger row inside the engine transaction through the hook and passes back an opaque `int64` ledger id | **ADR (D1)** |
| X2 | `run_control_repository::control` 10471-10939: `admit_ledger` 10482, `fail_ledger` 10499, `complete_ledger` 10924. `store_control_outcome` 10346-10427 keys `run_control_outcomes` by `rpc_request_id`. `replay_control_outcome` 10429-10459. `control_response_type` 10243-10253 returns `centurion.v1.{Pause,Resume,Cancel}RunResponse` | Writes to the engine control tables and to **`rpc_requests`** are atomic, and the outcome row's primary key is the ledger row id | ADR-0018: first-delivery semantics survive later projection changes. The ledger row remains the idempotency authority (0009:91-94) | Same as X1. With (a), `run_control_outcomes` is keyed by the engine idempotency row. With (b), it is keyed by an opaque caller `int64` with no FK | **ADR (D1)** |
| X3 | `interaction_repository::answer` 11540-11696: ledger 11548/11561/11612/11679. Reads `rpc_requests.response_type` for replay at 11587. Response types `centurion.store.InteractionAnswer[Achieved]` | Same pattern as X2 | ADR-0019 §answer steps 1 and 8 | Same as X1 | **ADR (D1)** |
| X4 | `bundle_repository::fail_request` 20964-20988 (admit and fail ledger) and `replay_start` 20990-21047 (reads `rpc_requests` directly) | The bundle API is a ledger API in practice: a durable failed start, or a replay lookup by request identity | ADR-0048: a deterministic refusal (unknown or unauthorized bundle, bad input) is durable in the ledger so it replays identically | Move both methods to Centurion's service layer (they touch no core table [verified]), or onto the engine idempotency table from X1(a) | **ADR (D1)** |
| X5 | `authorized_control_target` store.cpp:10296-10344 (called from `control`) | An **engine** helper joins **`console_sessions`** with **`console_run_links`** (console arm) or reads `bundle_run_admissions.principal` (bundle arm) | ADR-0018: only a console with a durable link may control a run. ADR-0057: a bundle-admitted run is authorized by its admission row. The two arms are deliberately not a fallback chain | (a) An engine `run_owners(run_id, principal, lineage_kind, lineage_ref)` table, written by Centurion for a console link and by the engine for a bundle admission. The engine checks only `(principal, run_id[, lineage])`. (b) `control(request, authorize: fn(tx, run_id) -> bool)`, a consumer predicate run inside the transaction. (c) The store takes a pre-authorized run, and the service layer authorizes before the call. That breaks the "inside one tx" property ADR-0018 relies on [inferred] | **ADR (D2)** |
| X6 | `authorized_interaction` 11257-11288. `interaction_repository::page` 11411-11538 (joins at 11425-11436, 11472-11474; requires a non-empty `console_session_id_`, 11415) | Interaction paging and answering are reachable only through console lineage. The engine cannot page interactions for a bundle-admitted run | ADR-0019: "whose run is joined through that console's `console_run_links`" | Same as X5. Under (a), paging becomes owner-scoped | **ADR (D2)** |
| X7 | `console_repository::admit_turn` 12576-12796 and `admit_workflow` 12932-13014, via `insert_root_run` 10165-10220, `insert_event` 954, `insert_run_resource_budget` 402, `initial_run_projection` 747, `read_run_row` 659 | **Centurion** inserts `workflow_runs`, `workflow_events` and `run_resource_budgets` with its own SQL, bypassing `workflow_repository::create_run`. It never calls the engine `event_hook` [verified: no `hook` in 12576-13014]. The daemon dispatches after commit [inferred from ADR-0011:66-68] | ADR-0011 §conversational admission: ledger, entry, turn, run and initial history, and the console link commit or roll back together | (a) The engine exposes a `transaction` handle plus `workflow_repository::create_run(tx&, …)` that composes into a caller-owned writer transaction. (b) The engine accepts `on_created(tx)` and Centurion writes its console rows inside it. (c) Centurion keeps raw SQL against a frozen, public engine schema. Fragile; it skips engine invariants and hooks | **ADR (D3)** |
| X8 | `console_repository::finish_model_attempt` 16057-16285: `UPDATE activities SET result_json` at 16233-16250 | **Centurion** writes a core column (`activities.result_json`) while the activity is still `running` | ADR-0015: the agent result checkpoint goes into the owning activity's existing `result_json`, atomically with the model effect | (a) An engine `activity_repository::checkpoint_result(tx&, activity_id, bytes)` with fencing. (b) Move the checkpoint into a Centurion table (`agent_sessions.result_json`) and have the worker read it when completing. That changes ADR-0015 | **ADR (D3)** |
| X9 | Centurion SQL that **reads** core tables: agent_turn_repository (9 methods, through `validate_checkpoint_authority` 18238-18618, `verify_live_turn_fence` 18620-18644, `rehydrate_agent_context` 14005-14086); tool_call_repository (6 methods, `workflow_runs`); console_repository (13 methods, e.g. `linked_run` 11988, `commit_activity_response` 13282, `admit_agent_session` 15698). 28 methods in all [verified: script] | Centurion depends on core column names and status strings (`'running'` and so on) | Lineage and fence checks (the run is still live, the activity owns the session) run inside Centurion transactions | (a) Declare a read-only subset of the engine schema a public contract, versioned with the engine schema version. (b) Add engine query functions that accept a `tx&` (`run_is_live(tx, id)`, `activity_lineage(tx, id)`) | D4 (doc only) |

### 2.2 Shared private helpers (both sides call them)

| # | helpers (store.cpp lines) | callers | resolution |
|---|---|---|---|
| X10 | **Ledger**: `admit_ledger` 9763-9861, `complete_ledger` 9863-9886, `fail_ledger` 9888-9914, `struct ledger_admission` 9757 | ENGINE: `run_control::control`, `interaction::answer`, `bundle::fail_request` (3 direct calls). CENTURION: 12 direct calls in console, model_registry, artifact and `rpc_request_repository::execute` | These stay in Centurion with `rpc_requests`. Engine callers go through whatever D1 decides. This is the same item as X1–X4 seen from the helper side |
| X11 | **Core-row helpers** used by Centurion: `read_run_row` 659, `initial_run_projection` 747, `insert_event` 954, `insert_run_resource_budget` 402, `read_activity_row` 1146, `parse_status` 529, `parse_control_intent` 555, `is_terminal` 563, `activity_status_name` 1042, `parse_activity_status` 1066, `parse_effect` 1027, `bounded_default_admission_snapshots` 17750, `validate_admission_snapshots` 17760, `validate_canonical_json` 17729 | Centurion callers: `insert_root_run`, `workflow_admission_result`, `read_console_linked_run_row`, `console::{commit_response, commit_activity_response, commit_terminal, reconcile, inspect_chat_lineage}`, the agent_turn methods | Engine-owned. Export the row readers and status codecs as public API, or make them unnecessary through D3 (Centurion stops writing core rows). `bounded_default_admission_snapshots`/`validate_admission_snapshots` are the engine's admission policy defaults and should be public engine API |
| X12 | **Generic primitives** (the SHARED-HELPER table in 1.x): `sqlite_error`, `execute_sql`, `rollback`, `bind_text`, `bind_optional_text`, `bind_optional_timestamp`, `constraint_error`, `required_text`, `optional_text`, `to/from_milliseconds`, `column_timestamp`, `sqlite_integer`, `is_canonical_uuid_v7`, `is_lower_hex`, `valid_utf8`, plus `tool_json_string` 8546 and `valid_bounded_json` 8616. Those two live in the tool section, but the engine uses them through `canonical_principals_json` 20143 and `validate_canonical_json_value` 17824. Also `statement` and `writer_transaction` | Both sides, ~600 direct call sites | D5: an exported `centurion.engine.store.sqlite` partition, or a copy in Centurion. Both are mechanical. Pull `tool_json_string`/`valid_bounded_json` into a neutral `json` helper first |

### 2.3 Schema couplings (migrations)

| # | where | what | why | resolution | ADR |
|---|---|---|---|---|---|
| X13 | 0009_run_control.up.sql:93-94 | `run_control_outcomes.rpc_request_id integer primary key references rpc_requests(id)` | ADR-0018/0005 (X2) | The engine baseline drops the FK. The column becomes the engine idempotency id (D1-a) or an opaque caller key (D1-b) | **ADR (D1)** |
| X14 | 0010_interactions.up.sql:19 (`session_id … references agent_sessions`) and the trigger `interactions_validate_lineage` 110-130 (selects `agent_sessions`). Public `interaction::session_id_` (store.cppm:679; `interaction_admission` carries it via `value_`, 721) | An engine table holds an FK to a Centurion table and validates lineage through it | ADR-0019: an interaction may be requested by an agent session | Both production callers always pass `std::nullopt` [verified src/lib/workflow/workflow.cpp:615, src/lib/daemon_service/interaction_service.cpp:271]. Either drop the column from the engine schema, or keep it as an opaque nullable `requester_ref text` with no FK and let Centurion's migration add a trigger | **ADR (D2)**, small |
| X15 | 0026_workflow_bundles.up.sql:75 (`bundle_run_admissions.rpc_request_id … references rpc_requests`) and trigger `bundle_run_admissions_validate_rpc_principal` 87-98 (compares `rpc_requests.principal`) | An engine table holds an FK to the ledger and a trigger that reads the ledger | ADR-0047: an admission can never claim a principal the authenticated request did not carry | D1. Under (a), the trigger compares against the engine idempotency row's scope. Under (b), it moves to a Centurion migration (a consumer trigger on an engine table) | **ADR (D1)** |
| X16 | 0026:105-125: `bundle_run_admissions_reject_console_linked_runs` (on an engine table, reads `console_run_links`) and `console_run_links_reject_bundle_admitted_runs` (**on a Centurion table**, reads `bundle_run_admissions`) | Mutual exclusion between bundle authority and console authority over a run | ADR-0047 §"Two schema triggers make the separation structural" | Move both triggers to a Centurion migration that runs after the engine baseline. Under D2-a they become one `run_owners` uniqueness rule (one lineage kind per run) | **ADR (D2)** |
| X17 | Centurion tables with FKs into core tables: `console_run_links.run_id` (0005:167), `agent_context_snapshots.run_id/activity_id` (0006:19-20, rebuilt in 0014:29-30), `agent_sessions.run_id/activity_id` (0007:16-17), `workspaces.run_id` (0011:10), `agent_turns.run_id/activity_id` (0016:27-28), `artifacts.run_id` (0016:372), `artifact_uploads.run_id` (0016:419). Triggers that join core tables: 0007:45, 0014:148-167 (joins `workflow_definitions` and hardcodes id `…c2` at 178), 0016:128-129, 0017:43-48 | The dependency points the allowed way (consumer → core), but engine down-migrations and table rebuilds (ADR-0023, checked deferred FK rebuilds) must keep these FKs valid | – | Document "engine core tables are FK targets for consumers". The engine's rebuild procedure (`finalize_migration_foreign_keys` store.cpp:281-299) has to run `foreign_key_check` across the whole file, consumer tables included | D4 |
| X18 | Migration numbering interleaves (core: 0001-0003, 0009-0010, 0023-0028; Centurion: 0004-0008, 0011-0022). There is one version table, `_sqlx_migrations` (store.cpp:171-183, `read_applied` 185, `validate_applied` 225, which rejects missing or extra versions) | The migrator expects one contiguous series per table, so two series cannot share `_sqlx_migrations` | SQLx compatibility (migrations/README.md) | The engine uses its own table (`_engine_migrations`), or the migrator takes a table name. Centurion's P5 baseline migration marks engine v1 as applied (plan §3.3 steps 2-3) | D4 |

### 2.4 Public types and APIs that mix the sides (store.cppm)

| # | where | what | resolution | ADR |
|---|---|---|---|---|
| X19 | store.cppm:53-90 (forward declarations of all 14 repositories, and `database` friends with all of them plus `migrator`). store.cpp:1356 `database::impl{sqlite3* connection}` | Centurion repositories get the raw connection through `friend` | The engine exports a supported way to get at the connection: a `transaction`/`connection` handle or `database::native_handle()` for consumers. Centurion repositories stop being friends | D3/D5 |
| X20 | store.cppm:25-43 `error_code` (store and migration codes) and `using error = etc::basic_error<error_code>` | One error enum for both sides | The engine defines `centurion::engine::store::error` with the same `code()`/`message()` surface (§5). Centurion aliases it or defines its own | D5 |
| X21 | `rpc_request_identity` 321-328, `rpc_failure_outcome` 331-334 used in engine signatures: `workflow_repository::create_run(…, optional<rpc_request_identity>, optional<rpc_failure_outcome> deterministic_failure, optional<new_bundle_admission>)` (store.cppm:944). `run_control_request::rpc_request_` 628. `interaction_answer_request::rpc_request_` (753). `bundle_repository::fail_request/replay_start`. `bundle_run_admission::rpc_request_id_` 462 | Centurion's RPC ledger identity is part of the engine API | Replace it with an engine `idempotency_key` (opaque `scope` = principal, `key`, `operation_digest`) or a callback. `rpc_success_outcome`, `rpc_request_admission`, `rpc_mutation` and `rpc_request_repository` (337-372) stay in Centurion | **ADR (D1)** |
| X22 | `run_control_request::console_session_id_` 622. `interaction_page_request::principal_/console_session_id_` (736-737). `interaction_answer_request::console_session_id_` (745) | Centurion console concepts appear in engine request types | Rename to an opaque `lineage_ref`, or remove under D2-c | **ADR (D2)** |
| X23 | Centurion wire names hardcoded in engine code: store.cpp:3616, 3623, 10246-10250, 11592-11593, 11612, 11679 | `centurion.v1.*Response` and `centurion.store.InteractionAnswer*` are stored as `rpc_requests.response_type` | The caller passes the response type, or it becomes an engine outcome enum under D1-a | D1 |
| X24 | **Consumer built-ins inside the store.** The engine store knows Centurion's built-in workflows (coordinator addendum; detail in §2.5) | – | Consumer-side registration (§2.5) | **ADR (D6, new)** |
| X25 | `console_linked_run` 520-541 and `console_run_lineage` 543-546 sit among the workflow types. They are used only by `console_repository::{linked_run, run_lineage, linked_runs_page}` (store.cppm:2888-2926) | Centurion types in the core part of the module | Move them with `console_repository`. Trivial | – |

### 2.5 `centurion.identity` and consumer built-ins (coordinator addendum)

**Every `identity::` use** in store.cppm/store.cpp [verified: grep]. `store.cpp` has none. `src/lib/{workflow,lua,activity,extension}` have **no** `identity::` use and do not import `centurion.identity`. The only other importers are `lib/client/client_bridge.cpp:39`, `cmd/cli/grpc_ingress.cpp:21` and `cmd/cli/tcp_ingress.cpp:32` [verified].

| store.cppm line | constant (value from identity.cppm) | what it does |
|---|---|---|
| 13 | `import centurion.identity;` | the module dependency |
| 3082 | `builtin_workflow_definition_id = identity::builtin_workflow_definition_id` (`…0000f1`) | id of the `builtin.fake-echo` definition (source `fake.echo(input)`, engine_version `fake-1`, 3083-3087) |
| 3100 | `interactive_chat_workflow_v1_definition_id` (`…0000c1`) | frozen v1 of `interactive.chat.turn` |
| 3108 | `interactive_chat_workflow_v2_definition_id` (`…0000c3`) | frozen v2 |
| 3115 | `interactive_chat_workflow_definition_id = …v3…` (`…0000c4`) | current chat-turn definition |
| 3161 | `workflow_agent_run_v1_definition_id = identity::workflow_agent_run_definition_id` (`…0000c2`) | frozen v1 of `builtin.workflow-agent` |
| 3168 | `workflow_agent_run_definition_id = identity::workflow_agent_run_v2_definition_id` (`…0000c5`) | current workflow-agent definition |

**What uses them:**
- **Startup reconciliation of built-ins.** `ensure_builtin_workflow_definition` store.cpp:16651-16673 inserts fake-echo if it is absent. `ensure_interactive_chat_workflow_definition` 16675-16746 inserts or verifies v1, v2 and v3 and refuses drift, ADR-0022 style. `ensure_workflow_agent_run_definition` 19094-19146 does the same for v1 and v2. All three are free functions that take a `workflow_repository&` and use only its public `definition()`/`insert_definition()`. They are called from `src/lib/runtime/engine.cpp:2312-2320` at startup [verified]. `runtime/engine.cpp:2337` also starts the fake-echo definition for embedded `start_run_`, and `engine.cpp:764-778` special-cases `source_ == "fake.echo(input)"`.
- **Centurion-side store logic** that compares definition id, name, version and policy against these constants: `console_repository::commit_activity_response` 13363-13365 (chat command keys and activity types), `rehydrate_agent_context` 14032-14161 (binds the agent-run source, ids and policies into SQL), `console_repository::admit_agent_session` 15768-15793 (decides which built-in definitions may hold an agent session). All of this is Centurion code [verified: line ranges fall inside CENTURION functions].
- **Schema.** Centurion migrations hardcode built-in ids in triggers: 0014:178 and 0017:43-48 (`…c2`, `…c5`) [verified]. Engine migrations have none. 0001:32 only constrains `origin in ('builtin','file','generated','imported')`, a generic origin tag that can stay.
- Engine-side store code (workflow, activity, run_control, interaction and bundle functions) uses **none** of these constants [verified: grep hits fall only in the ranges above].

**Proposal (D6):**
1. Move the constants (store.cppm:3082-3201) and the three `ensure_*` functions to Centurion, in a `centurion.builtins` module or Centurion's store. The engine store drops `import centurion.identity`. They already use only the public `workflow_repository` API, so this is a pure move.
2. The engine offers a generic registration point: `workflow_repository::reconcile_builtin(const workflow_definition&)`, or a runtime `builtin_definitions` list handed to the composition. It is idempotent: insert if absent, accept if byte-identical, refuse drift. This generalizes the duplicated logic in the three `ensure_*` functions and in `bundle_repository::install` (`same_definition_content` 20217). The consumer registers its built-ins at startup. Frozen older versions are registered as retained definitions so history replays.
3. Fake-echo: if the engine CLI or tests need a trivial definition, keep it as an engine test fixture or CLI sample. It should not be a store built-in. `runtime/engine.cpp:764` (the `fake.echo` interpreter shortcut) is runtime code, outside this map.

**`io_executor` / libuv:** store.cppm and store.cpp contain **no** reference to `io_executor`, libuv, `uv_` or `centurion.async` [verified: grep]. The store is synchronous SQLite only (`#include <sqlite3.h>`, store.cpp:12). Nothing to flag.

## 3. Migrations

Extracted with a regex over every `*.up.sql` (`create table/index/trigger`, `alter table`, `references`, `insert into`), with couplings checked by reading [verified]. "Core→non-core" coupling is the problem direction. Non-core→core coupling is allowed (X17).

| # | migration | creates / alters | side | couplings |
|---|---|---|---|---|
| 0001 | workflow_core | create workflow_definitions, workflow_runs, workflow_events (and triggers, indexes) | ENGINE | none |
| 0002 | activities | create activities, activity_attempts | ENGINE | none |
| 0003 | durable_timers | create durable_timers | ENGINE | none |
| 0004 | rpc_requests | create rpc_requests | CENTURION | target of the FKs in 0009/0026 (X13, X15) |
| 0005 | console_sessions | create console_sessions, console_entries, console_run_links, console_turns | CENTURION | console_entries→rpc_requests. **console_run_links.run_id→workflow_runs** (0005:167) |
| 0006 | agent_context_snapshots | create agent_context_snapshots(+_entries) | CENTURION | →workflow_runs, activities (0006:19-20). Trigger joins activities (71) |
| 0007 | chat_agent_lineage | create agent_sessions, model_attempts, model_effects, model_usage | CENTURION | agent_sessions→workflow_runs, activities (16-17) |
| 0008 | model_registry_discovery | create model_registry_entries, model_discovery_snapshots/entries, model_route_generations, model_qualified_routes. Alter model_attempts | CENTURION | none to core |
| 0009 | run_control | **alter workflow_runs** (control columns), **alter activities**, create run_control_outcomes, indexes | **MIXED** (engine tables) | **run_control_outcomes.rpc_request_id → rpc_requests** (93-94) (X13) |
| 0010 | interactions | create interactions. **Alter workflow_events** (interaction_id → interactions) | **MIXED** (engine tables) | **interactions.session_id → agent_sessions** (19). Trigger reads agent_sessions (110-130) (X14) |
| 0011 | workspace_registry_tools | create workspaces, workspace_grants, console_session_workspaces, tool_definitions, agent_tool_snapshots(+_entries), tool_calls, tool_call_attempts | CENTURION | workspaces.run_id → workflow_runs (10) |
| 0012 | tool_call_retention_invariants | triggers on tool_calls | CENTURION | none |
| 0013 | agent_tool_snapshot_authority | triggers on agent_tool_snapshots | CENTURION | none |
| 0014 | workflow_agent_context | rebuild agent_context_snapshots(+_entries). Replace agent_sessions/agent_tool triggers | CENTURION | →workflow_runs, activities. Triggers join workflow_runs/workflow_definitions, hardcoded id `…c2` (178) |
| 0015 | trusted_model_console_selection | rebuild model_registry_entries. Create console_model_selections, console_turn_routing_snapshots, console_turn_route_candidates, model_catalog_revisions. Alter model_attempts | CENTURION | console_model_selections→rpc_requests |
| 0016 | generalized_agent_turns | create agent_turns, agent_turn_checkpoints, model_attempt_adapter_snapshots, artifacts, artifact_uploads, rpc_audit_entries. Alter model_attempts, tool_calls | CENTURION | agent_turns→workflow_runs, activities (27-28). artifacts.run_id (372), artifact_uploads.run_id (419) → workflow_runs. Trigger joins activities (129) |
| 0017 | generalized_agent_admission_lineage | trigger agent_context_snapshots_validate_lineage | CENTURION | hardcoded ids `…c2`/`…c5` (43-48) |
| 0018 | generalized_checkpoint_authority | trigger on agent_turn_checkpoints | CENTURION | none |
| 0019 | adapter_response_schema_snapshot | alter model_attempt_adapter_snapshots | CENTURION | none |
| 0020 | reconstructable_adapter_authority | rebuild model_attempt_adapter_snapshots | CENTURION | none |
| 0021 | artifact_upload_commit_object_key | alter artifact_uploads | CENTURION | none |
| 0022 | checkpoint_history_authority | trigger on agent_turn_checkpoints | CENTURION | none |
| 0023 | run_resource_reservations | create run_resource_budgets, activity_attempt_resource_reservations. Backfill `insert into run_resource_budgets` from workflow_runs | ENGINE | none |
| 0024 | activity_contract_references | create activity_contracts. **Alter activities** (contract ref). Downgrade guard | ENGINE | none |
| 0025 | durable_extension_evidence | create activity_effect_records | ENGINE | none |
| 0026 | workflow_bundles | create workflow_bundles, bundle_run_admissions | **MIXED** | **bundle_run_admissions.rpc_request_id → rpc_requests** (75). Trigger `validate_rpc_principal` reads rpc_requests (87-98) (X15). Trigger `reject_console_linked_runs` reads console_run_links (105-114). **Trigger `console_run_links_reject_bundle_admitted_runs` ON console_run_links** (116-125) (X16) |
| 0027 | bundle_admission_authorization | trigger bundle_run_admissions_validate_bundle_authorization | ENGINE | none (json_each over workflow_bundles) |
| 0028 | bundle_admission_lifecycle | create workflow_bundle_lifecycle. Trigger `bundle_run_admissions_reject_withdrawn_bundles`. Backfill | ENGINE | none |

The engine down-migrations (0001-0003, 0009, 0010, 0023-0028) touch only core objects, except **0026.down**, which drops the trigger on `console_run_links` [verified]. Several down-migrations use `*_downgrade_guard` tables (0024, 0025, 0026, 0028). The tests exercise these guards (§4).

For the engine baseline `0001`, fold 0001-0003, 0009, 0010, 0023-0028 into their final shapes, minus: the `rpc_requests` FKs and principal trigger (X13, X15), `interactions.session_id`'s FK and trigger branch (X14), and both console triggers in 0026 (X16), which move to a Centurion migration.

## 4. Tests (`tests/store/`)

Counts come from grep. "core SQL" and "non-core SQL" mean raw SQL statements in the test file that touch those tables [verified: script]. Every file except `store_tests.cpp` applies the real `CENTURION_MIGRATIONS` directory [verified: CMakeLists.txt and grep].

| file | TEST_CASEs | repositories used | raw SQL core / non-core | side | mixes sides? |
|---|---|---|---|---|---|
| store_tests.cpp | 6 | migrator (fixtures `0001_create_alpha`, `0002_create_beta`) | 0 / 0 | ENGINE | no. Asserts against `_sqlx_migrations` (312-313), which D4 renames |
| workflow_repository_tests.cpp | 18 | workflow | 0 / 0 | ENGINE | **yes**: calls `ensure_interactive_chat_workflow_definition` and `ensure_workflow_agent_run_definition` (403-518, Centurion built-ins, D6) and `rpc_request_identity` (530-598, D1) |
| activity_repository_tests.cpp | 14 | workflow, activity | 0 / 0 | ENGINE | no |
| activity_contract_tests.cpp | 6 | activity, workflow, migrator | 15 / 0 | ENGINE | indirectly: reverts step by step through 0028→0023 (340-438), so it depends on Centurion numbering |
| activity_effect_record_tests.cpp | 13 | activity, workflow | 6 / 0 | ENGINE | no |
| run_control_repository_tests.cpp | 6 | run_control, workflow, activity, migrator | 20 / 4 | ENGINE | **yes**: seeds console_sessions, console_entries and console_run_links by SQL (128-140), uses `rpc_request_identity` (143), asserts `rpc_requests` count (466), and runs a migration round trip by version number (`revert == 28, 27…`, 240-241) |
| interaction_repository_tests.cpp | 1 | interaction, workflow, run_control | 0 / 3 | ENGINE | **yes**: console seeding (163-170) and rpc identity (137) |
| workflow_bundle_tests.cpp | 13 | bundle, workflow | 28 / 7 | ENGINE | **yes**: rpc identity (249, 301, 421), console seeding (318-333, 473-485), rpc_requests subselect (434), 0026/0028 round trips (339, 907) |
| console_repository_tests.cpp | 22 | console, workflow, activity, tool_registry, workspace, agent_turn | 0 / 9 | CENTURION | uses the engine API (workflow, activity) to build fixtures |
| console_schema_tests.cpp | 6 | migrator, console | 10 / 64 | CENTURION | raw inserts into workflow_runs and activities (100, 475, 611…) |
| generalized_turn_migration_tests.cpp | 8 | migrator | 6 / 46 | CENTURION | raw inserts into workflow_runs and activities (436, 447, 683) |
| model_registry_repository_tests.cpp | 15 | model_registry, console, workflow | 1 / 35 | CENTURION | workflow_repository (903, 1004) |
| turn_repository_tests.cpp | 20 | agent_turn | 7 / 84 | CENTURION | raw core rows |
| workspace_repository_tests.cpp | 7 | workspace, tool_call, tool_registry, console | 4 / 32 | CENTURION | raw core rows |

Plan P2's engine test set: `store_tests` and `activity_repository_tests` port as they are. `activity_effect_record_tests` needs only the migration path changed. `activity_contract_tests` and the migration round trips in `run_control_repository_tests` and `workflow_bundle_tests` must be rewritten for the engine series, because they revert by Centurion version numbers. `run_control`, `interaction` and `workflow_bundle` tests need their console seeding and ledger assertions replaced once D1 and D2 are decided. The console-arm control and interaction-paging cases may move to Centurion. `workflow_repository_tests` loses its built-in cases (D6). Outside `tests/store`, 50+ test files import `centurion.store` (daemon, extension, host, runtime, workflow, lua, activity…) [verified: grep]. They belong to P3-P5, not P2.

## 5. Imports and `etc` usage

| file | imports | notes |
|---|---|---|
| store.cppm | `import etc.error;` (12), `import centurion.identity;` (13), `import std;` (14) | `etc` appears exactly **once** in use: `export using error = etc::basic_error<error_code>;` (43). `identity` is used only for the built-in ids (§2.5) |
| store.cpp | global module fragment `#include <sqlite3.h>` (12), `import centurion.crypto;` (16), `import std;` (17) | `crypto::sha256_hex` ×56 (canonical digests: definition, spec, bundle, checkpoint), `crypto::sha384` ×1 (SQLx-compatible migration checksum) [verified] |
| CMakeLists.txt | `PUBLIC etc::error`. `PRIVATE centurion::crypto centurion::identity centurion::options centurion::warnings SQLite::SQLite3` | – |

`error` usage. The vendored `etc::basic_error` (vendor/etc/v0.2.0/src/error/error.cppm:30-55) is a struct holding `{code, message, source_location}` with `code()`, `message()` and `location()`. Store usage:
- `error(error_code::…, msg)` constructions: **908** in store.cpp, 1 in store.cppm.
- `error_code::` mentions: 942 (conflict 275, invalid_data 192, sqlite 187, closed 157, not_found 58, invalid_state 52, migration codes 17, others 4).
- `std::expected<…, error>`: 258 in store.cpp, 104 in store.cppm.
- `.code()`/`->code()`: 5. `.message()`/`->message()`: 3. `location()`: 0 [verified].

A drop-in local `class error { error_code code_; std::string message_; std::source_location loc_; … }` with the same constructor and accessors replaces `etc` with **zero call-site edits**: change one line in store.cppm and the CMake link.
