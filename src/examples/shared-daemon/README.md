# shared-daemon

One long-lived process serves a consumer's activities. Callers in other
processes start, inspect and cancel runs with the stock
`centurion-workflow` binary, each as its own principal, and owners follow
their runs over the daemon's socket
([ADR-0014](../../../docs/adr/0014-shared-engine-daemon.md),
[protocol](../../../docs/protocol.md)). This is topology H3 in
[docs/use-cases.md](../../../docs/use-cases.md), and the way media-vault and
Centurion would run one engine for several clients.

```sh
make build
build/debug/bin/shared-daemon shared.db &     # serving shared.db; stop with Ctrl-C or SIGTERM

cw="build/debug/bin/centurion-workflow --database shared.db"
$cw --principal alice run start render --input '{"image":"sunset"}'
$cw --principal bob   run start render --input '{"image":"harbour"}'
$cw --principal bob   run cancel <alice's run>  # error: workflow run does not exist  (exit 1)
$cw --principal alice run show <alice's run>    # completed
                                                #   result: {"image":"sunset","rendered_by":13821}
kill %1                                         # stopped
```

## The daemon

[daemon.cpp](daemon.cpp) and [main.cpp](main.cpp):

1. Take the daemon lock (`transport::daemon_lock`), so the database has one
   daemon.
2. Open a runtime that serves `example.render@1`.
3. `recover()`, so work a previous daemon left in flight is put back.
4. Install the `render` bundle, which [bundle.json](bundles/render/bundle.json)
   lets `alice` and `bob` start.
5. `start()` the scheduler, listen on `<database>.sock`
   (`transport::server`), and write `<database>.ready` so callers know they
   can begin.
6. Wait for SIGINT or SIGTERM, then stop the server and the runtime.

The stop signals are blocked before any thread starts and received with
`sigwait`, so no engine thread is interrupted by them.

## The callers

`centurion-workflow` doesn't serve `example.render@1`, and it doesn't need
to: `run start` only records the run. The daemon picks it up within its
fallback scan (1 s), and runs it. Starts still go through the database file
until ADR-0014's phase 2 adds them to the socket.

An owner follows a run over the socket with the C++ client
(`centurion.engine.client`): every event so far, then each new one as it
commits, until the run settles. Over the socket a caller's principal is
`unix:<uid>:<scope>`, so a run it follows must be owned by that principal.
The test starts one as a script run with `--principal unix:<uid>:carol`: a
script run is owned by whoever starts it, while `bundle.json` can't name a
uid ahead of time.

## What the tests show

[daemon.t.cpp](daemon.t.cpp) runs everything as real processes:

- six caller processes, three as `alice` and three as `bob`, start runs at
  the same moment, and the daemon completes all six;
- a run's owner can cancel it from another process. Anyone else is refused,
  and the refusal doesn't even say the run exists;
- a run started while the daemon is down stays `pending`, and runs when the
  daemon comes back;
- a run's owner follows it over the socket to its end, and another
  principal's follow is refused as if the run didn't exist.

`run list` shows each principal only the runs it owns.
