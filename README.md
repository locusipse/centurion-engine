# centurion-engine

![A Roman centurion leads the legion beneath the LEG LUNAE standard and an eclipse.](images/banner.webp)

A durable, deterministic workflow engine for C++26 that a program embeds.
Workflows are sandboxed Lua scripts; anything that touches the outside world
leaves the script as a typed **activity** that the program implements in
C++. Every decision and every activity result is recorded in an append-only
history in one SQLite file, so a run survives a crash, can be replayed, and
accounts for its outside effects. The engine runs in-process;
`centurion-workflow serve` runs it as a daemon that serves other processes
over a Unix socket ([protocol](docs/protocol.md)). There is no network
transport. The engine's own CLI, `centurion-workflow`, is one such program,
and so is any consumer built on it.

## Status

Status (2026-12-29): the engine is built and in use, and it is pre-1.0: its
interfaces, the Lua host versions and the schema can still change, with a
migration for the schema. What is not built yet is listed in
[use cases](docs/use-cases.md#not-supported-yet). There are no packages or
releases yet: a consumer builds it as a CMake subproject
([embedding](docs/guides/embedding.md)). Its consumers:

- [impulsor](https://github.com/locusipse/impulsor), the first, in use: it
  drives live chats with coding agents from Lua scenarios.
- [Centurion](https://github.com/locusipse/centurion), from which the engine
  was extracted, is built on it.

## Getting started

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

To build the engine into your own program, see
[embedding the engine](docs/guides/embedding.md).

## What is in it

- **The engine.** The run state machine, command-history replay and
  nondeterminism detection, the sandboxed Lua host, and an activity
  scheduler with leases, retries and effect-evidence reconciliation. Also
  workflow bundles with input contracts, run control (pause, resume,
  cancel), per-run resource budgets, and recovery after a crash.
- **For a host that lets workflows act:** [capability grants](docs/cli.md#capabilities-and-grants),
  [the effect log](docs/cli.md#the-effect-log), [Lua activities](docs/cli.md#lua-activities),
  [pools](docs/cli.md#pools), the [bundle manifest](docs/cli.md#bundles),
  [held starts](docs/cli.md#held-starts) and [slots](docs/cli.md#slots).
- **An extension registry** for a program's activities. Each one has a
  frozen contract: name and version, schema digests, effect class and
  required capabilities.
- **`centurion-workflow`**, a CLI over one SQLite file. It migrates the
  database, installs bundles, starts runs and waits on them, controls them, and
  replays and exports their history ([CLI](docs/cli.md)). It reads any
  consumer's database too.
- **Libraries** a consumer can reuse: errors, JSON, logging, async
  executors and crypto ([libraries](docs/libs/README.md)), and the command
  families `centurion-workflow` is made of, which a consumer composes into its
  own command line with etcli-cpp ([CLI](docs/cli.md#building-another-binary)).
- **[Examples](src/examples/README.md)**, built and tested with everything
  else.

## Source layout

`src/` holds one directory per domain, built in the order
[src/CMakeLists.txt](src/CMakeLists.txt) lists them, and
[cmake/architecture.cmake](cmake/architecture.cmake) refuses a dependency the
list does not allow. Modules are named `centurion.engine.<name>`.

| Directory | What it holds |
|---|---|
| `libs/` | Facilities with no workflow concepts: errors, JSON, logging, async executors, crypto, telemetry, the wire format ([libraries](docs/libs/README.md)) |
| `store/` | The SQLite schema's access: runs, history, requests, signals, the state machines ([data model](docs/data-model.md)) |
| `workflow/`, `lua/` | Deterministic evaluation and replay, and the sandboxed Lua host |
| `activity/`, `extension/`, `capability/` | The activity worker, the registry of a program's activities, and the capabilities and grants an activity may use |
| `scheduler/`, `runtime/` | When the engine works, and the process that owns a database and runs workflows in it |
| `transport/`, `client/` | The daemon's Unix-socket server and the C++ client ([protocol](docs/protocol.md)) |
| `commands/`, `cmds/centurion-workflow/` | The command families and the CLI binary ([CLI](docs/cli.md)) |
| `examples/` | Small consumers of the engine, each with its tests ([examples](src/examples/README.md)) |

## Contributing

This repository is public, under the MIT license, and accepts contributions from outside.

Read [CONTRIBUTING.md](CONTRIBUTING.md) first. The code of conduct and the
security policy are the organization's, in its public
[.github](https://github.com/locusipse/.github) repository.

## Documentation

The engine's architecture decision records are kept by the maintainers and
are not in this repository. Each document here states, in its own words, the
decisions a reader needs.

| Document | What it covers |
|---|---|
| [Embedding the engine](docs/guides/embedding.md) | A first look, and building the engine into your own CMake project |
| [Examples](src/examples/README.md) | The examples, and how to add one |
| [Use cases](docs/use-cases.md) | Workflow shapes and hosting topologies, and which the engine supports |
| [CLI](docs/cli.md) | The CLI, its exit codes, and building another binary |
| [Protocol](docs/protocol.md) | The daemon protocol: frames, handshake, messages, errors |
| [Data model](docs/data-model.md) | Tables, relationships, state machines |
| [Schema](docs/schema.md) | The schema's migrations, and what consumers may do with it |
| [Libraries](docs/libs/README.md) | The reusable libraries |
| [Toolchain](docs/toolchain.md) | Building: toolchain, presets, gates |
| [Dependencies](docs/dependencies.md) | Third-party packages |
| [Extraction plan](docs/extraction-plan.md) | History: what moved from Centurion, and how the store was split |
| [Contributing](CONTRIBUTING.md) | How to build, test and send a change |
| [Agent guide](AGENTS.md) | Contributor and agent rules |

## License

[MIT](LICENSE). The third-party packages ([dependencies](docs/dependencies.md))
keep their own licenses, which ship with their trees under `vendor/`.
