# ADR 0030 — Capabilities: a native interface the host implements, and grants on the run

**Status** · Accepted (2026-12-06), by the owner. Goes with
[ADR-0031](0031-lua-activities-over-capabilities.md) (Lua activities) and
[ADR-0032](0032-the-effect-log.md) (the effect log).

## Context

Every activity the engine runs today is a native handler: C++ that the host
registers through the extension registry, which then runs as a whole. The
engine records the handler's result, plus whatever effect evidence the handler
chooses to publish (ADR-0019). It sees nothing of what the handler did inside.

Consumers want activities written in Lua, so that a new step is a file and
not a rebuild ([ADR-0031](0031-lua-activities-over-capabilities.md)). Lua in
the engine's sandbox has no I/O, and should keep it that way. What it needs
is a narrow, native way to touch the world, which the host supplies and the
engine can see and record. This ADR names that thing a **capability**:

- the only code that touches the world, such as running a process, making an
  HTTP request, reading a file or reading the clock;
- native, implemented by the host application, never by the engine;
- reached only from an activity, never from a workflow.

The word is already in use. The extension registry's descriptors carry
`required_capabilities_`, and `registry::authorize` records a granted set per
contract (src/extension). There, "capability" names a permission. Centurion,
the first consumer to ask for this, settled the vocabulary as **one name, two
objects**:

- the **capability** is the native thing, with a name and the limits it
  understands, such as which hosts or which paths;
- a **grant** is the caller's right to call it, with limits: this run may use
  HTTP, only to these hosts.

It also settled that the grant is held by the run, not by the capability, so
two runs can use the same capability with different reach. One example is a
read-only review run beside a build run that may write to its sandbox.

**The boundary test passes.** media-vault, with no AI in it, would register
capabilities to read a file, hash it and run a thumbnail tool, and write its
ingestion steps as Lua over them. Its grants would keep a scan run read-only
while an ingest run may write to the library folder. Nothing here knows what a
model is.

## Decision

### 1. The capability interface

A capability is a C++ object the host registers in `runtime_options`, by
name:

```cpp
// centurion.engine.capability (new module)
struct capability_descriptor {
  std::string     name_;            // "process.exec", "clock"; [a-z0-9_.]{1,64}
  std::uint32_t   version_;         // the contract of its input and output
  std::string     input_schema_digest_;
  std::string     output_schema_digest_;
  std::string     limits_schema_digest_;   // what a grant may constrain
  call_default    default_;         // run_again or once (ADR-0031 §3)
};

class capability {
public:
  virtual ~capability() = default;
  virtual auto descriptor() const -> capability_descriptor const& = 0;

  // Called once per capability call. `grant` holds the limits the run was
  // granted. The capability enforces them: only it understands them.
  virtual auto call(capability_context context, json::value input, json::value grant)
      -> async::task<std::expected<capability_result, capability_failure>> = 0;
};

struct capability_result {
  json::document value_;      // what the activity's Lua receives
  json::document recorded_;   // what the effect log stores (ADR-0032 §3)
};
```

- **The capability decides what is recorded.** It returns two documents: the
  value Lua receives, and the form the effect log stores. Redaction happens in
  that boundary, before anything is written
  ([ADR-0032](0032-the-effect-log.md) §3). A capability that has nothing to
  hide returns the same document twice.
- **Credentials stay inside the capability.** A capability reads its secrets
  from the host's own configuration, never from its input, so no secret passes
  through Lua.
- **Failures are values,** with ADR-0020's shape: a code, a message, and
  whether the failure is retryable.
- `capability_context` carries the run, activity and attempt identity, the
  call's position, a cancellation token and a deadline. It carries no store
  handle: a capability doesn't write to the engine.

### 2. Grants are held by the run

- **A run's grants are part of its start request:** a list of
  `{capability, limits}`, where `limits` is JSON matching the capability's
  limits schema. They are stored with the run, as a new durable table
  `run_capability_grants`, and never change after the start.
- **A capability call is allowed only when the run holds a grant for that
  name.** The engine checks the name and passes the grant's limits to the
  capability, which enforces them. A call without a grant fails with
  `capability_not_granted`. The capability is never invoked.
- **A child run gets at most its parent's grants.** A child's start may
  narrow them by naming a subset. It may not add a capability, and it may not
  pass limits for a granted capability other than the parent's. Comparing two
  limit documents for "narrower" is the capability's business, so in this
  version a child may only drop grants, not change their limits.
  **Known limit:** a child can't narrow a grant's limits. It will matter when
  a build loop fans out over different paths, and needs a later decision
  then.
- **The host may refuse grants at start.** `runtime_options` gains a
  `grant_policy` callback that sees the caller's principal and the requested
  grants, and may refuse. That is the hook for a consumer's ceiling, such as
  "never more than read-only files for this repository". The engine has no
  policy of its own.
- **Bundles declare their grants.** A bundle's `bundle.json` may list the
  grants its runs need. A start through the bundle requests exactly those,
  subject to `grant_policy`.

### 3. Substitutes, for dry runs and tests

A host may build a runtime whose registry maps a name to a different
implementation, such as a fake that returns canned values. The engine treats
it as the capability with that name. A dry run is a run on such a runtime.
Because the effect log records which implementation answered (its descriptor
version and a host-supplied implementation label), a dry run's record never
passes for a real one.

### 4. The engine ships no capability

The engine ships the interface, the registry and the grant check. Its
`src/examples/` gain one example consumer that registers two toy capabilities
(a fake clock and a key-value lookup) and a Lua activity over them. No
capability is part of the engine's library.

### 5. One authorization rule, for native and Lua activities alike

Anything that uses a capability needs the run's grant for it, whether a Lua
activity or a native handler (decided by the owner on 2026-12-06).

- **A native contract's `required_capabilities_` are capability names,** in
  the same name space as registered capabilities. A contract that requires
  `process.exec` names the capability `process.exec`.
- **Dispatch checks the run's grants.** Before an attempt of a native contract
  starts, the worker checks that the run holds a grant for every capability
  the contract requires. If one is missing, the attempt fails with
  `capability_not_granted`, not retryable, and the handler is never called.
- **A name with no registered implementation** can still be required and
  granted, as a permission with no limits. That is how today's
  permission-style names keep working: impulsor's `impulsor.terminal`,
  `impulsor.host.codex` and `impulsor.machine`.
- **A native contract that requires no capability is unaffected.**
- **Host registration stays.** `registry::authorize` still records that the
  host admits an implementation. The run's grant now decides whether a given
  run may use it.
- **This changes behaviour for existing runs.** Every run today starts
  without grants, so every run of a contract that requires a capability would
  fail. The engine change therefore lands in step with its consumers:
  - impulsor, whose activities require the three names above, requests those
    grants when it starts runs, and bumps its engine pin in the same
    coordinated change. Otherwise its runs stop;
  - the engine's own examples and tests that declare capabilities, including
    the remote-worker contracts files, are updated in the same change.

## Implementation notes (2026-12-06)

A workflow narrows a child's grants on `lua-5.5-v11`: `grants`, a list of
capability names, on `workflow.children`'s spec and items, and in a fourth
argument to `workflow.child` and `workflow.start`. A child item stores the
names (migration 0012) and resolves them against its parent's grants when it
starts, so a name the parent doesn't hold refuses that item with
`capability_not_granted`; a refused `workflow.start` returns `nil` and the
refusal. The names join the group's digest only when present, so groups
recorded before keep their digests.


- A host can expose a narrow, recorded way to touch the world, and both
  activities and the record see the same names.
- Runs carry their reach. Two runs of the same workflow can differ in what
  they may touch, and the record says what each was allowed.
- A schema change: `run_capability_grants`, with a reversible migration
  pair, docs/schema.md and the data-model diagrams.
- The start request, the protocol's `run.start` and `bundle.json` gain a
  `grants` field. The protocol change is additive.
- Limits are opaque to the engine. A capability that enforces its limits
  badly is a host bug the engine can't catch.
- One authorization rule covers native and Lua activities, at the cost of a
  coordinated release with impulsor (§5).

## Alternatives rejected

- **Grants on the capability, set once by the host.** Every run would get the
  same reach, so a review run couldn't be kept read-only beside a build run.
- **Capabilities as engine built-ins** (a process runner, an HTTP client in
  the engine). Credentials, containment and redaction are application
  policy, and the engine would grow a dependency per capability. The
  interface is the engine's; the implementations aren't.
- **A new word.** Centurion settled "capability" for the native thing and
  "grant" for the right. The existing `required_capabilities_` already names
  the same things, so a second word would split one vocabulary in two.

## References

- [ADR-0019](0019-intent-gates-dispatch.md) (effect evidence),
  [ADR-0020](0020-call-options-and-failures-as-values.md) (failures as values),
  [ADR-0015](0015-child-workflows-and-fan-out.md) (child runs),
  [ADR-0029](0029-lua-modules-frozen-with-the-run.md) (Lua modules),
  [ADR-0031](0031-lua-activities-over-capabilities.md),
  [ADR-0032](0032-the-effect-log.md).
- `src/extension/` (the registry and contract authorization), `src/runtime/`
  (`runtime_options`), `src/store/` (runs).
- Centurion's direction:
  [Capabilities and grants](https://github.com/locumipsum/centurion/blob/main/docs/direction.md#capabilities-and-grants).
