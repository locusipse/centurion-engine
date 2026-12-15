# src/run/ — the second module, `etcli.run`, and its partitions.
#
# A separate named module with its own target, `etcli_run` (`etcli::run`), not
# a partition of `etcli`: the core never runs handlers, reads the environment,
# writes to a stream or exits, and a program that renders its own output keeps
# a library with no I/O by linking only `etcli::etcli` (ADR 0004). The partition
# files are `etcli-run-<partition>.cppm` for the partition `etcli.run:<partition>`,
# listed in dependency order.

etcli_run_library(
  INTERFACE
    etcli-run-writer.cppm
    etcli-run-handlers.cppm
    etcli-run-providers.cppm
    etcli-run-environment.cppm
    etcli-run-dispatch.cppm
    etcli-run-runner.cppm
    etcli-run.cppm)
