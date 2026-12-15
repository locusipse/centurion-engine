import etcli;

constexpr auto tree = etcli::cmd({.name_ = "tool", .summary_ = "Invalid option index"});

using invalid_result = etcli::option_result_type<tree, 0, 0>;

auto main() -> int {
  return sizeof(invalid_result);
}
