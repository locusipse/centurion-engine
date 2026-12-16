# centurion-engine

A durable, deterministic Lua workflow engine and its in-process CLI
(`centurion-workflow`), extracted from Centurion. C++26 with named modules and
`import std`, built with CMake presets. Follow
[project-standards](https://github.com/locusipse/project-standards/tree/main): its [C++](https://github.com/locusipse/project-standards/tree/main/cpp) guide for layout, naming,
comments, CMake and tests, and its [Lua](https://github.com/locusipse/project-standards/tree/main/lua) guide for workflows.

This repository is public and MIT-licensed. Everything in it, history and
comments included, is read by anyone: name no private repository, link to no
private document, and put nothing about the business here.

## Context routing table

Find the area you're touching and read that source of truth first. This
repository is public: it routes only to documents in this repository and to
the public project-standards. The engine's product documents (why it exists,
for whom, in what order) and its architecture decision records are not in this
repository; ADRs are cited by number (`ADR-0014`), and what each one decided
that a reader needs is stated in the document it is cited from.

| If the work is about… | Read first |
|---|---|
| What the engine is and does, its status | [README.md](README.md), then [docs/use-cases.md](docs/use-cases.md) for the shapes it supports and what it does not yet |
| How it is built: layers, module names, where code goes | [src/CMakeLists.txt](src/CMakeLists.txt) (build order and allowed domain edges), [cmake/architecture.cmake](cmake/architecture.cmake) (the layer check), [README.md](README.md#source-layout) |
| C++ style, modules, naming, Doxygen, CMake, tests | [project-standards/cpp](https://github.com/locusipse/project-standards/tree/main/cpp) |
| Writing workflow scripts: replay, keys, activity names, style | [project-standards/lua](https://github.com/locusipse/project-standards/tree/main/lua) |
| The `src/libs/` modules, and how `error`, `json` and `log` differ from the private utility library they replaced | [docs/libs/README.md](docs/libs/README.md) |
| Third-party packages and how to add one | [docs/dependencies.md](docs/dependencies.md) + [vendor/README.md](vendor/README.md) |
| Tables, relationships and state machines (with diagrams) | [docs/data-model.md](docs/data-model.md) |
| The engine schema's migrations, and what consumers may do with it | [docs/schema.md](docs/schema.md), [shared SQL migration rules](https://github.com/locusipse/project-standards/blob/main/general/sql-migrations.md) |
| The `centurion-workflow` commands, exit codes, help and errors, handler layout, the Lua host surfaces, and building another binary (the commands are [etcli-cpp](https://github.com/locusipse/etcli-cpp) trees, ADR-0037; a consumer adds commands to a family's group, ADR-0038) | [docs/cli.md](docs/cli.md), [src/examples/custom-cli/README.md](src/examples/custom-cli/README.md) |
| The daemon protocol: frames, handshake, messages, errors, operations | [docs/protocol.md](docs/protocol.md) |
| Embedding the engine in a program: a first look, building it as a CMake subproject | [docs/guides/embedding.md](docs/guides/embedding.md) |
| Example consumers, and how to add one | [src/examples/README.md](src/examples/README.md) |
| Workflow shapes and hosting topologies the engine supports, and what it does not yet | [docs/use-cases.md](docs/use-cases.md) |
| Toolchain, presets, sanitizers, editor setup | [docs/toolchain.md](docs/toolchain.md) |
| Engine semantics: replay, the Lua host surfaces, activities | [docs/cli.md#host-surfaces](docs/cli.md#host-surfaces), [docs/data-model.md](docs/data-model.md), [docs/protocol.md](docs/protocol.md) |
| History: what moved from Centurion, the phases (complete), and the store split (decisions D1-D6) | [docs/extraction-plan.md](docs/extraction-plan.md), [docs/store-split-map.md](docs/store-split-map.md) |
| Contributing from outside: prerequisites, pull request rules, reporting a bug | [CONTRIBUTING.md](CONTRIBUTING.md) |
| Community and security policy | The organization's public [.github](https://github.com/locusipse/.github) repository: `CODE_OF_CONDUCT.md` and `SECURITY.md` |

Register every new README or guide in this table or from a linked document.
One source of truth per fact: link, don't duplicate. Update docs in the same
change as the code they describe.

## Owning product

Centurion owns this repository. Its product documents (why the engine exists,
for whom and in what order), the architecture decision records and the
maintainers' hand-off notes are kept by the maintainers and are not in this
repository. Do not copy them here, link to them or name where they live.
Priorities and consumer needs belong in an issue, not in this repository's
docs.

## Rules

- **Engine boundary.** The engine never learns the words model, prompt,
  token or tool. The test is an application with no AI in it, such as a
  media library written in Swift: if an application like that could not use
  a feature, the feature belongs in Centurion, not here (ADR-0033).
- Named modules and `import std;` for first-party code. Modules are
  `centurion.engine.<name>`, namespaces `centurion::engine::<name>`
  (ADR-0001).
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
  public consumer API, or the dependency policy. The ADRs are kept by the
  maintainers, not in this repository: raise the need in an issue first.
- Schema changes add a reversible migration pair under `migrations/` and
  update [docs/schema.md](docs/schema.md) and the diagrams in
  [docs/data-model.md](docs/data-model.md) in the same change.
- Moving code from Centurion must not change behaviour: move its tests with
  it and keep them green.
- **Telemetry is emitted at a commit point, never from replay**
  (ADR-0104): a span or metric point about a step is made from its event
  in the store and emitted after the transaction commits
  ([libraries](docs/libs/README.md#the-run-lifecycles-signals)). A change
  that adds something worth watching adds its panel to the maintainers'
  telemetry dashboards, which are kept outside this repository.

## Workflow

- Name branches as [git.md](https://github.com/locusipse/project-standards/blob/main/general/git.md#branches) says. Never commit to
  `main`. Open a draft PR using [the template](.github/pull_request_template.md);
  the owner reviews and merges.
- A change the maintainers plan carries a change ID `P-<number>`: the branch
  description starts `p-<number>-` and the pull request title starts
  `P-<number> `. A contribution from outside needs no ID; open an issue
  first for anything that touches the rules above.
- Conventional commit subjects (`feat(store): …`). Every commit carries a
  DCO `Signed-off-by:` line (`git commit -s`).
- Bug fixes: commit a failing test first with a subject starting
  `Red test:`, then the fix.
- Everything else follows [project-standards' git rules](https://github.com/locusipse/project-standards/blob/main/general/git.md).

Before reporting work done, run `make test-all` (unit tests, test discovery,
format check, documentation lint) and `make test PRESET=asan`. Use `make fmt`
to format. `make cpp-lint` is advisory.
