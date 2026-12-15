import etcli;

// A `count` option has no value a variable could give it, so naming an
// environment variable on one is a declaration that says something the runtime
// cannot do. The tree builds, but asserting environment coherence must fail
// compilation with a rule-specific marker.
constexpr auto invalid_tree = etcli::cmd({
    .name_ = "tool",
    .summary_ = "Environment on a counter",
    .options_ = etcli::options(etcli::opt({.long_name_ = "--verbose",
                                           .value_ = etcli::value_kind::boolean,
                                           .action_ = etcli::option_action::count,
                                           .environment_ = "TOOL_VERBOSE"})),
});

static_assert(etcli::coherent_environment(invalid_tree),
              "etcli declaration: incoherent environment fallback");
