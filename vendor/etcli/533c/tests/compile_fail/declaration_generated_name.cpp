import etcli;

// The boolean option `--color` reserves the synthesized negation `--no-color`,
// which the command also declares explicitly. The tree builds, but asserting
// generated-name distinctness must fail compilation with a rule-specific marker.
constexpr auto invalid_tree = etcli::cmd({
    .name_ = "tool",
    .summary_ = "Generated name collision",
    .options_ = etcli::options(
        etcli::opt({.long_name_ = "--color",
                      .description_ = "Enable color",
                      .value_ = etcli::value_kind::boolean,
                      .action_ = etcli::option_action::set_true,
                      .negatable_ = true}),
        etcli::opt({.long_name_ = "--no-color", .description_ = "Collides with negation"})),
});

static_assert(etcli::distinct_generated_names(invalid_tree),
              "etcli declaration: generated name collision");
