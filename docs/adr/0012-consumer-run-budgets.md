# ADR 0012 — Consumers set a run's resource budget

**Status** · Accepted

## Context

Every root run has a resource budget, frozen when it is created
(`run_resource_budgets`, migration 0023). The budget limits:
- the canonical input, result and evidence bytes of its activities;
- live activity attempts;
- the number of attempts admitted;
- the time until which new attempts are admitted.

The store accepts any budget within its validator's bounds:
- up to 65,536 attempts;
- 1 GiB for each byte class;
- a deadline of up to 24 hours.

Each budget value records its provenance: `defaults`, `profile` or `invocation`.

The runtime never passes one. `start_bundle_run` uses
`store::default_admission_snapshots()`. `start_script_run` and the script
path of `centurion-workflow` pass `"{}"`, which the store resolves to the
same compiled defaults:

| Limit | Default |
|---|---|
| attempts | 16 |
| live attempts | 4 |
| input, result, evidence bytes | 1 MiB each |
| run deadline | 30 minutes |

Those defaults suit a short workflow. They stop herdr-prompter's runs:
- T-071 chat B needs 18 activities before any repeat. Chat A needs 14
  without repeats and up to 22 with them.
- The runs take more than an hour of waiting on agents.

herdr-prompter's scenario tests already hit the attempt ceiling. Since
there is no consumer-facing way to raise it, a scenario can't run to
completion.

A second, related defect showed up in the same test: when a run's budget is
exhausted, the claim fails with `conflict` ("shared run resource budget is
exhausted"). The scheduler reports that as its own failure
(`runtime::stop` returns it), and the run stays `running`, waiting for an
activity that will never be claimed. An exhausted budget should end the run
with a classified failure, not stall it.

Options considered:
1. **Raise the compiled defaults.** It's one line, but it changes every
   consumer's limits at once, and no default suits both a ten-second
   workflow and a two-hour test.
2. **Let each start request carry a budget** (`invocation`), and let the
   runtime carry a default for its starts (`profile`). The store already
   validates and records both.
3. **Let a bundle's manifest declare its budget.** A bundle author would
   decide what a run may consume, which belongs to whoever starts it. It
   would also make the frozen bundle carry deployment policy.

## Decision

Adopt option 2.

- **A new `runtime::run_budget` type**, a public struct with:
  - `input_bytes`, `result_bytes`, `evidence_bytes`;
  - `activity_concurrency`, `attempt_ceiling`;
  - `run_deadline` (a duration).

  Each value is optional; an unset value keeps the compiled default. The
  bounds are the store validator's.
- **`runtime_options::budget_`**: the runtime's default for the root runs it
  starts. Values set here record provenance `profile`.
- **`bundle_start::budget_` and `script_start::budget_`**: per-start
  overrides. Values set here record provenance `invocation`, and they win
  over the profile.
- **The runtime builds the canonical policy and budget snapshots**, with the
  fingerprint the validator checks, through one store function that both
  start paths and `centurion-workflow` use. The policy part (startup, idle
  and shutdown times) is unchanged.
- **Out-of-bounds values are refused at start** with `invalid`, naming the
  value and its bound. They are never clamped.
- **Child runs inherit their root's budget**, as they do today.
- **An exhausted budget fails the activity, and through it the run**, with
  error code `resource_exhausted`. The error JSON names the ceiling reached
  and its value. A deadline that has passed fails it the same way, with
  `run_deadline_exceeded`. Neither is retried.

No schema change and no new engine version: the stored documents keep
their shape, and replay doesn't read them.

## Consequences

- herdr-prompter's `prompter run` can give each scenario run a budget sized
  for it. For example: attempts in the hundreds, a deadline of a few hours,
  and results of a few MiB, since screen captures are evidence. The run's
  frozen record shows which values came from where.
- `centurion-workflow` gains a way to pass a budget once its run command
  takes the flags. This ADR doesn't add them.
- A stalled run on an exhausted budget becomes a failed run that an
  operator can see and a consumer can map to an outcome.
- The 24-hour bound on the run deadline remains. A longer campaign is
  several runs, which herdr-prompter already does per chat group.
- Every consumer's budget becomes its own responsibility: a generous
  profile admits more work per run.

## References

- `src/store/detail.cppm` (`validate_admission_snapshots`,
  `bounded_default_admission_snapshots`), `src/store/activity.cpp`
  (the claim's budget check), `src/runtime/bundles.cpp` (the start paths).
- [extraction plan](../extraction-plan.md), gaps G5 and G10.
- herdr-prompter's scenario tests (the C4 PR), where the T-071 B scenario
  stops at the attempt ceiling.
