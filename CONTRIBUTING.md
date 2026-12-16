# Contributing to centurion-engine

The organization's code of conduct and security policy apply; GitHub links
them from this repository. Report a security issue privately, as the security
policy says, not in an issue.

## Prerequisites

- CMake 4.5 or newer, LLVM clang 23 or newer with its own libc++, Ninja and
  Doxygen. The validated versions and the toolchain selection are in
  [docs/toolchain.md](docs/toolchain.md).
- Swift 6 is optional. Where it is installed, `make test` also builds and
  tests the [swift-caller](src/examples/swift-caller/README.md) example;
  without it, that test is not registered.

Third-party packages are committed under `vendor/`. Do not modify a vendored
tree; [docs/dependencies.md](docs/dependencies.md) says how to add or update
one.

## Build and test

Run `make test-all` and `make test PRESET=asan`, as
[AGENTS.md](AGENTS.md#workflow) says, before pushing. They are the gate: CI does
not run by itself. Use `make fmt` to format; `make help` lists the rest.

## Pull requests

- One logical change per pull request, on a branch named by intent
  (`feat/`, `fix/`, `ref/`, `docs/`, `test/`, `build/`). Open it as a draft.
- Open an issue first for a change to the durability or replay model, the
  schema, the Lua host surface or sandbox, the public consumer API or the
  dependency policy. These need a recorded decision before code
  ([AGENTS.md](AGENTS.md#rules)).
- Use conventional commit subjects, such as `feat(store): ...`, and sign off
  every commit with `git commit -s`: the sign-off is the
  [Developer Certificate of Origin](https://developercertificate.org/).
- For a bug fix, commit a failing test first, with a subject starting
  `Red test:`, then the fix.
- A schema change adds a reversible migration pair under `migrations/` and
  updates [docs/schema.md](docs/schema.md) and
  [docs/data-model.md](docs/data-model.md) in the same change.
- Update the documents a change touches in the same pull request.
- Fill in [the pull request template](.github/pull_request_template.md),
  including the result of the verify commands.
- Say when a change breaks compatibility. There is no changelog yet.

## Reporting bugs

Open an issue with the engine version or commit, your platform and
toolchain, and a minimal reproduction: a Lua script and the
`centurion-workflow` command that runs it is best.

## License

By contributing you agree that your contribution is licensed under the
repository's [MIT license](LICENSE).
