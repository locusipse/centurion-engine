import etcli;

// A choice option carries `completion_kind::none` (the default) instead of its
// required closed candidate set: representable, but incoherent. The tree builds,
// but asserting completion coherence must fail compilation with a rule-specific
// marker.
constexpr auto invalid_tree = etcli::cmd({
    .name_ = "tool",
    .summary_ = "Incoherent completion",
    .options_ = etcli::options(etcli::opt({.long_name_ = "--format",
                                               .description_ = "Choice without candidates",
                                               .value_ = etcli::value_kind::choice,
                                               .action_ = etcli::option_action::set})),
});

static_assert(etcli::coherent_completion(invalid_tree),
              "etcli declaration: incoherent completion metadata");
