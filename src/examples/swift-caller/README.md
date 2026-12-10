# swift-caller

A Swift app's two roles against the engine daemon, in Swift and nothing else:
a **caller** that starts a run and follows it to its end, and an **activity
worker** that serves a contract no engine binary has code for. Neither links
the engine. Both speak the [protocol](../../../docs/protocol.md) over the
daemon's socket ([ADR-0014](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0014-shared-engine-daemon.md),
[ADR-0028](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0028-remote-workers-through-proxy-handlers.md)).
This is H5 in [docs/use-cases.md](../../../docs/use-cases.md), the way
media-vault would use the engine. Its Core ML and AVFoundation work would be
activities in a worker like this one.

```sh
make build
cw="build/debug/bin/centurion-workflow --database caption.db"
$cw serve --remote-contracts src/examples/swift-caller/contracts.json &

cd src/examples/swift-caller && swift build && cd -
caller=src/examples/swift-caller/.build/debug/swift-caller
$caller worker caption.db.sock &
$caller start caption.db.sock app src/examples/swift-caller/caption.lua \
    '{"photo":"IMG_0001.HEIC","tags":["beach","sunset"]}'
# {"end":"terminal","events":7,"id":"…","result":{"by":"swift","caption":"IMG_0001: beach, sunset",
#  "photo":"IMG_0001.HEIC"},"status":"completed"}
kill %2 %1
```

## The package

A SwiftPM package with no dependencies beyond Foundation:

- `CenturionClient`, the library:
  - `Frame` and `FrameReader` read and write frames: a big-endian length,
    then a JSON object.
  - `Connection` handshakes, calls operations and follows a run's events.
  - `Worker` registers, claims, heartbeats, publishes evidence, and completes
    or fails attempts.
- `swift-caller`, the binary, with two commands:
  - `worker <socket>` serves `example.caption@1`. For each attempt it
    publishes an intent, heartbeats, and completes with a caption built from
    the photo's name and tags.
  - `start <socket> <scope> <script> <input>` starts the script as a run
    (`run.start_script`), follows it until it settles (`run.follow`), and
    prints its result (`run.get`).

[contracts.json](contracts.json) tells the daemon that workers may serve
`example.caption@1`. [caption.lua](caption.lua) is the workflow.

## What the test shows

[test.sh](test.sh) runs where a Swift toolchain is installed (`make test`,
label `swift`). It builds the package and runs its tests: every golden frame
in `src/libs/wire/testdata/golden/` decodes, frames round-trip, and a client
reads an error code it doesn't know as `internal`. Then it runs the stock
`centurion-workflow serve`, the Swift worker and the Swift caller as real
processes. The run completes with the Swift worker's caption.

The scope `app` over the socket is the same owner as `--principal app` on
the CLI
([ADR-0027](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0027-own-uid-callers-are-principals-by-scope.md)),
and another principal's `run list` doesn't show the run.
