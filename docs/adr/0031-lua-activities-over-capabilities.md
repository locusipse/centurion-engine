# ADR 0031 — Lua activities over capabilities, retried call by call

**Status** · Accepted (2026-12-06), by the owner. Builds on
[ADR-0030](0030-capabilities-and-grants-on-the-run.md) (capabilities) and
records its calls in [ADR-0032](0032-the-effect-log.md) (the effect log).

## Context

A workflow is deterministic Lua, frozen per run and replayed on every
evaluation. Everything non-deterministic happens in an activity, and every
activity today is a native handler. Adding a step therefore means writing
C++ and rebuilding the host.

Consumers want to write activities in Lua. Temporal draws the same line: an
activity is where non-deterministic work happens, so activity code is not
replayed. It runs once per attempt and may do I/O. Here that I/O goes through
the host's capabilities (ADR-0030), and nothing else. The layers become:

1. **A workflow:** deterministic Lua that calls activities. It is unchanged
   by this ADR.
2. **A Lua activity:** non-deterministic Lua, run once per attempt, which may
   use other Lua modules and calls the capabilities its run was granted.
3. **A capability:** native code that touches the world.

A workflow reaches a capability only through an activity.

Retrying such an activity needs care. The engine's rule for a native handler
is all-or-nothing (ADR-0020): a dispatched `at_most_once` or `reconcilable`
activity is parked for reconciliation, never retried. A Lua activity can make
several capability calls, some harmless to repeat and some not. Centurion
settled how it retries: the activity is the retry unit, but each capability
call carries its own rule. Those rules need the effect log
([ADR-0032](0032-the-effect-log.md)), which records each call as it happens.

**The boundary test passes.** media-vault could write `ingest_photo.lua`
over its `file.read`, `image.hash` and `process.exec` capabilities, retried
without hashing twice and without running an import that already finished.

## Decision

### 1. A Lua activity is an activity contract with a Lua source

- **The host registers it** like any contract, by namespace, name and
  version, with a Lua source in place of a C++ factory:
  `registry::register_lua_activity(descriptor, source)`. A bundle may also
  carry Lua activities (ADR-0029's layout); the bundle names which of its
  files are activities.
- **Workflows call it as they call any activity,** with
  `workflow.activity(...)` and ADR-0020's options. The workflow host surface
  doesn't change, and no workflow engine version is needed.
- **Its contract's effect class is `idempotent`.** Repeating the activity is
  made safe call by call (§3), so the engine retries it under the workflow's
  retry policy, rather than parking it whenever it was dispatched. Only a
  once call whose outcome is unclear parks it or fails it (§3, rule 4).

- **Not retrying is the author's choice.** An activity fails as not
  retryable with ADR-0020's failure values. The engine sets no rule about
  which failures an activity should retry, for example after a bad reply from
  a capability.

### 2. The activity sandbox

- **A fresh Lua state per attempt.** The standard library of `lua-5.5-v5`
  (ADR-0007), JSON and regular expressions (ADR-0008). No `io` or `os`, no
  clock, and no randomness except through capabilities.
- **The activity's surface:**

  ```lua
  -- input: the activity's input, decoded
  local out = capability.call("process.exec", {argv = {...}, stdin = prompt}, {
    again = true,          -- override the capability's default of once
  })
  local now = capability.call("clock", {}, {fresh = true})
  return {summary = out.stdout}   -- the activity's result
  ```

  `capability.call(name, input, options)` returns the capability's value, or
  raises a failure value (ADR-0020's shape) that `pcall` can catch.
  `require(name)` loads modules as in [ADR-0029](0029-lua-modules-frozen-with-the-run.md).
- **Limits per activity:** memory and instruction ceilings, set at
  registration with engine defaults larger than a workflow evaluation's, and
  the wall-clock limits from ADR-0020's `attempt_timeout_ms` and
  `timeout_ms`. A limit hit fails the attempt with `resource_exhausted`,
  retryable under the workflow's policy.
- **Its own version line.** The activity surface is versioned apart from the
  workflow surface, starting at `lua-5.5-activity-v1`. A Lua activity
  declares the version it was written for, and new functions land on a new
  version, as for workflows.

### 3. Retries: the activity is the unit, each call has a rule

A retry starts the activity's Lua from the top, in a new attempt. Each
`capability.call` in it then follows these rules, in this order:

1. **A finished call is memoized by default, whatever the capability.** If an
   earlier attempt of this activity finished a call at the same position in
   the call order with the same input, the call returns that recorded value,
   without calling the capability. So the activity carries on from where it
   failed, on the inputs it saw the first time. The match is
   `(position, input digest)`, so two identical calls in one attempt stay
   distinct.
2. **`fresh = true` turns that off for the call.** It runs again on a retry,
   for example to read the latest version of a file.
3. **An unfinished call counts as never started.** A call recorded as
   started, with no result, runs again.
4. **Except a once call.** A call that changes something outside can be
   marked `once = true`. If an earlier attempt started it and recorded no
   result, its outcome is unclear, and it is not run again blindly:
   - with a `check` function in its options, the engine runs the check first.
     The check returns `{happened = false}`, and the call runs; or
     `{happened = true, value = …}`, and the call returns that value, recorded
     as the call's result;
   - without a check, the activity **parks or fails**, and that is
     configurable (decided by the owner on 2026-12-06). The run sets the
     default at its start, and a call can override it with
     `unclear = "park"` or `"fail"`. The overall default is park: the
     activity waits in `reconciliation_required` for the run's owner, as a
     parked native activity does, and a park timeout, set on the run, turns
     it into a fail. A fail is `effect_outcome_unknown`, not retryable. A run
     with nobody watching, such as one in CI, sets fail.
5. **Each capability carries a default.** Its descriptor says `run_again` or
   `once` (ADR-0030). A call inherits it unless it says `once = true` or
   `again = true`. A clock defaults to run again; a capability that changes
   something outside, such as running an arbitrary process, defaults to once.

- **Latency comes from each call's own record.** The effect log times every
  call when it runs. A memoized call keeps its original timing, so a retry
  that mixes recorded and fresh calls reports true latencies.
- **Every attempt is kept** in the effect log, memoized calls included (as
  references to the call they reuse), so the cost of retries stays visible.
- **The source is pinned at the first attempt.** Each attempt records the
  digest of the activity source and of every module it loaded. A retry runs
  the source the first attempt ran, even if the host has since registered a
  new one. That is what makes memoization by position meaningful.

### 4. Where a Lua activity runs

In the engine's worker, on the activity executor, like a native handler. A
remote worker (ADR-0014) serving Lua activities is not part of this
decision.

## Implementation notes (2026-12-06)

Built as decided, with these choices where the decision left room:

- **Not built yet:** Lua activities carried by a bundle (§1); the host
  registers them. A remote worker doesn't serve them (§4).
- **The code is pinned per activity,** at its first attempt, in
  `activity_lua_sources` and `activity_lua_modules` (migration 0011). Every
  attempt runs the pinned code, so the attempts don't each record its
  digests again.
- **Failure values are tables** on the activity surface,
  `{code, message, retryable}`, as every value there is decoded. ADR-0020's
  workflow surface keeps its JSON strings.
- **A capability that throws** has an outcome nobody saw: the call fails
  with `capability_error`, retryable, and its record stays `started`, so a
  retry applies the call's rule.
- **A check may call capabilities.** Those calls are recorded like any
  other and take their positions before the call they check.
- **Parking whatever the effect class:** a handler's result can ask to park
  (`execution_result::park_`), and the store honours it for an `idempotent`
  activity too. The park's deadline is in `activity_park_deadlines`, and the
  scheduler fails an expired park with `effect_outcome_unknown`.
- **Default ceilings:** 64 MiB of Lua memory and 100 million instructions
  per attempt, against 4 MiB and 1 million for a workflow evaluation.
- **Threads:** the Lua runs on a thread of its own and blocks on each call,
  which runs on the runtime's Lua executor; the effect log's writes go
  through the store's executor. The runtime keeps one thread for every
  attempt the registered Lua activities may run at once.

## Consequences

- A host can add steps as Lua files over a small set of native capabilities.
  An agent can write one too: grants bound what it can reach, the activity
  limits stop runaway code, and a dry run against substitute capabilities
  (ADR-0030 §3) shows what it would do.
- A failed activity resumes in effect where it failed, without paying again
  for what finished, and without repeating a once call blindly.
- The memoize rule depends on the effect log holding the values of finished
  calls for as long as the activity can be retried (ADR-0032 §4).
- Memoization by position assumes the activity calls capabilities in the same
  order for the same inputs. An activity that branches on a fresh call changes
  its later positions, and those calls run again. That is safe, though it can
  cost more.

## Alternatives rejected

- **Replay activity Lua like workflow Lua.** That would forbid the I/O that
  is the point of an activity, and drag every capability result into the
  workflow history.
- **Memoize nothing, retry the whole activity.** A retry would pay again for
  every model call or expensive read that already finished.
- **Opt-in memoizing per capability, and a safe-to-repeat declaration the
  activity inherits.** Centurion considered these and replaced them with the
  rules above: memoized by default, fresh and once per call, a default per
  capability.
- **Never resume a failed activity partway.** It is simpler, but it makes
  once calls unsafe to retry at all.

## References

- [ADR-0007](0007-lua-v5-standard-library-and-json.md),
  [ADR-0008](0008-regular-expressions-over-re2.md) (the standard library),
  [ADR-0019](0019-intent-gates-dispatch.md) (intents),
  [ADR-0020](0020-call-options-and-failures-as-values.md) (retry policy and
  failures), [ADR-0029](0029-lua-modules-frozen-with-the-run.md) (modules), [ADR-0030](0030-capabilities-and-grants-on-the-run.md),
  [ADR-0032](0032-the-effect-log.md).
- `src/lua/` (the sandbox), `src/activity/` (the worker), `src/extension/`
  (registration).
- Centurion's direction:
  [Lua activities and retries](https://github.com/locumipsum/centurion/blob/main/docs/direction.md#lua-activities-and-retries).
