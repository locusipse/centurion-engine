-- Reverts 0012_child_grants: child items no longer name the grants they hold.
-- A child already started keeps what it was granted.
ALTER TABLE workflow_child_items DROP COLUMN grant_names_json;
