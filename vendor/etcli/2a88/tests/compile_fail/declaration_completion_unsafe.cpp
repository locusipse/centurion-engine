import etcli;

// A choice with a space in it: a completion script could not carry it safely.
// Only ASCII letters, digits and `- _ . / @ % + , =` are allowed in a choice or
// static completion candidate, so asserting completion coherence must fail
// compilation with the rule-specific marker.
constexpr auto invalid_tree = etcli::cmd({
    .name_    = "tool",
    .summary_ = "Unsafe completion candidate",
    .options_ = etcli::options(etcli::opt({.long_name_  = "--mode",
                                           .description_ = "Choice with a space",
                                           .value_      = etcli::value_kind::choice,
                                           .completion_ = etcli::choice_completion("fast", "very slow")})),
});

static_assert(etcli::coherent_completion(invalid_tree), "etcli declaration: incoherent completion metadata");
