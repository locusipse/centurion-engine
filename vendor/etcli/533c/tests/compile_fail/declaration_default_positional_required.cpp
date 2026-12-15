import etcli;

// A required positional is always given, so a default on it can never apply.
constexpr auto invalid_tree = etcli::cmd({
    .name_ = "tool",
    .summary_ = "Default on a required positional",
    .positionals_ = etcli::positionals(etcli::pos({
        .name_ = "target",
        .value_ = etcli::value_kind::text,
        .required_ = true,
        .default_value_ = "here",
    })),
});

static_assert(etcli::coherent_defaults(invalid_tree),
              "etcli declaration: incoherent default value");
