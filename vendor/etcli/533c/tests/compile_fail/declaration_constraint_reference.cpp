import etcli;

// A constraint group references `--missing`, which is not declared on the
// command (only `--present` is). The tree builds, but asserting constraint-
// reference validity must fail compilation with a rule-specific marker.
constexpr auto invalid_tree = etcli::cmd({
    .name_ = "tool",
    .summary_ = "Invalid constraint reference",
    .options_ = etcli::options(etcli::opt({.long_name_ = "--present", .description_ = "Here"})),
    .constraints_ = etcli::constraints(etcli::constraint({
        .kind_ = etcli::constraint_kind::mutual_exclusion,
        .name_ = "group",
        .members_ = etcli::members("--missing"),
    })),
});

static_assert(etcli::valid_constraints(invalid_tree),
              "etcli declaration: invalid constraint reference");
