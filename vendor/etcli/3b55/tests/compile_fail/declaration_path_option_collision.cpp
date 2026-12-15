import etcli;

// A subcommand `copy` redeclares the visible long spelling `--verbose` (and the
// short name `-v`) already declared by its ancestor `tool`. Each command's own
// options are individually unique, so `unique_long_option_names` accepts the
// tree, but ADR 0006 forbids a visible option spelling from colliding across
// levels along an invocation path. The tree builds, but asserting the
// path-scoped option-collision rule must fail compilation with a rule-specific
// marker.
constexpr auto invalid_tree = etcli::cmd({
    .name_ = "tool",
    .summary_ = "Option collides along an invocation path",
    .options_ = etcli::options(etcli::opt({.long_name_ = "--verbose",
                                               .short_name_ = 'v',
                                               .value_ = etcli::value_kind::boolean,
                                               .action_ = etcli::option_action::set_true})),
    .subcommands_ = etcli::subcommands(etcli::cmd({
        .name_ = "copy",
        .summary_ = "Copy files",
        .options_ = etcli::options(etcli::opt({.long_name_ = "--verbose",
                                                   .short_name_ = 'v',
                                                   .value_ = etcli::value_kind::boolean,
                                                   .action_ = etcli::option_action::set_true})),
    })),
});

static_assert(etcli::unique_path_option_names(invalid_tree),
              "etcli declaration: option collides along invocation path");
