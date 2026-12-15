/// @file etcli-run.cppm
/// @brief `etcli.run` primary module interface — handlers, dynamic completion
/// providers, the environment fallback, `dispatch` and `run`.
///
/// A second module beside `etcli`, with its own CMake target (`etcli::run`),
/// because the core promises never to run handlers, read the environment, write
/// to a stream or exit (ADR 0004). It imports `etcli` and adds exactly those
/// things, each only through what its caller passes: writers, whether stdout is
/// a terminal, and an environment lookup. A consumer writes `import etcli.run;`
/// and never names a partition; as in the core, only this file re-exports.
///
/// Partitions, in dependency order: the writers, the handler table and the
/// invocation a handler receives, the providers of dynamic completion, the
/// environment fallback, dispatch, and the runner.

export module etcli.run;

export import :writer;
export import :handlers;
export import :providers;
export import :environment;
export import :dispatch;
export import :runner;
