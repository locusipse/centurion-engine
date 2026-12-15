# centurion-engine

A durable, deterministic Lua workflow engine and its in-process CLI
(`centurion-workflow`), extracted from Centurion. C++26 with named modules and
`import std`, built with CMake presets. Follow
[project-standards](https://github.com/locusipse/project-standards/tree/main): its [C++](https://github.com/locusipse/project-standards/tree/main/cpp) guide for layout, naming,
comments, CMake and tests, and its [Lua](https://github.com/locusipse/project-standards/tree/main/lua) guide for workflows.

## Context routing table

Find the area you're touching and read that source of truth first.

| If the work is about… | Read first |
|---|---|
| What the engine does: behaviour, host surfaces in short, limits, what is not built yet | [the engine's spec](https://github.com/locusipse/products/blob/main/centurion/specs/engine-spec.md), in products (linked from Centurion's anchor spec) |
| How it is built: layers, module names, where code goes, the module map, the main flows | [the engine's architecture](https://github.com/locusipse/products/blob/main/centurion/architecture/engine-architecture.md), in products |
| Recorded architecture decisions | [the ADR index](https://github.com/locusipse/products/blob/main/centurion/adrs/README.md), in products: the engine's are `centurion-engine-NNNN` |
| How the product is tested and verified | [centurion/verification](https://github.com/locusipse/products/tree/main/centurion/verification) |
| C++ style, modules, naming, Doxygen, CMake, tests | [project-standards/cpp](https://github.com/locusipse/project-standards/tree/main/cpp) |
| Writing workflow scripts: replay, keys, activity names, style | [project-standards/lua](https://github.com/locusipse/project-standards/tree/main/lua) |
| The `src/libs/` modules, and how `error`, `json` and `log` differ from `etc` | [docs/libs/README.md](docs/libs/README.md) |
| Third-party packages and how to add one | [docs/dependencies.md](docs/dependencies.md) + [vendor/README.md](vendor/README.md) |
| Tables, relationships and state machines (with diagrams) | [docs/data-model.md](docs/data-model.md) |
| The engine schema's migrations, and what consumers may do with it | [docs/schema.md](docs/schema.md), [shared SQL migration rules](https://github.com/locusipse/project-standards/blob/main/general/sql-migrations.md) |
| The `centurion-workflow` commands, exit codes, help and errors, handler layout, and building another binary (the commands are etcli-cpp trees, [ADR-0037](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0037-commands-as-etcli-cpp-trees.md); a consumer adds commands to a family's group, [ADR-0038](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0038-a-consumer-adds-commands-to-a-family.md)) | [docs/cli.md](docs/cli.md), [src/examples/custom-cli/README.md](src/examples/custom-cli/README.md) |
| The daemon protocol: frames, handshake, messages, errors, operations | [docs/protocol.md](docs/protocol.md) |
| Embedding the engine in a program: a first look, building it as a CMake subproject | [docs/guides/embedding.md](docs/guides/embedding.md) |
| Example consumers, and how to add one | [src/examples/README.md](src/examples/README.md) |
| Workflow shapes and hosting topologies the engine supports, and what it does not yet | [docs/use-cases.md](docs/use-cases.md) |
| Toolchain, presets, sanitizers, editor setup | [docs/toolchain.md](docs/toolchain.md) |
| Engine semantics: replay, the Lua host surfaces, activities | [the engine's spec](https://github.com/locusipse/products/blob/main/centurion/specs/engine-spec.md), then [docs/cli.md#host-surfaces](docs/cli.md#host-surfaces), [docs/data-model.md](docs/data-model.md) and the [ADRs](https://github.com/locusipse/products/blob/main/centurion/adrs/README.md) |
| History: what moved from Centurion, the phases (complete), and the store split (decisions D1–D6) | [docs/extraction-plan.md](docs/extraction-plan.md), [docs/store-split-map.md](docs/store-split-map.md) |
| Raising a need, handing off work, or items addressed to this repository | [Centurion's inbox](https://github.com/locusipse/products/tree/main/centurion/inbox), per [the inbox pattern](https://github.com/locusipse/workspace/blob/main/docs/inbox.md) |

Register every new README or guide in this table or from a linked document.
One source of truth per fact: link, don't duplicate. Update docs in the same
change as the code they describe.

## Owning product and inbox

Centurion owns this repository ([product map](https://github.com/locusipse/products/blob/main/AGENTS.md#product-map)). Why the engine
exists, for whom and in what order is in the products repository,
`centurion/prd.md`; nothing from it is copied here. To raise a need or hand
off work, add a file to [Centurion's inbox](https://github.com/locusipse/products/tree/main/centurion/inbox) in the products repository.
Priorities and consumer needs go to that inbox, not into this repository's
docs.
Before starting work, check that inbox for items addressed to this
repository. How it works: [the inbox pattern](https://github.com/locusipse/workspace/blob/main/docs/inbox.md).

## Rules

- **Engine boundary.** The engine never learns the words model, prompt,
  token or tool. media-vault, a Swift macOS app with no AI in it, is the
  consumer that tests the boundary: if an application like it could not use
  a feature, the feature belongs in Centurion, not here
  ([ADR-0033](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0033-the-engine-boundary.md)).
- Named modules and `import std;` for first-party code. Modules are
  `centurion.engine.<name>`, namespaces `centurion::engine::<name>`
  ([ADR-0001](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0001-conventions-naming-and-public-dependencies.md)).
- `snake_case` for types, functions and variables. Private and protected
  members use a leading underscore and go at the top of the class. Template
  parameters are CamelCase.
- Every `.cppm` starts with `@file`/`@brief`, and every exported declaration
  has a `///` contract. `make doc-lint` must pass.
- Return expected failures as `std::expected`. Invariant guards must survive
  release builds, so never use `assert()` for them.
- Create targets only through `centurion_engine_add_module()` /
  `centurion_engine_add_executable()` ([cmake/targets.cmake](cmake/targets.cmake)).
  Declare third-party packages only in [cmake/dependencies.cmake](cmake/dependencies.cmake),
  pinned by release-archive URL and SHA256, and commit the tree under
  `vendor/` with `git add -f`. Never `find_package`, submodules or git
  sources. Never modify a vendored tree.
- Tests live next to the code as `*.t.cpp` (Catch2). Integration scenarios
  go in `integration_tests/<domain>/`.
- **ADR first** for anything that changes the durability or replay model,
  the schema's invariants, the Lua host surface or sandbox (each new
  capability lands on a new engine version), the concurrency topology, the
  public consumer API, or the dependency policy. See [the ADR index](https://github.com/locusipse/products/blob/main/centurion/adrs/README.md), in products.
- Schema changes add a reversible migration pair under `migrations/` and
  update [docs/schema.md](docs/schema.md) and the diagrams in
  [docs/data-model.md](docs/data-model.md) in the same change.
- Moving code from Centurion must not change behaviour: move its tests with
  it and keep them green.
- **Telemetry is emitted at a commit point, never from replay**
  (ADR-0104): a span or metric point about a step is made from its event
  in the store and emitted after the transaction commits
  ([libraries](docs/libs/README.md#the-run-lifecycles-signals)). A change
  that adds something worth watching adds its panel to infrastructure's
  dashboards (`telemetry/dashboards/`, R80).

## Workflow

- Name branches as [git.md](https://github.com/locusipse/project-standards/blob/main/general/git.md#branches) says. Never commit to
  `main`. Open a draft PR using [the template](.github/pull_request_template.md);
  the owner reviews and merges.
- Every change starts with a proposal in products: a pull request that adds
  a file under its `proposals/`. That pull request's number is the change ID
  `P-<number>`. Every branch and pull request of the change carries it: the branch
  description starts `p-<number>-` and the PR title starts `P-<number> `
  ([changes](https://github.com/locusipse/workspace/blob/main/docs/changes.md)).
- Conventional commit subjects (`feat(store): …`). Every commit carries a
  DCO `Signed-off-by:` line (`git commit -s`).
- Bug fixes: commit a failing test first with a subject starting
  `Red test:`, then the fix.
- Everything else follows [project-standards' git rules](https://github.com/locusipse/project-standards/blob/main/general/git.md).

Before reporting work done, run `make test-all` (unit tests, test discovery,
format check, documentation lint) and `make test PRESET=asan`. Use `make fmt`
to format. `make cpp-lint` is advisory.
