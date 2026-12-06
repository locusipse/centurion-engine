-- Narrowed child grants (ADR-0030 §2, `lua-5.5-v11`): the capabilities a child
-- item may hold, by name.
--
-- A child run holds at most its parent's grants. Without names it holds all of
-- them, as before; with names it holds only the parent's grants of those
-- capabilities, with the parent's limits. The names are fixed when the group
-- is requested, and resolved against the parent's grants when the child
-- starts: a name the parent doesn't hold refuses the item. An array, sorted
-- and without repeats; an empty one drops every grant.
ALTER TABLE workflow_child_items ADD COLUMN grant_names_json text check (
  grant_names_json is null or (json_valid(grant_names_json) and json_type(grant_names_json) = 'array')
);
