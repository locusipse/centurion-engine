import etcli;

constexpr auto invalid_tree = etcli::cmd({
    .name_ = "tool",
    .summary_ = "Generated path collision",
    .options_ = etcli::options(etcli::opt({.long_name_ = "--color",
                                               .value_ = etcli::value_kind::boolean,
                                               .action_ = etcli::option_action::set_true,
                                               .negatable_ = true})),
    .subcommands_ = etcli::subcommands(etcli::cmd({
        .name_ = "run",
        .summary_ = "Run",
        .options_ = etcli::options(etcli::opt({.long_name_ = "--no-color"})),
    })),
});

static_assert(etcli::unique_path_option_names(invalid_tree),
              "etcli declaration: generated option collides along invocation path");
