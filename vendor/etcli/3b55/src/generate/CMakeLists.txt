# src/generate/ — the third module, `etcli.generate`, and its partitions.
#
# A separate named module with its own target, `etcli_generate`
# (`etcli::generate`), not a partition of `etcli` or of `etcli.run`: most programs
# write completion scripts, man pages and a schema at build or packaging time only,
# and a program that never does keeps its parse path free of them (ADR 0009). It
# imports `etcli` and nothing else, and neither of the other two modules imports
# it. The partition files are `etcli-generate-<partition>.cppm` for the partition
# `etcli.generate:<partition>`, listed in dependency order.

etcli_generate_library(
  INTERFACE
    etcli-generate-common.cppm
    etcli-generate-docs.cppm
    etcli-generate-completion.cppm
    etcli-generate-man.cppm
    etcli-generate-schema.cppm
    etcli-generate-artifacts.cppm
    etcli-generate.cppm)
