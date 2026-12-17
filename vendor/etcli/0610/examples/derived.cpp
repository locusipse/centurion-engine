// derived: a command tree derived from a plain struct.
//
// The struct says which arguments the command takes; `cmd_from` turns it into
// the same tree the value API would build. Member names become option names:
// the trailing `_` is dropped and inner underscores become hyphens, so
// `dry_run_` is `--dry-run`.
//
// Until the compiler supports reflection, each struct needs one
// `etcli::describe` specialization that lists its fields. That block is the
// only part that goes away when reflection arrives.
//
//   derived --dry-run notes.txt backup/notes.txt
import std;
import etcli;

// [spec]
struct copy_options {
  bool             verbose_{};
  bool             dry_run_{};
  std::string_view source_{};
  std::string_view destination_{};
};

namespace etcli {
template <>
struct describe<copy_options> {
  static constexpr std::array<field_info, 4> fields{{
      {.name_ = "verbose_", .index_ = 0, .value_ = value_kind_of<bool>()},
      {.name_ = "dry_run_", .index_ = 1, .value_ = value_kind_of<bool>()},
      {.name_     = "source_",
       .index_    = 2,
       .value_    = value_kind_of<std::string_view>(),
       .role_     = field_role::positional,
       .required_ = true},
      {.name_     = "destination_",
       .index_    = 3,
       .value_    = value_kind_of<std::string_view>(),
       .role_     = field_role::positional,
       .required_ = true},
  }};
};
} // namespace etcli

constexpr auto tree = etcli::cmd_from<copy_options>("derived", "Copy one file");
static_assert(etcli::valid(tree));
// [spec]

namespace {

// Options and positionals are numbered separately, each in field order.
constexpr std::size_t root            = 0;
constexpr std::size_t verbose_opt     = 0;
constexpr std::size_t dry_run_opt     = 1;
constexpr std::size_t source_pos      = 0;
constexpr std::size_t destination_pos = 1;
constexpr int         exit_usage      = 2;

// [fill]
// Fill the struct from the parse by hand. The library does not do this yet
// (docs/parity.md); when it does, this function goes away.
template <typename State>
auto to_options(State const& state) -> copy_options {
  return {
      .verbose_     = state.option_present(root, verbose_opt),
      .dry_run_     = state.option_present(root, dry_run_opt),
      .source_      = state.positional_value(source_pos),
      .destination_ = state.positional_value(destination_pos),
  };
}
// [fill]

} // namespace

auto main(int argc, char const* const* argv) -> int {
  auto const arguments = etcli::borrowed_arguments::from_process(argc, argv);
  auto const state     = etcli::parse<tree>(arguments);

  if (state.help_requested()) {
    std::array<char, 1024> page{};
    etcli::text_sink       sink{page};
    etcli::render_help(tree, state.command_index(), sink);
    std::print("{}", sink.view());
    return 0;
  }
  if (state.failed()) {
    std::array<char, 256> message{};
    etcli::text_sink      sink{message};
    etcli::render_parse_error(tree, state.error(), sink);
    std::println(std::cerr, "derived: {}", sink.view());
    return exit_usage;
  }

  copy_options const options = to_options(state);
  std::println("{} {} -> {} (verbose={})", options.dry_run_ ? "would copy" : "copying", options.source_, options.destination_,
               options.verbose_);
  return 0;
}
