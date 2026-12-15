/// @file etcli.cppm
/// @brief `etcli` primary module interface — the single name a consumer
/// imports.
///
/// etcli is a C++26 modules-only, allocation-free library for declaring a
/// command tree and parsing arguments against it. The public surface is one
/// module (`etcli`) composed of partitions; a consumer writes `import etcli;`
/// and never names a partition. Partitions are an internal organizing device,
/// not API — re-exported here, and only here, so that the set of names etcli
/// publishes is readable in one file.
///
/// Partitions are listed in dependency order, which is also roughly the order
/// a token travels through them: a declaration is validated, input is
/// adapted, the parser selects a command, the two grammars consume tokens,
/// errors and state accumulate, and conversions/actions produce the typed
/// result.

export module etcli;

export import :version;
export import :introspect;

export import :names;
export import :declaration;
export import :validation;
export import :input;
export import :parser;
export import :option_grammar;
export import :argument_scan;
export import :positional_grammar;
export import :parse_errors;
export import :parse_state;
export import :conversion;
export import :result;
export import :actions;
export import :render;

// The bridge between the two halves above: spec type -> declaration value.
// Listed last because it is the only partition that depends on both.
export import :derive;
