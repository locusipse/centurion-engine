-- Pools of slots (`lua-5.5-v12`): a limit on how many activities and outside
-- callers run at once, shared by everything that uses one database.
--
-- A host sets the pools and their capacities. An activity names what it uses in
-- its call's options (`retry_policy_json.$.uses`); a request for those slots
-- exists while the activity is pending or an attempt of it is running, and is
-- kept afterwards with how long it waited: one row for each activity, however
-- many attempts it takes. A caller outside a run holds a request of its own, on
-- a lease, and its row goes when it does. `position` is the order of the queue.
CREATE TABLE resource_pools (
  name text primary key not null check (length(name) between 1 and 64 and name not glob '*[^a-z0-9_.-]*'),
  capacity integer not null check (capacity > 0)
) without rowid;

CREATE TABLE pool_requests (
  position integer primary key autoincrement,
  activity_id text references activities (id) on delete restrict,
  attempt_id text references activity_attempts (id) on delete restrict,
  holder_id text,
  label text,
  state text not null check (state in ('waiting', 'held', 'released')),
  queued_at integer,
  -- While the request waits for a slot and could start but for it: since when.
  blocked_since integer,
  -- How long this request has waited for a slot, and how long the activity's
  -- earlier ones did.
  waited_ms integer not null default 0 check (waited_ms >= 0),
  earlier_waited_ms integer not null default 0 check (earlier_waited_ms >= 0),
  granted_at integer,
  released_at integer,
  lease_expires_at integer,
  check ((activity_id is null) = (holder_id is not null)),
  check ((activity_id is null) = (lease_expires_at is not null))
);

CREATE TABLE pool_request_slots (
  position integer not null references pool_requests (position) on delete cascade,
  pool text not null check (length(pool) between 1 and 64 and pool not glob '*[^a-z0-9_.-]*'),
  slots integer not null check (slots > 0),
  primary key (position, pool)
) without rowid;

CREATE UNIQUE INDEX pool_requests_one_open_per_activity_idx
ON pool_requests (activity_id) WHERE activity_id IS NOT NULL AND state <> 'released';
CREATE UNIQUE INDEX pool_requests_holder_idx ON pool_requests (holder_id) WHERE holder_id IS NOT NULL;
CREATE INDEX pool_requests_state_idx ON pool_requests (state, position);
CREATE INDEX pool_requests_lease_idx ON pool_requests (lease_expires_at) WHERE lease_expires_at IS NOT NULL;
CREATE INDEX pool_requests_blocked_idx ON pool_requests (position) WHERE blocked_since IS NOT NULL;
CREATE INDEX pool_requests_attempt_idx ON pool_requests (attempt_id) WHERE state = 'held';

-- What each worker serves (`served_json`), which of it it has room for now
-- (`room_json`), and the bytes it reserves for an attempt, when it sets them. A
-- request is waiting for a slot while a worker serves it, and holds its place
-- while one has room. Refreshed by claims and heartbeats; it expires like a lease.
CREATE TABLE pool_workers (
  worker_id text primary key not null,
  served_json text not null check (json_valid(served_json)),
  room_json text not null check (json_valid(room_json)),
  contracts_json text not null check (json_valid(contracts_json)),
  result_bytes integer,
  evidence_bytes integer,
  expires_at integer not null
) without rowid;

-- What each of a bundle's steps may take at most, from its manifest.
CREATE TABLE workflow_bundle_pools (
  bundle_id text not null references workflow_bundles (id) on delete restrict,
  pool text not null check (length(pool) between 1 and 64 and pool not glob '*[^a-z0-9_.-]*'),
  slots integer not null check (slots > 0),
  primary key (bundle_id, pool)
) without rowid;

CREATE TRIGGER workflow_bundle_pools_immutable
BEFORE UPDATE ON workflow_bundle_pools
BEGIN
  SELECT RAISE(ABORT, 'a bundle''s pools are immutable');
END;

CREATE TRIGGER workflow_bundle_pools_not_deleted
BEFORE DELETE ON workflow_bundle_pools
BEGIN
  SELECT RAISE(ABORT, 'a bundle''s pools are never deleted');
END;

-- While any request of a root run's tree waits for a slot: since when. The
-- run's deadline moves by that long when the wait ends.
ALTER TABLE run_resource_budgets ADD COLUMN pool_waiting_since integer;
CREATE INDEX run_resource_budgets_pool_waiting_idx
ON run_resource_budgets (run_id) WHERE pool_waiting_since IS NOT NULL;

-- The queue follows the activity's own state, so that no path that schedules,
-- settles, retries, cancels or recovers an activity can miss it.
CREATE TRIGGER activities_pool_request_on_insert
AFTER INSERT ON activities
WHEN new.status = 'pending' AND json_type(new.retry_policy_json, '$.uses') = 'object'
BEGIN
  INSERT INTO pool_requests (activity_id, state, queued_at) VALUES (new.id, 'waiting', new.created_at);
  INSERT INTO pool_request_slots (position, pool, slots)
  SELECT request.position, uses.key, uses.value
  FROM pool_requests AS request, json_each(new.retry_policy_json, '$.uses') AS uses
  WHERE request.activity_id = new.id AND request.state = 'waiting';
END;

-- An activity that comes back to pending keeps its place in the line, unless it
-- backed off before a retry: then it goes to the back, with a new position.
CREATE TRIGGER activities_pool_request_on_status
AFTER UPDATE OF status ON activities
WHEN new.status <> old.status AND new.status <> 'running' AND json_type(new.retry_policy_json, '$.uses') = 'object'
BEGIN
  UPDATE pool_requests SET state = 'released', released_at = new.completed_at
  WHERE activity_id = new.id AND state <> 'released';
  UPDATE pool_requests
  SET state = 'waiting', earlier_waited_ms = earlier_waited_ms + waited_ms, waited_ms = 0,
    attempt_id = NULL, queued_at = NULL, granted_at = NULL, released_at = NULL
  WHERE activity_id = new.id AND new.status = 'pending' AND old.status <> 'waiting_retry';
  INSERT INTO pool_requests (activity_id, state, earlier_waited_ms)
  SELECT activity_id, 'waiting', earlier_waited_ms + waited_ms
  FROM pool_requests
  WHERE activity_id = new.id AND new.status = 'pending' AND old.status = 'waiting_retry';
  INSERT INTO pool_request_slots (position, pool, slots)
  SELECT request.position, uses.key, uses.value
  FROM pool_requests AS request, json_each(new.retry_policy_json, '$.uses') AS uses
  WHERE request.activity_id = new.id AND request.state = 'waiting' AND new.status = 'pending'
    AND old.status = 'waiting_retry';
  DELETE FROM pool_requests WHERE activity_id = new.id AND state = 'released' AND new.status = 'pending';
END;

-- An attempt gives its slots back however it ends.
CREATE TRIGGER activity_attempts_release_pool_slots
AFTER UPDATE OF status ON activity_attempts
WHEN old.status = 'running' AND new.status <> 'running'
BEGIN
  UPDATE pool_requests SET state = 'released', released_at = new.completed_at
  WHERE attempt_id = new.id AND state = 'held';
END;

-- Activities that name pools already, as after this migration was reverted: each
-- gets its request again, so none passes a pool. A waiting one joins the line, a
-- running one holds its slots, and the others keep theirs for when they return.
INSERT INTO pool_requests (activity_id, attempt_id, state, queued_at, granted_at)
SELECT activity.id, attempt.id,
  CASE activity.status WHEN 'pending' THEN 'waiting' WHEN 'running' THEN 'held' ELSE 'released' END,
  CASE activity.status WHEN 'pending' THEN activity.created_at END,
  attempt.started_at
FROM activities AS activity
LEFT JOIN activity_attempts AS attempt ON attempt.activity_id = activity.id AND attempt.status = 'running'
WHERE activity.status IN ('pending', 'running', 'waiting_retry', 'reconciliation_required')
  AND json_type(activity.retry_policy_json, '$.uses') = 'object'
ORDER BY activity.created_at, activity.id;

INSERT INTO pool_request_slots (position, pool, slots)
SELECT request.position, uses.key, uses.value
FROM pool_requests AS request
INNER JOIN activities AS activity ON activity.id = request.activity_id,
  json_each(activity.retry_policy_json, '$.uses') AS uses;
