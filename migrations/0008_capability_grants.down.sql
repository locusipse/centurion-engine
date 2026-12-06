-- Reverts 0008_capability_grants: runs and bundles go back to holding no grants.
DROP TRIGGER workflow_bundle_grants_not_deleted;
DROP TRIGGER workflow_bundle_grants_immutable;
DROP TRIGGER run_capability_grants_not_deleted;
DROP TRIGGER run_capability_grants_immutable;
DROP TABLE workflow_bundle_grants;
DROP TABLE run_capability_grants;
