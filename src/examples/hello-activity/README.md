# hello-activity

The smallest useful consumer of the engine. It registers one activity,
`example.greet@1`, installs a Lua bundle that calls it, starts a run, and
drives the run until it settles.

```sh
make build
build/debug/bin/hello-activity src/examples/hello-activity/bundles Ada
# {"greeting":"Hello, Ada!"}
```

The third argument is the database file (default `hello-activity.db`). An
empty name makes the activity fail, and the run fails with its error:

```sh
build/debug/bin/hello-activity src/examples/hello-activity/bundles ""
# run 01a2… failed: {"code":"invalid_input","message":"the input needs a non-empty string \"name\"","retryable":false}
```

## The pieces

| File | What it is |
|---|---|
| [bundles/greet/bundle.json](bundles/greet/bundle.json) | The bundle's manifest: its name and version, the Lua host surface it runs on (`lua-5.5-v5`), the input contract the engine checks before a run starts, and who may start it |
| [bundles/greet/main.lua](bundles/greet/main.lua) | The workflow. It decodes its input, calls the activity, and completes with the greeting |
| [greeter.cppm](greeter.cppm) / [greeter.cpp](greeter.cpp) | The activity's contract and handler, the extension registry that serves it, and `greet`, which runs the workflow |
| [main.cpp](main.cpp) | A thin command line over `greet` |
| [greeter.t.cpp](greeter.t.cpp) | Runs the example end to end |

## Walkthrough

**1. The workflow asks for an effect; it doesn't perform one.** A workflow
is deterministic Lua with no I/O. Anything that touches the outside world is
an activity, called by name with a key that is unique within the run:

```lua
local reply = json.decode(workflow.activity("greeting", "example.greet@1", json.encode({ name = input.name })))
```

The engine records the call and its result under `greeting`. If the process
dies after the activity completes, the run continues from its history and the
activity doesn't run again. Inputs and results are JSON strings.

**2. The consumer serves the activity.** `make_extensions` registers a
descriptor and a factory with an `extension::registry`:

- The descriptor is the frozen contract: `namespace.name@version`, digests
  of its input and result schemas, and its **effect class**. `pure` means a
  repeat is harmless. An activity with an outside effect, such as sending a
  message, declares a stricter class and publishes evidence of what it did,
  so the engine can tell after a crash whether the effect happened.
- The factory makes one `activity_handler` per attempt. Its `execute`
  coroutine reads the input from `context.claim_.activity_.input_json_` and
  returns an `execution_result`: a result JSON, or a failure whose
  `error_json_` becomes the run's error.
- `authorize` grants the contract exactly the capabilities it requires
  (none here). Until then the workflow can't call it.

**3. The runtime owns the database.** `greet` opens a `runtime::runtime`
with the registry in `runtime_options::extensions_`, then:

1. `recover()` picks up whatever a previous process left unfinished;
2. `install_bundles` installs and publishes the bundle (idempotent: an
   identical bundle is reused, a changed one under the same version is
   refused);
3. `start_bundle_run` checks the input against the bundle's contract and
   creates the run;
4. `run_until_settled` runs the scheduler until the run completes or fails,
   then stops it. That's the `command` scheduling policy. A long-lived
   process would call `start()` once and keep the scheduler running instead.

**4. The engine's CLI reads the same database.** Every run, event and
activity is in the SQLite file, so `centurion-workflow` can inspect a
consumer's runs:

```sh
build/debug/bin/hello-activity src/examples/hello-activity/bundles Ada hello.db
build/debug/bin/centurion-workflow --database hello.db run list --all
build/debug/bin/centurion-workflow --database hello.db run history <run-id>
#    1  …  workflow.started
#    …
#    4  …  activity.scheduled  [greeting]
#    5  …  activity.completed  [greeting]
#    …
#    7  …  workflow.completed
build/debug/bin/centurion-workflow --database hello.db run replay <run-id>
# consistent: reproduced 1 recorded command(s)
```

`run replay` evaluates the workflow again against its recorded history. A
change to the script that would make it decide differently is reported as
nondeterministic rather than silently changing what the run did.

## Using it as a starting point

A real consumer differs in three ways. It uses its own module prefix and
activity namespace. It builds the engine as a subproject (see the
[embedding guide](../../../docs/guides/embedding.md#using-it-from-your-project)). And it usually
builds its own command line from the engine's command families and etcli-cpp
(see [building another binary](../../../docs/cli.md#building-another-binary),
and the [custom-cli example](../custom-cli/README.md)).
