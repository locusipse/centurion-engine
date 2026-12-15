import etcli;

// A variadic positional holds the tokens it was given; it has no single default.
constexpr auto invalid_tree = etcli::cmd({
    .name_ = "tool",
    .summary_ = "Default on a variadic positional",
    .positionals_ = etcli::positionals(etcli::pos({
        .name_ = "targets",
        .value_ = etcli::value_kind::text,
        .required_ = false,
        .maximum_count_ = 3,
        .default_value_ = "here",
    })),
});

static_assert(etcli::coherent_defaults(invalid_tree),
              "etcli declaration: incoherent default value");
