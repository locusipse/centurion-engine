// Must not compile: a provider names a completion the tree does not declare.
import std;
import etcli;
import etcli.run;

constexpr auto tree = etcli::cmd({
    .name_    = "tool",
    .summary_ = "Provider fixture",
    .options_ = etcli::options(etcli::opt({.long_name_   = "--host",
                                           .value_       = etcli::value_kind::text,
                                           .action_      = etcli::option_action::set,
                                           .completion_  = etcli::dynamic_completion("hosts")})),
});

constexpr auto hosts = [](std::string_view, etcli::candidate_writer& out) { out.add("localhost"); };

// No completion of the tree names `branches`.
auto const table = etcli::providers<tree>(etcli::provide<"branches">(hosts));
auto main() -> int {
  return static_cast<int>(sizeof(table));
}
