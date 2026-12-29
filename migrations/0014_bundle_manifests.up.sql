-- Bundle manifests: what a bundle says about itself, kept with it, and what
-- admits its starts. A bundle installed before this has no row and is started by
-- no one; its definition and its runs are untouched.
CREATE TABLE workflow_bundle_manifests (
  bundle_id text primary key not null references workflow_bundles (id) on delete restrict,
  manifest_json text not null check (json_valid(manifest_json) and json_type(manifest_json) = 'object')
) without rowid;

CREATE TRIGGER workflow_bundle_manifests_immutable
BEFORE UPDATE ON workflow_bundle_manifests
BEGIN
  SELECT RAISE(ABORT, 'a bundle''s manifest is immutable');
END;

CREATE TRIGGER workflow_bundle_manifests_not_deleted
BEFORE DELETE ON workflow_bundle_manifests
BEGIN
  SELECT RAISE(ABORT, 'a bundle''s manifest is never deleted');
END;

-- The runs that were open here. They, and the runs they start, may still start
-- child bundles that have no manifest, so that each ends as it began.
CREATE TABLE workflow_runs_before_manifests (
  run_id text primary key not null references workflow_runs (id) on delete restrict
) without rowid;

INSERT INTO workflow_runs_before_manifests (run_id)
SELECT id FROM workflow_runs WHERE status NOT IN ('completed', 'failed', 'cancelled', 'nondeterministic');

-- The input a child's run is created with, when resolving the child filled it in.
-- `input_json` stays what the parent gave.
ALTER TABLE workflow_child_items ADD COLUMN run_input_json text
  CHECK (run_input_json IS NULL OR json_valid(run_input_json));
