import std;
import etcli;
import etcli.run;

constexpr auto tree = etcli::cmd({
    .name_        = "tool",
    .summary_     = "Handler table fixture",
    .subcommands_ = etcli::subcommands(etcli::cmd({.name_ = "copy", .summary_ = "Copy files"})),
});

// `copy` is named twice.
auto const table = etcli::handlers<tree>(
    etcli::on<"copy">([](etcli::invocation<tree, 1> const&) -> etcli::handler_result { return {}; }),
    etcli::on<"copy">([](etcli::invocation<tree, 1> const&) -> etcli::handler_result { return {}; }));

auto main() -> int {
  return static_cast<int>(std::tuple_size_v<std::remove_cvref_t<decltype(table.entries())>>);
}
