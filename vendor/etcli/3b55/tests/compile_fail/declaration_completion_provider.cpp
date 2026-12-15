import etcli;

// A reserved dynamic-completion provider identity that is non-empty (so the
// per-kind completion coherence rule accepts it) but malformed as a stable
// identifier: representable, but incoherent. The tree builds, but asserting the
// reserved-provider grammar must fail compilation with a rule-specific marker.
constexpr auto invalid_tree = etcli::cmd({
    .name_ = "deploy",
    .summary_ = "Malformed reserved provider",
    .positionals_ = etcli::positionals(etcli::pos({
        .name_ = "target",
        .description_ = "Dynamic target",
        .value_ = etcli::value_kind::text,
        .required_ = true,
        .maximum_count_ = 1,
        .completion_ = etcli::dynamic_completion("bad target"),
    })),
});

static_assert(etcli::valid_completion_providers(invalid_tree),
              "etcli declaration: malformed completion provider");
