# Golden files

What `etcli.generate` writes is compared byte for byte with what etcli-zig
writes for the same tree, in `tests/generate_golden.t.cpp`. The files here are
etcli-zig's, unchanged, from commit `7944eca`. Do not edit one to match the
code: a difference is a listed substitution in the test and an entry in
[docs/parity.md](../../docs/parity.md).

- `etcli-zig/` is etcli-zig's `integration_tests/snapshots/` (`completion/`,
  `man/` and `schema/`), the output for the snapshot tree of
  `integration_tests/snapshot_tree.zig`. `tree` in the test is that tree in C++.
- `tree-b/` is what the same commit writes for a second tree, `tree_b.zig`, which
  covers what the snapshot tree does not: hidden and deprecated commands and
  options, nesting, inherited options, an environment variable, escaping and every
  documentation field, and the options that choose what is listed. `tree_b` in
  the test is that tree in C++. The files are the output of `tree_b.zig`
  (`zig build run`, Zig 0.17) with the `cli` module pointing at
  `src/cli/root.zig` of an unmodified checkout of etcli-zig at that commit; the
  build file only maps that module:

  ```zig
  const cli = b.createModule(.{ .root_source_file = .{ .cwd_relative = "<etcli-zig>/src/cli/root.zig" } });
  ```

  The file names are `<options>.tool.<ext>`: `hidden.` lists hidden entries,
  `nodeprecated.` leaves out deprecated ones, `titled.` is a man page in section 8
  with its header fields set, `lean.` is a schema without docs, environment
  metadata, inherited options and deprecated entries.
