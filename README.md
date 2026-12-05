# centurion-engine

A durable, deterministic workflow engine for C++26 that you embed in your own
program.

Workflows are sandboxed Lua scripts. Anything that touches the outside world
leaves the script as a typed **activity** that your program implements in
C++. Every decision and every activity result is recorded in an append-only
history in one SQLite file. So:

- **A run survives a crash.** A restarted process recovers the run and
  continues from its history. Completed activities don't run again.
- **A run can be replayed.** Evaluating the script again against its history
  must reproduce the same decisions. A replay that diverges fails closed as
  `nondeterministic`.
- **Effects are accounted for.** Each activity declares how safe it is to
  repeat. One with an outside effect records evidence of what it did, so
  after a crash the engine can tell whether the effect happened instead of
  guessing.

It runs in-process. `centurion-workflow serve` runs a long-lived scheduler
over the same file, but there is no network transport yet
([ADR-0014](docs/adr/0014-shared-engine-daemon.md)). The engine's own CLI,
`centurion-workflow`, is one such program, and so is any consumer you build.

## A first look

```lua
-- A workflow: deterministic Lua, no I/O.
local input = json.decode(workflow.input())
local reply = json.decode(workflow.activity("greeting", "example.greet@1", json.encode({ name = input.name })))
workflow.complete(json.encode({ greeting = reply.text }))
```

```cpp
// Your program: serve the activity, open the runtime, run the workflow.
auto executor   = async::thread_executor{};
auto extensions = make_extensions(executor); // registers example.greet@1
auto host       = runtime::runtime::open({.database_ = {.path_ = "app.db"}, .extensions_ = *extensions});
host->recover();
runtime::install_bundles(host->bundles(), "bundles", [&] { return host->new_identifier(); }, runtime::utc_now());
auto run = runtime::start_bundle_run(*host, {.name_ = "greet", .input_json_ = R"({"name":"Ada"})", .principal_ = "local"});
host->run_until_settled(run->id_, std::chrono::seconds{30});
```

The full, tested version is the [hello-activity example](src/examples/hello-activity/README.md).

## Quick start

You need CMake 4.5+, LLVM clang 23+ with its libc++, Ninja and Doxygen. On
macOS: `brew install llvm cmake ninja doxygen`. Details are in
[toolchain](docs/toolchain.md).

```sh
make test-all       # build, unit tests, format check, documentation lint
build/debug/bin/hello-activity src/examples/hello-activity/bundles Ada
# {"greeting":"Hello, Ada!"}

# Run a Lua script directly with the engine's CLI:
echo 'workflow.complete(json.encode({ sum = 1 + 2 }))' > sum.lua
build/debug/bin/centurion-workflow --database demo.db script run --engine-version lua-5.5-v5 --wait sum.lua
# 01a2…  completed  sequence 4  created …
#   result: {"sum":3}
```

## What's in it

- **The engine.** The run state machine, command-history replay and
  nondeterminism detection, the sandboxed Lua host, and an activity
  scheduler with leases, retries and effect-evidence reconciliation. Also
  workflow bundles with input contracts, run control (pause, resume,
  cancel), per-run resource budgets, and recovery after a crash.
- **An extension registry** for your activities. Each one has a frozen
  contract: name and version, schema digests, effect class and required
  capabilities.
- **`centurion-workflow`**, a CLI over one SQLite file. It migrates the
  database, installs bundles, starts and follows runs, controls them, and
  replays and exports their history ([CLI](docs/cli.md)). It reads any
  consumer's database too.
- **Libraries** a consumer can reuse: errors, JSON, logging, async
  executors, crypto, and a command-line framework over CLI11
  ([libraries](docs/libs/README.md)).
- **[Examples](src/examples/README.md)**, built and tested with everything
  else.

## Using it from your project

There are no packages or releases yet. Build the engine as a CMake
subproject, for example from a git submodule:

```cmake
cmake_minimum_required(VERSION 4.5)
project(my_app LANGUAGES C CXX)

add_subdirectory(extern/centurion-engine EXCLUDE_FROM_ALL SYSTEM)

add_executable(my_app main.cpp)
target_sources(my_app PRIVATE FILE_SET CXX_MODULES FILES activities.cppm)
target_compile_features(my_app PRIVATE cxx_std_26)
set_target_properties(my_app PROPERTIES CXX_MODULE_STD ON)
target_link_libraries(my_app PRIVATE centurion_engine::runtime centurion_engine::extension
                                     centurion_engine::activity centurion_engine::async)
```

Your build must use the same toolchain: clang 23+ with libc++ and
`import std`. The simplest way is the engine's own toolchain file:

```sh
cmake -S . -B build -G Ninja -DCMAKE_TOOLCHAIN_FILE=extern/centurion-engine/cmake/llvm-toolchain.cmake
```

Link the `centurion_engine::<module>` target for each module you import.
The examples aren't built in a subproject. Then:

1. Write your activities as `extension::activity_handler`s and register them
   in an `extension::registry` ([the example](src/examples/hello-activity/README.md)).
2. Open a `runtime::runtime` with the registry in `runtime_options::extensions_`.
3. Install your Lua bundles and start runs. Drive them with
   `run_until_settled` (run one, then stop), `start()` (keep scheduling until
   `stop()`), or `drain()` (step by hand, for tests).
4. For a command line, build your own binary on `centurion.engine.cli`
   ([building another binary](docs/cli.md#building-another-binary)).

What a consumer may and may not do with the engine's tables is in
[schema](docs/schema.md).

## Status

The engine is built and in use. Its consumers:

- [planar-impulsor](https://github.com/locumipsum/planar-impulsor), the first,
  in use: it drives live chats with coding agents from Lua scenarios.
- Centurion, from which the engine was extracted, planned: a harness
  substrate whose loops are Lua workflows over native activities
  ([direction](https://github.com/locumipsum/centurion/blob/main/docs/direction.md)).
- media-vault, planned: a Swift macOS app with no AI in it.

Not built yet: the daemon transport
([ADR-0014](docs/adr/0014-shared-engine-daemon.md)), deduplicated starts and
exclusive keys ([ADR-0023](docs/adr/0023-deduplicated-starts-and-exclusive-keys.md),
accepted), history rollover, activity progress, schedules, multi-file
bundles, settling an ambiguous effect from outside evidence, and installable
packages. The open gaps are listed in
[use cases](docs/use-cases.md#gaps-in-the-order-the-consumers-need-them).

## Documents

| Topic | Document |
|---|---|
| Examples, and how to add one | [src/examples/](src/examples/README.md) |
| Workflow shapes and hosting the consumers need, what's supported, and the gaps | [docs/use-cases.md](docs/use-cases.md) |
| The CLI, its exit codes, and building another binary | [docs/cli.md](docs/cli.md) |
| Layers, module names and the module map | [docs/architecture.md](docs/architecture.md) |
| Decisions | [docs/adr/](docs/adr/README.md) |
| Data model: tables, relationships, state machines | [docs/data-model.md](docs/data-model.md) |
| The schema's migrations, and what consumers may do with it | [docs/schema.md](docs/schema.md) |
| Reusable libraries | [docs/libs/](docs/libs/README.md) |
| Building: toolchain, presets, gates | [docs/toolchain.md](docs/toolchain.md) |
| Third-party packages | [docs/dependencies.md](docs/dependencies.md) |
| What moved from Centurion, and the open gaps | [docs/extraction-plan.md](docs/extraction-plan.md) |
| Contributor and agent rules | [CLAUDE.md](CLAUDE.md) |

## License

[MIT](LICENSE). The third-party packages ([dependencies](docs/dependencies.md))
keep their own licenses, which ship with their trees under `vendor/`.
