import std;
import etcli;

// A tree that breaks a declaration rule (two options share one spelling) is
// handed to `parse`. The parse checks `valid(tree)` itself, so this fails to
// compile with the parse's own marker, whichever rule the tree breaks, instead of
// parsing a tree the declaration side already rejects.
constexpr auto invalid_tree = etcli::cmd({
    .name_ = "tool",
    .summary_ = "Invalid tree",
    .options_ = etcli::options(etcli::opt({.long_name_ = "--force"}), etcli::opt({.long_name_ = "--force"})),
});

auto parse_it() {
  return etcli::parse<invalid_tree>(etcli::borrowed_arguments::from_arguments(std::span<std::string_view const>{}));
}
