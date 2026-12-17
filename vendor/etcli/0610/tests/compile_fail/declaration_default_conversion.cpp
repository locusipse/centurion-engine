import etcli;

// The default `many` is not a number, so applying it would fail at run time.
// Validation rejects it where it is declared.
constexpr auto invalid_tree = etcli::cmd({
    .name_ = "tool",
    .summary_ = "Default that does not convert",
    .options_ = etcli::options(etcli::opt({
        .long_name_ = "--count",
        .value_ = etcli::value_kind::signed_integer,
        .action_ = etcli::option_action::set,
        .default_value_ = "many",
    })),
});

static_assert(etcli::coherent_defaults(invalid_tree),
              "etcli declaration: incoherent default value");
