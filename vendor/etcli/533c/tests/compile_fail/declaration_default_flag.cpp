import etcli;

// A flag may default to `true` only when it is negatable, so `--no-color` can turn
// it off. This one is not, so its default is rejected.
constexpr auto invalid_tree = etcli::cmd({
    .name_ = "tool",
    .summary_ = "Default on a flag that cannot be negated",
    .options_ = etcli::options(etcli::opt({
        .long_name_ = "--color",
        .value_ = etcli::value_kind::boolean,
        .action_ = etcli::option_action::set_true,
        .default_value_ = "true",
    })),
});

static_assert(etcli::coherent_defaults(invalid_tree),
              "etcli declaration: incoherent default value");
