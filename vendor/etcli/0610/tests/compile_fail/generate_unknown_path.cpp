// Must not compile: a constant man page for a command the tree does not have.
import std;
import etcli;
import etcli.generate;

constexpr auto tree = etcli::cmd({.name_ = "tool", .summary_ = "Path fixture"});

constexpr auto page = etcli::man_page<tree, "paste">();

auto main() -> int {
  return static_cast<int>(page.size());
}
