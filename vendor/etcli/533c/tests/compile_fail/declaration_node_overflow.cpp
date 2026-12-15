import etcli;

// A profile that admits at most two tree nodes. Authoring a root with three
// subcommands (four nodes total) exceeds `max_nodes_`. Rather than the generic
// `std::array::at` out-of-range diagnostic, the authoring helper raises a
// rule-specific marker so the "never a silent truncation" invariant names the
// exceeded limit like every other capacity gate.
//
// Marker mechanism: unlike the `static_assert`-based capacity fixtures, this
// marker is produced by a `throw` in constant evaluation (see
// `detail::reserve_node_slot` in the declaration partition), so Clang surfaces the
// text only through its echoed caret source line. The gate therefore depends on
// the default caret diagnostics of the checked-in presets and would not match the
// marker under `-fno-caret-diagnostics`.
constexpr etcli::capacities two_nodes{.max_children_ = 8, .max_nodes_ = 2};
using cli = etcli::declaration_profile<two_nodes>;

constexpr auto invalid_tree = cli::cmd({
    .name_ = "tool",
    .summary_ = "Too many nodes",
    .subcommands_ = cli::subcommands(cli::cmd({.name_ = "one", .summary_ = "1"}),
                                     cli::cmd({.name_ = "two", .summary_ = "2"}),
                                     cli::cmd({.name_ = "three", .summary_ = "3"})),
});

static_assert(invalid_tree.count_ == 4, "etcli declaration: too many nodes");
