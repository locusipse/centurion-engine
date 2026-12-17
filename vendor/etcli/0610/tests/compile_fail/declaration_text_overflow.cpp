import etcli;

// A summary longer than the profile's max_text records an overflow. The tree
// builds (never a silent truncation), and asserting that no prose overflowed
// must fail compilation with a rule-specific marker, proving that prose
// exhaustion is a hard error rather than a truncated declaration. The name
// fits max_name_, so only the prose bound is at fault.
constexpr etcli::capacities tiny{.max_text_ = 4};
constexpr auto invalid_tree = etcli::cmd<tiny>({.name_ = "tool", .summary_ = "too long a summary"});

static_assert(!etcli::text_overflowed(invalid_tree), "etcli declaration: text exceeds max_text");
