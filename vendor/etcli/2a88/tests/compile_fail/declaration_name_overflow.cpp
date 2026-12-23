import etcli;

// A command name longer than the profile's max_name records an overflow. The
// tree builds (never a silent truncation), and asserting that no name
// overflowed must fail compilation with a rule-specific marker, proving that
// name exhaustion is a hard error rather than a truncated declaration. The
// summary fits max_text_, so only the name bound is at fault.
constexpr etcli::capacities tiny{.max_name_ = 4};
constexpr auto invalid_tree = etcli::cmd<tiny>({.name_ = "toolongname", .summary_ = "x"});

static_assert(!etcli::name_overflowed(invalid_tree), "etcli declaration: name exceeds max_name");
