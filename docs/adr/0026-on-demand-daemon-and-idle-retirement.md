# ADR 0026 — An on-demand daemon that retires when idle

**Status** · Accepted (2026-12-10). Amended on 2026-12-08, before
acceptance, at the owner's request: a client may **hold** the daemon up
([Holds](#holds)), so that a connected viewer such as Centurion Explorer
keeps it from retiring.

Extends [ADR-0014](0014-shared-engine-daemon.md).

## Context

[ADR-0014](0014-shared-engine-daemon.md) makes `serve` the engine daemon:
the single owner of run evaluation for one database. It takes the daemon
lock (`flock` on `<database>.serve.lock`) and listens on `<database>.sock`.
A binary's commands become clients when the lock is held, and `--local`
forces in-process evaluation. That gives two ways to run: in-process, or
against a daemon someone started and keeps up.

Centurion wants a third, which its previous daemon had
(Centurion ADR-0049, ADR-0050, ADR-0051 and ADR-0053, at the tag
[`legacy/daemon-final`](https://github.com/locusipse/centurion/tree/legacy/daemon-final/docs/adr)).
A command that needs a daemon **starts one when none is running**, joins
it, and the daemon **retires after an idle cooldown**. The user never
manages a process, yet runs still have one owner that pushes events and
fires timers while work is live. Centurion's owner chose this for the
rebuilt `centuriond`
([Centurion ADR-0058](https://github.com/locusipse/centurion/blob/main/docs/adr/0058-centurion-consumes-centurion-engine.md),
decision 7).

Nothing about it is specific to AI. media-vault's CLIs (`mediavault run`)
could start the workspace daemon the same way instead of asking the user to
launch the app. So it belongs in the engine.

The old design's lessons still hold:

- **The kernel lock is the only authority on liveness.** A pid is never
  proof that an owner is alive, because pids are recycled. The lock is
  released when the owner exits by any means.
- **Only the lock holder may reclaim a stale socket.** A live owner holds
  the lock, so its socket can't be taken from it.
- **The owner publishes last.** A caller waiting for readiness has a
  deadline; the owner doesn't. An owner that fails releases the lock having
  published nothing, so the next caller can become the owner.
- **Idle is not "nothing runnable".** A host may still hold a timer that
  hasn't fired or work it hasn't reconciled. A parked interaction and a
  passive follower are not reasons to stay up.
- **Someone watching is a reason to stay up, if they say so.** A viewer
  that has a person looking at it (an app window, a browser tab) should
  not see its daemon vanish and come back. The old design had no way to
  say that; a client had to keep issuing requests.
- **A daemon that stops serving must also exit.** While it lives it still
  holds the lock, and nothing can recover the database from it.

ADR-0014 already gives most of the machinery: the daemon lock keyed to the
database, the socket path derived from the database path, and the handshake.
The old endpoint record and identity digest aren't needed, because the
database path is the identity.

## Decision

### Three ways to run

A binary that uses `centurion.engine.commands` (ADR-0025) chooses its
default, and the user overrides it per command with `--daemon`:

| `--daemon` | When the lock is held | When it isn't |
|---|---|---|
| `never` (the same as `--local`) | refused, as in ADR-0014 | evaluate in-process |
| `join` | connect and follow there | evaluate in-process (ADR-0014's behaviour) |
| `auto` | connect and follow there | **start an on-demand daemon**, then connect |

`centurion-workflow` keeps `join` as its default, so its behaviour doesn't
change. A consumer sets its default in `commands::global_defaults`, for
example `auto` for Centurion. Read-only commands keep reading the file
directly under WAL, as before. A **long-running** daemon is `serve` started
by hand or by a service manager, with no idle exit.

### Starting on demand

- **What runs.** The client starts the daemon command its binary declares
  in `global_defaults::daemon_command_`, such as `centuriond serve` or the
  binary itself with `serve`. It adds `--database <path> --idle-exit
  <cooldown>`. The daemon is detached (`setsid`) and its standard streams go
  to `<database>.serve.log`, so it outlives the command that started it.
- **Exclusive startup is the lock.** Several clients may race and each
  start a daemon. Exactly one takes the lock; the others exit at once with
  ADR-0014's `conflict`, having opened nothing but the lock file. Every
  client then waits for the socket. No client takes the lock itself.
- **Readiness.** A client waits until the socket accepts and answers
  `hello` with `welcome`, up to a deadline (`--daemon-wait`, 10 s by
  default). Past the deadline it fails with `unavailable`, naming the log
  file. The daemon binds the socket only after it has taken the lock,
  opened the database, migrated and recovered, so a `welcome` means ready.
  The daemon is never bounded by a client's deadline.
- **A stale socket** is a socket file whose owner is gone: the lock is free
  but the file exists. Only the new lock holder removes it, before binding.
  A client that finds the lock free never touches the file. It starts a
  daemon, and that daemon does the cleanup. No pid is consulted.

### Joining a compatible daemon

`welcome` gains two fields, additively within protocol 1: `server` (the
daemon binary's name and version, such as `centurion 0.2.0`) and
`contracts` (a digest of the activity contracts it serves in-process and
through workers).

An `auto` client refuses to join a daemon whose `server` differs from its
own binary, or whose `contracts` differ from its own registry. It fails
with `conflict` and tells the user how to stop that daemon. A mismatch is
never a reason to replace the daemon: the daemon holds the lock, and runs
may be in flight. A `join` client only checks the protocol, as ADR-0014
says.

### Idle retirement

A daemon started with `--idle-exit <cooldown>` retires once it has been
idle for the whole cooldown. Idle is a conjunction, checked on the
scheduler's thread between passes. All of these must hold:

- no runnable evaluation, and no claimed, running or claimable attempt that
  this daemon serves (in-process or through a connected worker);
- no reconciliation pending (`reconciliation_required` work that this
  daemon would settle);
- **no armed durable timer** (`workflow.sleep`, retry backoff) due at any
  time;
- no request in flight and no posted job;
- **no hold** ([Holds](#holds));
- idle continuously for at least the cooldown.

What does **not** keep a daemon up: runs parked on an interaction, a signal
or a resume; idle connections without a hold; and followers of runs that
can't progress without outside input. Those runs are durable. The next command that
needs a daemon starts one, and it recovers them.

**A sleeping workflow keeps its daemon.** That is the old rule, and the
point of a daemon: a timer fires when it is due, not when someone next runs
a command. An on-demand daemon whose only work is a week-long sleep stays up
for a week. A run that should not hold one should park on an interaction or
a signal instead.

`--idle-exit 0` means "retire as soon as idle". The cooldown is the last
conjunct, never a substitute for the others. The default cooldown, when a
binary's `daemon_command_` doesn't give one, is **60 seconds**, the old
default.

### Holds

A **hold** is a client's statement that it wants the daemon to stay up
while it is connected, whether or not there is work. It is how a viewer
with a person behind it keeps its daemon.

- **Taking and releasing.** `daemon.hold`, a new operation in protocol 1,
  takes a hold on the connection that sends it. It carries a short
  `reason` the daemon only reports (such as `explorer: 2 browser
  connections`) and answers a hold id. `daemon.release` with that id
  releases it. A connection may hold more than one.
- **A hold lives no longer than its connection.** When the connection
  closes, for any reason, every hold it took is released. The kernel tells
  the daemon a client is gone, as the lock tells a client the daemon is
  gone, so there is no lease, renewal or timeout to tune. A client that
  crashes can't strand a daemon.
- **Who may hold.** Only the daemon's own uid, as for `daemon.stop`. A hold
  spends the owner's resources.
- **When the last hold is released** the cooldown starts from then, like
  any other conjunct turning true. A viewer that closes its last tab gets
  the full cooldown before the daemon retires, so reopening one soon
  finds it still up.
- **Holds don't stop a stop.** An explicit `daemon.stop` retires a held
  daemon. A hold sent to a daemon that is retiring is refused with
  `unavailable` (`retiring`), as any new request is.
- **`daemon.status`** lists the holds (id, reason, since) and reports
  `held` as a reason for not retiring.

A client that would like a daemon up merely because it is connected, such
as `run watch`, does not take a hold: a forgotten follower in a terminal
would pin the daemon forever. A hold is for a client that knows a person is
looking. In `centurion.engine.client` it is an owning object: the hold is
released when the object is destroyed.

### Retiring and stopping

Retiring happens in this order, and the lock is released only by the
process exiting:

1. Stop accepting: close the listener and remove the socket file while the
   lock is still held, so no new client connects to a dying daemon.
2. Refuse new requests on open connections with `unavailable`
   (`retiring`), and end open streams with `end` (`shutdown`) and their
   cursor. A client that gets `retiring` waits for the lock to be released
   and starts a new daemon (`auto`) or falls back to in-process (`join`).
3. Drain the scheduler ([ADR-0009](0009-runtime-scheduling-policies.md)),
   bounded by a force deadline (10 s by default). Work still running at the
   deadline is abandoned; its leases expire and recovery takes it over.
4. Exit, which releases the lock.

**An explicit stop** goes through the same sequence, regardless of idle
state: `daemon.stop`, a new operation in protocol 1 that only the daemon's
own uid may call. `serve stop` in the commands sends it. `daemon.status`
answers the daemon's mode, cooldown, uptime, its holds and its current
reason for not retiring (`active_work`, `armed_timer`, `held`,
`within_cooldown`, …), so a user can see why a daemon is still up.

### Where it lives

- **`centurion.engine.transport`** (ADR-0014): `--idle-exit`, the idle
  check, the retire sequence, `daemon.status`, `daemon.stop`,
  `daemon.hold` and `daemon.release`.
- **`centurion.engine.client`** (ADR-0014): connect, start on demand,
  readiness, the compatibility check, and the owning hold object.
- **`centurion.engine.commands`** (ADR-0025): `--daemon`, `--daemon-wait`,
  `serve stop`, `serve status`, and `global_defaults::daemon_mode_` and
  `daemon_command_`.

## Consequences

- Centurion's `centuriond` is `serve` from these modules, composed with
  Centurion's activities. The `centurion` CLI defaults to `auto`, so a
  user's first `centurion run start --wait` starts a daemon, and the daemon
  is gone a cooldown after the work is. Centurion's owner chose a
  **5-minute** cooldown for `centuriond`, set in its `daemon_command_`; the
  engine's own default stays 60 seconds.
- A client that doesn't link `centurion.engine.client`, such as Centurion
  Explorer in Node.js, may start a daemon by the same rules: run the
  daemon command detached with `--idle-exit`, wait for `welcome` up to a
  deadline, and never take the lock or touch the socket file itself.
  Explorer starts `centuriond` when none is running and holds it while it
  has at least one browser connection.
- media-vault's CLIs can start their workspace daemon the same way.
- A daemon started by a command lives on after that command exits. Its log
  is beside the database, and `serve status` shows why it is still up.
- An `auto` client must be able to find and run its daemon binary. A binary
  that ships one names it, and resolves it next to its own executable
  first.
- A run that sleeps keeps a daemon up for as long as it sleeps. Lua
  liveness holds (Centurion's old ADR-0054) aren't carried over. Add them
  with their own ADR if a workflow needs a daemon to stay up for other
  reasons.
- This needs ADR-0014's rollout phases 1 and 2 first (read side,
  mutations, client mode). Phase 3 (remote workers) isn't required. The
  idle check counts connected workers' claims once workers exist.
- No schema change. Protocol 1 gains two `welcome` fields and four
  operations (`daemon.status`, `daemon.stop`, `daemon.hold`,
  `daemon.release`), all additive.
- A client that holds and then hangs without closing its connection keeps
  the daemon up until it is stopped. `daemon.status` names the hold and its
  reason, and `serve stop` ends it.

## Alternatives considered

1. **No on-demand daemon:** in-process or a hand-started `serve` only.
   That's simpler, but timers fire only while some process happens to run,
   and every user must manage a process. Rejected; the owner wants the old
   behaviour.
2. **An endpoint record with a pid and process attestation**, as Centurion's
   ADR-0049 had. It's needed when the identity is separate from the socket
   path; here the socket path is derived from the database path. Rejected
   as unnecessary. The lock and the socket are enough.
3. **Retire even with armed timers,** and fire them on the next start. That
   frees resources sooner, but a timer fires late by an unbounded amount.
   Rejected: it breaks what a sleep means.
4. **Every connection keeps the daemon up.** Simplest for a viewer, but a
   `run watch` left open in a forgotten terminal would pin the daemon
   forever, and the client can't tell the daemon whether anyone is
   looking. Rejected in favour of an explicit hold.
5. **Holds as leases with a time-to-live** that the client renews. That
   survives a client that hangs with its connection open, at the cost of
   a renewal loop in every client and a TTL to tune. Rejected: the
   connection already ends when the client dies, and a hung holder is
   visible in `daemon.status` and stopped by `serve stop`.
6. **A service manager (launchd, systemd) socket activation.** Platform
   specific, and it needs installation. It stays possible for a
   long-running daemon, outside the engine.

## References

- [ADR-0014](0014-shared-engine-daemon.md): the daemon, its lock, socket,
  handshake and rollout.
- [ADR-0009](0009-runtime-scheduling-policies.md): the `daemon` policy and
  drain.
- [ADR-0025](0025-consumer-binaries-share-the-engine-commands.md): the
  shared commands.
- Centurion's old ADR-0049 (on-demand ownership), ADR-0050 (retirement and
  idle), ADR-0051 (bounded shutdown) and ADR-0053 (daemon-composed
  lifecycle), at the tag `legacy/daemon-final`.
