# ADR 0033 — The engine boundary: nothing specific to AI

**Status** · Accepted by the owner on 2026-12-07, recording a decision made
on 2026-12-05 in this repository's CLAUDE.md. Written on 2026-12-07; it
decides nothing new. Where the decision was recorded:

- this repository's agent guide, CLAUDE.md § Rules, "Engine boundary",
  added in commit `c041cf0` (2026-12-05), merged in pull request #72
  (`docs/align-with-direction`); the rule is now also in
  [AGENTS.md](../../AGENTS.md) § Rules;
- Centurion's [direction](https://github.com/locusipse/centurion/blob/main/docs/direction.md)
  § Direction (the centurion-engine row of the repository table, and "The
  engine-boundary test") and § Invariants, adopted in centurion pull request
  #22 (2026-12-05);
- the workspace guide, § Working across repositories, "The engine-boundary
  test".

## Context

The engine was extracted from Centurion, whose product is agent loops: model
calls and tools run as activities of Lua workflows. Its consumers are not all
like that. impulsor drives interactive coding agents from Lua scenarios, and
media-vault, a Swift macOS app with no AI in it, runs library scans, ingestion
and thumbnail work on its own durable runtime and is a target consumer of the
engine ([use cases](../use-cases.md#the-consumers)).

Each feature Centurion's loops need could land in the engine, where every
consumer would get it, or in Centurion. Without a rule, the engine's public
API, schema and host surfaces would fill with the vocabulary of one consumer:
models, prompts, token counts, tool calls. Every such word would be a
contract the other consumers carry and the engine must keep stable.

## Decision

1. The engine never learns the words model, prompt, token or tool: they
   are not concepts of its public API, its schema, its Lua host surfaces or
   its commands.
2. The test for a feature is media-vault: if an application with no AI in it
   could not use the feature, the feature belongs in Centurion, not in the
   engine.
3. Where agent loops need something from the engine, the engine provides the
   general mechanism and the consumer supplies the AI-specific part. As
   Centurion's direction records, the engine ships the capability interface
   and examples, and no capability of its own
   ([ADR-0030](0030-capabilities-and-grants-on-the-run.md),
   [ADR-0032](0032-the-effect-log.md)).

## Consequences

- A proposal for the engine says how an application with no AI in it would
  use the feature. An ADR that cannot is a Centurion decision instead.
- Model calls, tool calls, prompts and their records live in Centurion, as
  activities and capabilities it implements over the engine's interfaces.
- Some features Centurion needs (pushed progress, longer runs, cheaper
  evaluation of long runs) are general and pass the test; they are
  listed in [use cases](../use-cases.md#not-supported-yet) without naming
  who needs them first.
- The rule costs some convenience: an AI-specific shortcut that would be
  simpler inside the engine is built in Centurion on general parts.

## References

- [AGENTS.md](../../AGENTS.md) § Rules, "Engine boundary".
- Centurion [direction](https://github.com/locusipse/centurion/blob/main/docs/direction.md).
- [ADR-0030](0030-capabilities-and-grants-on-the-run.md),
  [ADR-0031](0031-lua-activities-over-capabilities.md),
  [ADR-0032](0032-the-effect-log.md).
- [Use cases](../use-cases.md), media-vault's row.
