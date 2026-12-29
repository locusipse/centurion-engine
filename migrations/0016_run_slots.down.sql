-- Reverts 0016_run_slots: no run holds code for a slot any more. Refused once a
-- run does, since the copy is kept for good and an open run needs it: restore the
-- backup made before the upgrade instead.
CREATE TEMP TABLE slot_copies_left (
  held integer NOT NULL CONSTRAINT a_run_keeps_its_copy_of_a_slot CHECK (held = 0)
);
INSERT INTO slot_copies_left SELECT count(*) FROM workflow_run_slots;
DROP TABLE slot_copies_left;

DROP TRIGGER workflow_run_slots_not_deleted;
DROP TRIGGER workflow_run_slots_immutable;
DROP TABLE workflow_run_slots;
