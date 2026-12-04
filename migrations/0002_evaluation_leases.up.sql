-- ADR-0018: a run being evaluated carries an evaluation lease. Only an expired lease, or none, lets another
-- process take the run back. The lease is set by the claim (runnable -> running) and renewed while a slow
-- evaluation runs; the trigger clears it whenever a run leaves `running`, so no path can leave one behind.
ALTER TABLE workflow_runs ADD COLUMN evaluation_owner text;
ALTER TABLE workflow_runs ADD COLUMN evaluation_lease_expires_at integer;

CREATE TRIGGER workflow_runs_clear_evaluation_lease
after update of status on workflow_runs
for each row
when old.status = 'running' and new.status <> 'running'
begin
  update workflow_runs
  set evaluation_owner = null, evaluation_lease_expires_at = null
  where id = new.id;
end;

CREATE INDEX workflow_runs_evaluation_lease_idx
on workflow_runs (evaluation_lease_expires_at)
where status = 'running';
