import etcli;

// An option long name that omits the required `--` prefix is not a well-formed
// long option name. The tree builds, but asserting name validity must fail
// compilation with a rule-specific marker.
constexpr auto invalid_tree = etcli::cmd({
    .name_ = "tool",
    .summary_ = "Malformed option name",
    .options_ = etcli::options(etcli::opt({.long_name_ = "bad", .description_ = "Bad"})),
});

static_assert(etcli::valid_names(invalid_tree), "etcli declaration: malformed name");
