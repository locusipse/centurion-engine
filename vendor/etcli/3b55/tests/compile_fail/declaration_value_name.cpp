import etcli;

// A value name is written between angle brackets in help, so it holds only
// letters, digits, `_` and `-`. This one holds a space, which would read as two
// words and break the placeholder. The tree builds, but asserting value-name
// coherence must fail compilation with a rule-specific marker.
constexpr auto invalid_tree = etcli::cmd({
    .name_ = "tool",
    .summary_ = "Malformed value name",
    .options_ = etcli::options(etcli::opt({.long_name_ = "--output",
                                           .value_ = etcli::value_kind::text,
                                           .action_ = etcli::option_action::set,
                                           .value_name_ = "OUTPUT FILE"})),
});

static_assert(etcli::coherent_value_names(invalid_tree),
              "etcli declaration: incoherent value name");
