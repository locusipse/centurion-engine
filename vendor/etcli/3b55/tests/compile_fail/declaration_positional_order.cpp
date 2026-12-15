import etcli;

// A required positional follows an optional one, which is ambiguous to parse.
// The tree builds, but asserting positional ordering must fail compilation with
// a rule-specific marker.
constexpr auto invalid_tree = etcli::cmd({
    .name_ = "tool",
    .summary_ = "Positional ordering",
    .positionals_ = etcli::positionals(
        etcli::pos({.name_ = "maybe", .description_ = "Optional", .required_ = false}),
        etcli::pos({.name_ = "must", .description_ = "Required", .required_ = true})),
});

static_assert(etcli::ordered_positionals(invalid_tree),
              "etcli declaration: positional ordering");
