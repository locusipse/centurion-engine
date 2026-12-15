import etcli;

// A command declares a replacement but is not deprecated. Nothing would show the
// text, so the declaration says something the runtime never does. The tree
// builds, but asserting visibility coherence must fail compilation with a
// rule-specific marker.
constexpr auto invalid_tree = etcli::cmd({
    .name_ = "tool",
    .summary_ = "Deprecation text without a deprecation",
    .subcommands_ = etcli::subcommands(etcli::cmd({
        .name_ = "old",
        .summary_ = "Not actually deprecated",
        .deprecation_ = etcli::deprecation{.replacement_ = "new"},
    })),
});

static_assert(etcli::coherent_visibility(invalid_tree),
              "etcli declaration: incoherent visibility");
