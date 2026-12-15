import etcli;

// A `count` option takes no value, so help writes no placeholder for it and a
// value name has nothing to name. The tree builds, but asserting value-name
// coherence must fail compilation with a rule-specific marker.
constexpr auto invalid_tree = etcli::cmd({
    .name_ = "tool",
    .summary_ = "Value name on a counter",
    .options_ = etcli::options(etcli::opt({.long_name_ = "--verbose",
                                           .value_ = etcli::value_kind::boolean,
                                           .action_ = etcli::option_action::count,
                                           .value_name_ = "LEVEL"})),
});

static_assert(etcli::coherent_value_names(invalid_tree),
              "etcli declaration: incoherent value name");
