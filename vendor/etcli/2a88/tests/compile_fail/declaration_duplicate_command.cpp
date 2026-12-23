import etcli;

// Two sibling subcommands share the name `child`. The tree builds, but asserting
// sibling command-name uniqueness must fail compilation with a rule-specific
// marker.
constexpr auto invalid_tree = etcli::cmd({
    .name_ = "tool",
    .summary_ = "Duplicate command name",
    .subcommands_ =
        etcli::subcommands(etcli::cmd({.name_ = "child", .summary_ = "First child"}),
                             etcli::cmd({.name_ = "child", .summary_ = "Second child"})),
});

static_assert(etcli::unique_command_names(invalid_tree),
              "etcli declaration: duplicate command name");
