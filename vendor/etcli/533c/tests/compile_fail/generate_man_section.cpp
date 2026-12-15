// Must not compile: a man page in a section outside 1 to 9.
import std;
import etcli;
import etcli.generate;

constexpr auto tree = etcli::cmd({.name_ = "tool", .summary_ = "Man section fixture"});

inline constexpr etcli::man_options ten{.section_ = 10};

constexpr auto page = etcli::man_page<tree, "", etcli::no_docs, ten>();

auto main() -> int {
  return static_cast<int>(page.size());
}
