# Examples

Small, complete consumers of the engine. Each one is a binary that builds
and runs with the rest of the repository, and its tests run in
`make test-all`, so an example that stops working fails the build like any
other code.

| Example | Shows |
|---|---|
| [hello-activity](hello-activity/README.md) | Registering a consumer activity, installing a Lua bundle that calls it, running it until it settles, and inspecting the run with `centurion-workflow` |
| [branch-and-loop](branch-and-loop/README.md) | Branching on results and a capped loop, with keys that replay (S3, S4) |
| [compensation](compensation/README.md) | Undoing a step when a later one is declined, and what happens when an activity fails instead (S8) |
| [start-and-forget](start-and-forget/README.md) | A run that starts another and doesn't wait, made safe to repeat by a request key (S7) |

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
  directory) so the example shows only its own idea. `hello-activity` is the
  one that shows the raw extension API.
- Keep the logic in a module and `main.cpp` thin, so the colocated
  `*.t.cpp` tests can drive the same code the binary runs.
- Give it a `README.md` that walks through what it shows, in the order a
  reader would write it.
- Prefer one idea per example. An example that needs an engine feature that
  isn't built yet waits for that feature.
