/// @file etcli-generate.cppm
/// @brief `etcli.generate` primary module interface — the generators: completion
/// scripts, man pages, the command schema and packaging artifacts.
///
/// A third module beside `etcli` and `etcli.run`, with its own CMake target
/// (`etcli::generate`), because most programs write these outputs at build or
/// packaging time only and should not compile them into every parse (ADR 0009). It
/// imports `etcli` and nothing else of ours; `etcli` and `etcli.run` do not import
/// it. Every generator writes into a caller's sink and none writes a file. A
/// consumer writes `import etcli.generate;` and never names a partition; as in the
/// core, only this file re-exports.
///
/// Partitions, in dependency order: the shared options and constants, the
/// documentation table, completion scripts, man pages, the schema and artifacts.

export module etcli.generate;

export import :common;
export import :docs;
export import :completion;
export import :man;
export import :schema;
export import :artifacts;
