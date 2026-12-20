import etcli;

// The `count` action carries no parsed value and therefore requires a boolean
// option; pairing it with a text value is incoherent. The tree builds, but
// asserting action coherence must fail compilation with a rule-specific marker.
constexpr auto invalid_tree = etcli::cmd({
    .name_ = "tool",
    .summary_ = "Incoherent action",
    .options_ = etcli::options(etcli::opt({.long_name_ = "--name",
                                               .description_ = "Text counted",
                                               .value_ = etcli::value_kind::text,
                                               .action_ = etcli::option_action::count})),
});

static_assert(etcli::coherent_actions(invalid_tree),
              "etcli declaration: incoherent option action");
