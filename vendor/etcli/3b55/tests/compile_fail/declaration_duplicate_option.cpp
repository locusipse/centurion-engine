import etcli;

// Two options on one command share the long name `--dup`. The tree builds, but
// asserting option-name uniqueness must fail compilation with a rule-specific
// marker rather than silently accepting the collision.
constexpr auto invalid_tree = etcli::cmd({
    .name_ = "tool",
    .summary_ = "Duplicate option name",
    .options_ = etcli::options(etcli::opt({.long_name_ = "--dup", .description_ = "First"}),
                                 etcli::opt({.long_name_ = "--dup", .description_ = "Second"})),
});

static_assert(etcli::unique_long_option_names(invalid_tree),
              "etcli declaration: duplicate option name");
