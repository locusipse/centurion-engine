# shared-daemon

One long-lived process serves a consumer's activities. Callers in other
processes start, inspect and cancel runs with the stock
`centurion-workflow` binary, each as its own principal. The database is the
only thing they share: there is no transport yet. This is topology H3 in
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

1. Open a runtime that serves `example.render@1`.
2. `recover()`, so work a previous daemon left in flight is put back.
3. Install the `render` bundle, which [bundle.json](bundles/render/bundle.json)
   lets `alice` and `bob` start.
4. `start()` the scheduler, and write `<database>.ready` so callers know
   they can begin.
5. Wait for SIGINT or SIGTERM, then `stop()`.

The stop signals are blocked before any thread starts and received with
`sigwait`, so no engine thread is interrupted by them.

## The callers

`centurion-workflow` doesn't serve `example.render@1`, and it doesn't need
to: `run start` only records the run. The daemon picks it up within its
fallback scan (1 s), and runs it. The callers share one database file, so
they must be on the daemon's machine and able to open the file; callers that
can't are what the transport in
[ADR-0014](../../../docs/adr/0014-shared-engine-daemon.md) is for.

## What the tests show

[daemon.t.cpp](daemon.t.cpp) runs everything as real processes:

- six caller processes, three as `alice` and three as `bob`, start runs at
  the same moment, and the daemon completes all six;
- a run's owner can cancel it from another process. Anyone else is refused,
  and the refusal doesn't even say the run exists;
- a run started while the daemon is down stays `pending`, and runs when the
  daemon comes back.

`run list` doesn't yet hide other principals' runs; the use-case document
records that.
