-- ADR-0020: a pass fails every pending or retrying activity whose call's timeout has passed. This index serves
-- that scan and the scheduler's next deadline; only activities with a deadline that can still pass are in it.
CREATE INDEX activities_timeout_idx
  ON activities (timeout_at)
  WHERE timeout_at IS NOT NULL AND status IN ('pending', 'waiting_retry');
