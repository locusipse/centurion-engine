import etcli;

constexpr auto tree = etcli::cmd({.name_ = "tool", .summary_ = "Invalid positional index"});

using invalid_result = etcli::positional_result_type<tree, 0, 0>;

auto main() -> int {
  return sizeof(invalid_result);
}
