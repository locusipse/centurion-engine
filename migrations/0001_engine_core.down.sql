-- Reverts 0001_engine_core: drops every engine table, each after every table
-- that references it.

DROP TABLE IF EXISTS workflow_events;
DROP TABLE IF EXISTS durable_timers;
DROP TABLE IF EXISTS run_control_outcomes;
DROP TABLE IF EXISTS run_resource_budgets;
DROP TABLE IF EXISTS activity_attempt_resource_reservations;
DROP TABLE IF EXISTS activity_effect_records;
DROP TABLE IF EXISTS bundle_run_admissions;
DROP TABLE IF EXISTS workflow_bundle_lifecycle;
DROP TABLE IF EXISTS run_owners;
DROP TABLE IF EXISTS activity_attempts;
DROP TABLE IF EXISTS interactions;
DROP TABLE IF EXISTS workflow_bundles;
DROP TABLE IF EXISTS engine_requests;
DROP TABLE IF EXISTS activities;
DROP TABLE IF EXISTS workflow_runs;
DROP TABLE IF EXISTS activity_contracts;
DROP TABLE IF EXISTS workflow_definitions;
