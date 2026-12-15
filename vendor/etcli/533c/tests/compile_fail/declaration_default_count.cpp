import etcli;

// A `count` option determines its own value, so it may not declare a default.
constexpr auto invalid_tree = etcli::cmd({
    .name_ = "tool",
    .summary_ = "Default on a count option",
    .options_ = etcli::options(etcli::opt({
        .long_name_ = "--verbose",
        .value_ = etcli::value_kind::boolean,
        .action_ = etcli::option_action::count,
        .default_value_ = "true",
    })),
});

static_assert(etcli::coherent_defaults(invalid_tree),
              "etcli declaration: incoherent default value");
