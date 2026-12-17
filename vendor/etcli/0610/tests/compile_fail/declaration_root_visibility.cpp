import etcli;

// The root command is the program itself: help cannot omit it and nothing can
// warn about it, so a hidden root is a declaration the runtime cannot honour.
// The tree builds, but asserting visibility coherence must fail compilation with
// a rule-specific marker.
constexpr auto invalid_tree = etcli::cmd({
    .name_ = "tool",
    .summary_ = "A hidden root",
    .visibility_ = etcli::visibility::hidden,
});

static_assert(etcli::coherent_visibility(invalid_tree),
              "etcli declaration: incoherent visibility");
