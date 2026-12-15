import etcli;

// A required option that is hidden from every generated surface is incoherent: a
// user forced to supply it can never discover it. The tree builds, but asserting
// visibility coherence must fail compilation with a rule-specific marker.
constexpr auto invalid_tree = etcli::cmd({
    .name_ = "tool",
    .summary_ = "Incoherent visibility",
    .options_ = etcli::options(etcli::opt({.long_name_ = "--token",
                                               .description_ = "Required but hidden",
                                               .required_ = true,
                                               .visibility_ = etcli::visibility::hidden})),
});

static_assert(etcli::coherent_visibility(invalid_tree),
              "etcli declaration: incoherent visibility");
