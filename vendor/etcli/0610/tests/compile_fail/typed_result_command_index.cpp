import etcli;

constexpr auto tree = etcli::cmd({.name_ = "tool", .summary_ = "Invalid result index"});

using invalid_result = etcli::command_result<tree, 1>;

auto main() -> int {
  return sizeof(invalid_result);
}
