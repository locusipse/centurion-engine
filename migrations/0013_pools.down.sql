-- Reverts 0013_pools: nothing is limited by a pool any more. Activities keep the
-- `uses` in their call's options, which nothing then reads, and a deadline that
-- already moved stays where it is.
DROP TRIGGER activity_attempts_release_pool_slots;
DROP TRIGGER activities_pool_request_on_status;
DROP TRIGGER activities_pool_request_on_insert;
DROP INDEX run_resource_budgets_pool_waiting_idx;
ALTER TABLE run_resource_budgets DROP COLUMN pool_waiting_since;
DROP TRIGGER workflow_bundle_pools_not_deleted;
DROP TRIGGER workflow_bundle_pools_immutable;
DROP TABLE workflow_bundle_pools;
DROP TABLE pool_workers;
DROP TABLE pool_request_slots;
DROP TABLE pool_requests;
DROP TABLE resource_pools;
