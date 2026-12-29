-- Reverts 0014_bundle_manifests: no bundle has a manifest and nothing is held to
-- one. Bundles installed with a manifest stay, with their grants and pools. A
-- child that had not started yet starts with the input its parent gave.
ALTER TABLE workflow_child_items DROP COLUMN run_input_json;
DROP TABLE workflow_runs_before_manifests;
DROP TRIGGER workflow_bundle_manifests_not_deleted;
DROP TRIGGER workflow_bundle_manifests_immutable;
DROP TABLE workflow_bundle_manifests;
