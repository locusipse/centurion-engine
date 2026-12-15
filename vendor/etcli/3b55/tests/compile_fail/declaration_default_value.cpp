import std;
import etcli;

// A choice option declares a default (`yaml`) that is not a member of its own
// choice set (`json`, `text`). The completion metadata is otherwise coherent, so
// asserting default coherence must fail compilation with a rule-specific marker.
constexpr auto invalid_tree = etcli::cmd({
    .name_ = "tool",
    .summary_ = "Incoherent default",
    .options_ = etcli::options(etcli::opt({
        .long_name_ = "--format",
        .description_ = "Output format",
        .value_ = etcli::value_kind::choice,
        .action_ = etcli::option_action::set,
        .default_value_ = "yaml",
        .completion_ = etcli::choice_completion("json", "text"),
    })),
});

static_assert(etcli::coherent_defaults(invalid_tree),
              "etcli declaration: incoherent default value");

// A default that the option's own validator rejects is incoherent too: it
// converts, but would be refused the moment it were typed (SPEC-OPT-15). The
// fixture `declaration_default_validator` pins this case on its own.
constexpr auto rejects_everything(std::string_view) noexcept -> std::optional<std::string_view> {
  return "never";
}

constexpr auto rejected_tree = etcli::cmd({
    .name_ = "tool",
    .summary_ = "Default its validator rejects",
    .options_ = etcli::options(etcli::opt({.long_name_ = "--name",
                                           .value_ = etcli::value_kind::text,
                                           .action_ = etcli::option_action::set,
                                           .default_value_ = "x",
                                           .validator_ = rejects_everything})),
});

static_assert(etcli::coherent_defaults(rejected_tree),
              "etcli declaration: incoherent default value");
