import etcli;

// An option declares the long name `--help`. The parse recognizes `--help` and
// `-h` as tokens of its own and ends with a help outcome, so such an option could
// never be reached; the declaration is rejected with a rule-specific marker.
constexpr auto invalid_tree = etcli::cmd({
    .name_ = "tool",
    .summary_ = "Reserved help name",
    .options_ = etcli::options(etcli::opt({.long_name_ = "--help", .short_name_ = 'h', .description_ = "Show help"})),
});

static_assert(etcli::unreserved_names(invalid_tree),
              "etcli declaration: reserved name");
