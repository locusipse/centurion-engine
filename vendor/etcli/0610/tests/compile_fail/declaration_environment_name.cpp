import etcli;

// An option names an environment variable that no environment accepts: a name
// starts with an ASCII letter or `_`, and continues with letters, digits or `_`.
// The tree builds, but asserting environment coherence must fail compilation
// with a rule-specific marker.
constexpr auto invalid_tree = etcli::cmd({
    .name_ = "tool",
    .summary_ = "Malformed environment name",
    .options_ = etcli::options(etcli::opt({.long_name_ = "--token",
                                           .value_ = etcli::value_kind::text,
                                           .action_ = etcli::option_action::set,
                                           .environment_ = "TOOL-TOKEN"})),
});

static_assert(etcli::coherent_environment(invalid_tree),
              "etcli declaration: incoherent environment fallback");
