import etcli;

constexpr etcli::capacities caps{.max_text_ = 12};
constexpr auto invalid_tree = etcli::cmd<caps>({
    .name_ = "tool",
    .summary_ = "Negation",
    .options_ = etcli::options<caps>(etcli::opt<caps>({
        .long_name_ = "--abcdefghij",
        .value_ = etcli::value_kind::boolean,
        .action_ = etcli::option_action::set_true,
        .negatable_ = true,
    })),
});

static_assert(etcli::coherent_actions(invalid_tree),
              "etcli declaration: negation exceeds max_text");
