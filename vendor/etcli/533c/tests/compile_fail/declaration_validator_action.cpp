import std;
import etcli;

constexpr auto never(std::string_view) noexcept -> std::optional<std::string_view> {
  return std::nullopt;
}

// A `set_true` flag takes no value, so there is nothing for a validator to
// receive. The tree builds, but asserting validator coherence must fail
// compilation with a rule-specific marker.
constexpr auto invalid_tree = etcli::cmd({
    .name_ = "tool",
    .summary_ = "Validator on a flag",
    .options_ = etcli::options(etcli::opt({.long_name_ = "--verbose", .validator_ = never})),
});

static_assert(etcli::coherent_validators(invalid_tree),
              "etcli declaration: incoherent validator");
