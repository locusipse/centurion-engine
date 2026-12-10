# remote-worker

A worker process serves an activity contract that no engine binary has code
for. The daemon is the stock `centurion-workflow serve`, told which contracts
remote workers may serve. The worker links only the engine's client
(`centurion.engine.client`), never its runtime or its database
([ADR-0014](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0014-shared-engine-daemon.md),
[ADR-0028](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0028-remote-workers-through-proxy-handlers.md),
[protocol](../../../docs/protocol.md#remote-workers)). This is the shape of
H5 in [docs/use-cases.md](../../../docs/use-cases.md): media-vault's Swift
activity worker would do what this C++ one does, over the same protocol.

```sh
make build
cw="build/debug/bin/centurion-workflow --database measure.db"
$cw serve --remote-contracts src/examples/remote-worker/contracts.json &
build/debug/bin/remote-worker measure.db.sock &

$cw script run src/examples/remote-worker/measure.lua --engine-version lua-5.5-v5 \
    --input '{"text":"one small step for a worker"}' --wait
# <run id>  completed  sequence 7  created …
#   result: {"words":6,"attempt":1,"resumed_from":0}
kill %2 %1
```

## The daemon

[contracts.json](contracts.json) names `example.measure@1`: its schema
digests, its effect class (`idempotent`, so a lost attempt is retried) and
how many attempts may run at once. `serve --remote-contracts` registers it as
a proxy. The daemon claims, budgets, retries and settles the activity as it
would one it runs itself, and hands each attempt to a worker.

The contract is served only while a worker asks for work. With no worker
connected, a run that calls it waits, and the daemon's `activity.pending`
reports the activity's group as `served: false`.

## The worker

[worker.cpp](worker.cpp) and [main.cpp](main.cpp):

1. `client::worker::open` connects and registers for `example.measure@1`.
2. `claim` waits up to half a second for an attempt, so a stop is noticed
   soon.
3. For each attempt it publishes an **intent**, then counts the input's words
   one at a time. After each word it **heartbeats** and publishes a
   **checkpoint**, `{"counted": n}`.
4. It **completes** the attempt with `{"words", "attempt", "resumed_from"}`.

A claimed attempt carries the evidence earlier attempts published. A retry
starts after the last word an earlier attempt checkpointed, so work isn't
repeated. This is the [chunked-checkpoint](../chunked-checkpoint/README.md)
pattern, with the activity in another process.

A worker stopped mid-attempt (SIGINT or SIGTERM) gives the attempt up and
exits, and its connection closes. The daemon gives the attempt up at once, as
it would an expired lease, and retries it.

## What the tests show

[worker.t.cpp](worker.t.cpp) runs everything as real processes: the daemon
and the caller are `centurion-workflow`, and the worker is this example's
binary.

- A `script run --wait` goes through the daemon (client mode), and the run
  completes with the worker's result.
- A run started with no worker connected waits. A first worker counts some of
  its 40 words and is stopped. A second worker gets attempt 2, resumes after
  the first worker's last checkpoint, and completes the run.
