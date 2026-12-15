# centurion-engine

![A Roman centurion leads the legion beneath the LEG LUNAE standard and an eclipse.](images/banner.webp)

A durable, deterministic workflow engine for C++26 that a program embeds.
Workflows are sandboxed Lua scripts; anything that touches the outside world
leaves the script as a typed **activity** that the program implements in
C++. Every decision and every activity result is recorded in an append-only
history in one SQLite file, so a run survives a crash, can be replayed, and
accounts for its outside effects ([spec](https://github.com/locusipse/products/blob/main/centurion/specs/engine-spec.md#what-the-engine-is)).
The engine runs in-process; `centurion-workflow serve` runs it as a daemon
that serves other processes over a Unix socket
([ADR-0014](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0014-shared-engine-daemon.md)). There is no network
transport. The engine's own CLI, `centurion-workflow`, is one such program,
and so is any consumer built on it.

## Status

Status (2026-12-09): the engine is built and in use; everything in the
[spec](https://github.com/locusipse/products/blob/main/centurion/specs/engine-spec.md) is built unless it says otherwise, and what is not is
listed under [not built yet](https://github.com/locusipse/products/blob/main/centurion/specs/engine-spec.md#not-built-yet). There are no
packages or releases yet: a consumer builds it as a CMake subproject
([embedding](docs/guides/embedding.md)). Its consumers:

- [impulsor](https://github.com/locusipse/impulsor), the first, in use: it
  drives live chats with coding agents from Lua scenarios.
- [Centurion](https://github.com/locusipse/centurion), from which the engine
  was extracted, planned.
- media-vault, planned: a Swift macOS app with no AI in it.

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
- **An extension registry** for a program's activities. Each one has a
  frozen contract: name and version, schema digests, effect class and
  required capabilities.
- **`centurion-workflow`**, a CLI over one SQLite file. It migrates the
  database, installs bundles, starts and follows runs, controls them, and
  replays and exports their history ([CLI](docs/cli.md)). It reads any
  consumer's database too.
- **Libraries** a consumer can reuse: errors, JSON, logging, async
  executors and crypto ([libraries](docs/libs/README.md)), and the command
  families `centurion-workflow` is made of, which a consumer composes into its
  own command line with etcli-cpp ([CLI](docs/cli.md#building-another-binary)).
- **[Examples](src/examples/README.md)**, built and tested with everything
  else.

## Documentation

| Document | What it covers |
|---|---|
| [Spec](https://github.com/locusipse/products/blob/main/centurion/specs/engine-spec.md) | What the engine does, its limits, and what is not built yet |
| [Architecture](https://github.com/locusipse/products/blob/main/centurion/architecture/engine-architecture.md) | How it is built: layers, module names, the module map, the main flows |
| [Decisions](https://github.com/locusipse/products/blob/main/centurion/adrs/README.md) | Why choices were made |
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
| [Extraction plan](docs/extraction-plan.md), [store split](docs/store-split-map.md) | History: what moved from Centurion, and the store split |
| [Agent guide](AGENTS.md) | Contributor and agent rules |

## License

[MIT](LICENSE). The third-party packages ([dependencies](docs/dependencies.md))
keep their own licenses, which ship with their trees under `vendor/`.
