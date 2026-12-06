-- Capability grants (ADR-0030).
--
-- A run's grants name the capabilities it may use, each with the limits the
-- capability enforces. They are written when the run is created and never
-- change: a child or a continuation holds at most what its lineage holds. A
-- bundle's grants are what every run started through it requests.
CREATE TABLE run_capability_grants (
  run_id text not null references workflow_runs (id) on delete restrict,
  capability text not null check (
    length(capability) between 1 and 64
    and capability not glob '*[^a-z0-9_.]*'
  ),
  limits_json text not null check (json_valid(limits_json) and json_type(limits_json) = 'object'),
  primary key (run_id, capability)
) without rowid;

CREATE TABLE workflow_bundle_grants (
  bundle_id text not null references workflow_bundles (id) on delete restrict,
  capability text not null check (
    length(capability) between 1 and 64
    and capability not glob '*[^a-z0-9_.]*'
  ),
  limits_json text not null check (json_valid(limits_json) and json_type(limits_json) = 'object'),
  primary key (bundle_id, capability)
) without rowid;

CREATE TRIGGER run_capability_grants_immutable
BEFORE UPDATE ON run_capability_grants
BEGIN
  SELECT RAISE(ABORT, 'a run''s capability grants are immutable');
END;

CREATE TRIGGER run_capability_grants_not_deleted
BEFORE DELETE ON run_capability_grants
BEGIN
  SELECT RAISE(ABORT, 'a run''s capability grants are never deleted');
END;

CREATE TRIGGER workflow_bundle_grants_immutable
BEFORE UPDATE ON workflow_bundle_grants
BEGIN
  SELECT RAISE(ABORT, 'a bundle''s capability grants are immutable');
END;

CREATE TRIGGER workflow_bundle_grants_not_deleted
BEFORE DELETE ON workflow_bundle_grants
BEGIN
  SELECT RAISE(ABORT, 'a bundle''s capability grants are never deleted');
END;
