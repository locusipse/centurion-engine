# Examples

Small, complete consumers of the engine. Each one is a binary that builds
and runs with the rest of the repository, and its tests run in
`make test-all`, so an example that stops working fails the build like any
other code.

| Example | Shows |
|---|---|
| [hello-activity](hello-activity/README.md) | Registering a consumer activity, installing a Lua bundle that calls it, running it until it settles, and inspecting the run with `centurion-workflow` |
| [branch-and-loop](branch-and-loop/README.md) | Branching on results and a capped loop, with keys that replay (S3, S4) |
| [compensation](compensation/README.md) | Undoing a step when a later one is declined or fails, on v5 by a result and on v7 with `try_activity` and `workflow.fail` (S8) |
| [start-and-forget](start-and-forget/README.md) | A run that starts another and doesn't wait, made safe to repeat by a request key (S7) |
| [chunked-checkpoint](chunked-checkpoint/README.md) | Long work in one activity that checkpoints, and resumes after its process is killed (S5) |
| [long-activity](long-activity/README.md) | An activity that works for longer than its lease, kept by heartbeats (S17) |
| [at-most-once](at-most-once/README.md) | A send that is never repeated: intent and outcome evidence, and what recovery does after a crash at each point (S16) |
| [human-approval](human-approval/README.md) | A run that asks a person and waits, answered from another runtime on the same database (S9) |
| [run-control](run-control/README.md) | Pausing, resuming and cancelling a run from another caller (S18) |
| [capacity-lanes](capacity-lanes/README.md) | Concurrency limits per activity type and per process, shared by every run (S14) |
| [shared-daemon](shared-daemon/README.md) | One daemon process serving a consumer's activities, and callers in other processes using `centurion-workflow` as different principals and following their runs over the daemon's socket (H3) |
| [remote-worker](remote-worker/README.md) | A worker process serving an activity contract over the daemon's socket, with only the engine's client, and resuming a lost attempt from its checkpoints (H5) |
| [swift-caller](swift-caller/README.md) | A Swift caller and a Swift activity worker over the daemon's socket, with no engine code linked: a media library's shape (H5). Tested where a Swift toolchain is installed |
| [fan-out](fan-out/README.md) | A parent waiting on owned child runs with a concurrency bound, reading their results, then starting a detached run (S6, S7) |
| [retry-backoff](retry-backoff/README.md) | Per-call retries with backoff, a code that is never retried, and a deadline, on `lua-5.5-v7` (S15) |
| [paced-steps](paced-steps/README.md) | Steps a durable sleep apart, and a publication time computed from the recorded start, on `lua-5.5-v8` (S10) |
| [debounced-rescan](debounced-rescan/README.md) | Bursts of `photos.added` signals, debounced by a quiet window into one scan each, on `lua-5.5-v9` (S12) |
| [lua-activity](lua-activity/README.md) | A Lua activity over two toy capabilities, a fake clock and a key-value lookup, retried call by call: a retry reuses what finished and calls afresh what says `fresh` (ADR-0030, ADR-0031) |
| [custom-cli](custom-cli/README.md) | A consumer's own command line: some of the engine's command families composed with etcli-cpp under the binary's own defaults, and a command of its own that reads the same global options, and a command it adds to the engine's `run` group (ADR-0037, ADR-0038) |

## Building and running

The examples build whenever the engine is the top-level project. A consumer
that adds the engine as a subproject doesn't build them unless it sets
`CENTURION_ENGINE_BUILD_EXAMPLES=ON`.

```sh
make build
build/debug/bin/hello-activity src/examples/hello-activity/bundles Ada
```

## Adding an example

- Put it in `src/examples/<name>/`, with a kebab-case name, and add it to
  [CMakeLists.txt](CMakeLists.txt) and the table above.
- Create it with `centurion_engine_add_example(<name> INTERFACES ... SOURCES ... DEPS ...)`
  ([CMakeLists.txt](CMakeLists.txt)). That makes a binary `<name>` from
  `main.cpp`, links [support](support/support.cppm), and defines
  `EXAMPLE_DIR` (the example's source directory) for the binary and its
  tests, so they find the example's Lua files without arguments. The
  `example` layer may use any library or domain module, and other examples'
  modules; it is never installed.
- Its modules are `centurion.engine.example.<name>.<module>`, with the name
  in `snake_case`, in the namespace `centurion::engine::example::<name>`. A
  real consumer uses its own prefix instead.
- Use [support](support/support.cppm) for the plumbing (activities as plain
  functions, `succeeded`/`failed`, `run_script`, `settle`, a scratch
  directory, and for crash tests `crash_point`, `run_process` and an
  activity's own `evidence_connection`) so the example shows only its own
  idea. Tests also get `EXAMPLE_BINARY`, the example's binary, to run it as
  a separate process they can crash. For a second caller, `control_run`,
  `pending_interactions` and `answer_interaction` act as a principal through
  a runtime of its own, and `capture_process` and `background_process` run
  other processes. `hello-activity` is the
  one that shows the raw extension API.
- Keep the logic in a module and `main.cpp` thin, so the colocated
  `*.t.cpp` tests can drive the same code the binary runs.
- Give it a `README.md` that walks through what it shows, in the order a
  reader would write it.
- Prefer one idea per example. An example that needs an engine feature that
  isn't built yet waits for that feature.
