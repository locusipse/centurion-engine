// Must not compile: a provider does not take a prefix and a candidate_writer.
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

// A provider must take a prefix and a candidate_writer.
auto const table = etcli::providers<tree>(etcli::provide<"hosts">([](int) {}));
auto main() -> int {
  return static_cast<int>(sizeof(table));
}
