import std;
import etcli;
import etcli.run;

constexpr auto tree = etcli::cmd({
    .name_        = "tool",
    .summary_     = "Handler table fixture",
    .subcommands_ = etcli::subcommands(etcli::cmd({.name_ = "copy", .summary_ = "Copy files"})),
});

// The handler returns an int, not a handler_result: a program that wanted an exit
// code from its handler uses the failure type instead.
auto const table = etcli::handlers<tree>(etcli::on<"copy">([](etcli::invocation<tree, 1> const&) -> int { return 0; }));

auto main() -> int {
  return static_cast<int>(std::tuple_size_v<std::remove_cvref_t<decltype(table.entries())>>);
}
