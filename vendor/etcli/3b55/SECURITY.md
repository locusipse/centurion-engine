# Security Policy

## Supported versions

`etcli` is pre-1.0. Security fixes are applied to the latest released tag on
the `main` branch.

## Reporting a vulnerability

Please report security-sensitive issues privately rather than opening a public
issue:

- Email **manuel.rdrs@gmail.com**, or
- Use GitHub's private vulnerability reporting on this repository.

Please include a description, affected version or commit, and a reproduction if
you have one. You can expect an acknowledgement within a few days.

## Threat model

Worth stating plainly, because it determines what counts as a vulnerability
here.

etcli parses `argv` — input that is untrusted in the sense that it is arbitrary,
but that arrives from a process the user already started. It performs no I/O,
opens no files, spawns nothing, and touches no network. It allocates no memory
at runtime (ADR 0002), so it has no heap to corrupt of its own.

What that leaves, and what a report should look like:

- **A memory-safety defect on hostile input** — an out-of-bounds read of a
  caller's buffer, or of borrowed `argv` storage. This is the real risk surface:
  the parser and renderer are bounded index arithmetic over borrowed views.
  `tests/fuzz/` exists for exactly this class and has run millions of executions
  under ASan and UBSan; a reproducer that gets past it is very welcome.
- **A capacity bound that can be exceeded rather than reported** — silent
  truncation where a structured error is promised.
- **A declaration that passes `valid()` but misparses** — a compile-time
  guarantee that does not hold at runtime.

Not vulnerabilities: help text you dislike, a parse error you would have worded
differently, or a caller passing a buffer smaller than the output requires
(which is reported, not overrun).
