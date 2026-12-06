# ADR 0027 — A daemon's own-uid callers are principals by scope

**Status** · Accepted (2026-12-05). Supersedes the principal format in
[ADR-0014](0014-shared-engine-daemon.md#principals-and-isolation); the rest
of ADR-0014 stands.

## Context

[ADR-0014](0014-shared-engine-daemon.md) names a socket caller
`unix:<uid>:<scope>`: the peer's uid, from the socket's credentials, and the
scope from `hello`. Phase 1 admits only the daemon's own uid. Everything
else that names a principal uses plain names:

- `centurion-workflow --principal alice`, in-process, owns and reads runs as
  `alice`;
- `bundle.json` authorizes plain names (`"authorized_principals": ["alice",
  "bob"]`), and a bundle is written before anyone knows which uid will serve
  it;
- Centurion and impulsor call the engine in-process with their own plain
  principals.

So the two ways in disagree. A run started over the socket by scope `alice`
is owned by `unix:501:alice`, which `--principal alice` reading the file
doesn't own. A bundle can't authorize a socket caller at all, because it
can't name the uid. The shared-daemon example had to start its socket-followed
run as `--principal unix:<uid>:carol` to get around this. Phase 2's client
mode, where the CLI starts runs through the daemon when one is present and
keeps reading the file directly, would make the mismatch a daily one: a run
started with `--wait` through the daemon would vanish from `run show`.

## Decision

**A peer whose uid is the daemon's effective uid is the principal `<scope>`.**
The scope is the one in `hello` (`[a-z0-9._-]{1,64}`, default `default`).
The daemon sends that principal in `welcome`, as before.

- `--principal alice` in-process and scope `alice` over the socket are the
  same owner. A run started either way is visible and controllable either
  way.
- `bundle.json`'s plain names authorize socket callers unchanged.
- The security boundary doesn't move. Phase 1 admits only the daemon's uid,
  and any process of that uid could already claim any scope, or open the
  database file and act as any principal. The scope was always bookkeeping
  within one uid (ADR-0014).
- **Other uids keep the prefix.** When the daemon admits other uids
  (`--allow-uid`, a later option), each is `unix:<uid>:<scope>`, so another
  user can never act as one of the daemon user's principals. A plain name
  never contains `:` (the scope's alphabet excludes it), so the two forms
  can't collide.
- **Client mode passes `--principal` as the scope.** While a daemon serves
  the database, a start with a `--principal` the scope alphabet can't carry
  (an upper-case letter, a space, a colon) is refused with a message naming
  the rule. Such a principal still works in-process when no daemon serves
  the file, and for reads, which keep reading the file directly.

## Consequences

- One user's callers share one namespace of principals, whichever way they
  reach the engine. Client mode needs no translation, and read-only commands
  keep reading the file directly, as ADR-0014 says.
- Runs a phase 1 daemon recorded for `unix:<uid>:<scope>` owners keep those
  owners. Phase 1 shipped on 2026-12-05 with no consumer yet, so there is
  nothing to migrate.
- `welcome`'s principal for the daemon's own uid is the bare scope. The
  golden `welcome` frame keeps `unix:501:app`: it pins the encoding of the
  field, which still carries a `unix:` principal for other uids.

## References

- [ADR-0014](0014-shared-engine-daemon.md), principals and isolation.
- [ADR-0003](0003-generic-run-ownership.md), run ownership.
- [docs/protocol.md](../protocol.md), the handshake.
- `src/transport/server.cpp` (the handshake), the shared-daemon example.
