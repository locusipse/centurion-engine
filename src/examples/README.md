# Examples

Small, complete consumers of the engine. Each one is a binary that builds
and runs with the rest of the repository, and its tests run in
`make test-all`, so an example that stops working fails the build like any
other code.

| Example | Shows |
|---|---|
| [hello-activity](hello-activity/README.md) | Registering a consumer activity, installing a Lua bundle that calls it, running it until it settles, and inspecting the run with `centurion-workflow` |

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
- Create the binary with `centurion_engine_add_executable(example_<name> LAYER example ...)`.
  The `example` layer may use any library or domain module, like a command,
  and is never installed.
- Its modules are `centurion.engine.example.<name>.<module>`, with the name
  in `snake_case`, in the namespace `centurion::engine::example::<name>`. A
  real consumer uses its own prefix instead.
- Keep the logic in a module and `main.cpp` thin, so the colocated
  `*.t.cpp` tests can drive the same code the binary runs.
- Give it a `README.md` that walks through what it shows, in the order a
  reader would write it.
- Prefer one idea per example. An example that needs an engine feature that
  isn't built yet waits for that feature.
