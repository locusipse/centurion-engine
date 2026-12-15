import std;
import etcli;

constexpr auto at_most_65535(std::string_view text) noexcept -> std::optional<std::string_view> {
  auto const number = etcli::convert_unsigned_integer(text);
  if (!number || *number > 65535) {
    return "must be at most 65535";
  }
  return std::nullopt;
}

// The default (`70000`) converts as an unsigned integer, but the option's own
// validator rejects it, so the option could never be left out. The tree builds,
// but asserting default coherence must fail compilation with a rule-specific
// marker.
constexpr auto invalid_tree = etcli::cmd({
    .name_ = "tool",
    .summary_ = "Default its validator rejects",
    .options_ = etcli::options(etcli::opt({.long_name_ = "--port",
                                           .value_ = etcli::value_kind::unsigned_integer,
                                           .action_ = etcli::option_action::set,
                                           .default_value_ = "70000",
                                           .validator_ = at_most_65535})),
});

static_assert(etcli::coherent_defaults(invalid_tree),
              "etcli declaration: incoherent default value");
