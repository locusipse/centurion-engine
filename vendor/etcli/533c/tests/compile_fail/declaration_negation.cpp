import etcli;

constexpr auto invalid_tree = etcli::cmd({
    .name_ = "tool",
    .summary_ = "Invalid negation",
    .options_ = etcli::options(etcli::opt({.long_name_ = "--quiet",
                                               .value_ = etcli::value_kind::boolean,
                                               .action_ = etcli::option_action::set_false,
                                               .negatable_ = true})),
});

static_assert(etcli::coherent_actions(invalid_tree),
              "etcli declaration: incoherent boolean negation");
