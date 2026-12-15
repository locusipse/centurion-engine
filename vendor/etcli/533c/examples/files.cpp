// files: a tool with subcommands.
//
// Shows a nested tree and most of the declaration vocabulary: command and
// option aliases, options inherited by subcommands, a count option (`-vvv`),
// a negatable option (`--no-color`), a repeatable option, a choice, a
// required option, a variadic positional, and a constraint group. The
// program only prints what it parsed; it touches no files.
//
// Command words and options may be written in any order before `--`, so
// `files -v copy --to out a.txt` and `files copy -v --to out a.txt` are the
// same command line. `--help` and `-h` belong to the parse, which stops there
// with a help outcome.
//
//   files copy -vv --to out a.txt b.txt
//   files ls --include '*.md' -i '*.txt' --sort size --json
import std;
import etcli;

namespace {

// --- the command tree ---------------------------------------------------------
// Commands are numbered in pre-order: the root is 0, then each subtree in
// declaration order. Options are numbered within the command that declares
// them.
constexpr std::size_t root_cmd = 0;
constexpr std::size_t copy_cmd = 1;
constexpr std::size_t list_cmd = 2;

constexpr std::size_t verbose_opt = 0; // on root, inherited
constexpr std::size_t color_opt   = 1; // on root, inherited
constexpr std::size_t to_opt      = 0; // on copy
constexpr std::size_t force_opt   = 1; // on copy
constexpr std::size_t include_opt = 0; // on list
constexpr std::size_t sort_opt    = 1; // on list
constexpr std::size_t json_opt    = 2; // on list
constexpr std::size_t text_opt    = 3; // on list

constexpr std::size_t source_pos = 0; // on copy

constexpr int exit_usage = 2;

// [tree]
constexpr auto tree = etcli::cmd({
    .name_        = "files",
    .summary_     = "Copy and list files",
    .options_     = etcli::options(etcli::opt({.long_name_   = "--verbose",
                                               .short_name_  = 'v',
                                               .description_ = "More output; repeat for more",
                                               .value_       = etcli::value_kind::boolean,
                                               .action_      = etcli::option_action::count}),
                                   etcli::opt({.long_name_   = "--color",
                                               .description_ = "Colour the output",
                                               .value_       = etcli::value_kind::boolean,
                                               .action_      = etcli::option_action::set_true,
                                               .negatable_   = true})),
    .subcommands_ = etcli::subcommands(
        etcli::cmd({
            .name_        = "copy",
            .summary_     = "Copy files into a directory",
            .aliases_     = etcli::command_aliases("cp"),
            .options_     = etcli::options(etcli::opt({.long_name_   = "--to",
                                                       .description_ = "Target directory",
                                                       .value_       = etcli::value_kind::text,
                                                       .action_      = etcli::option_action::set,
                                                       .required_    = true,
                                                       .completion_  = etcli::directory_completion()}),
                                           etcli::opt({.long_name_   = "--force",
                                                       .short_name_  = 'f',
                                                       .description_ = "Overwrite existing files",
                                                       .value_       = etcli::value_kind::boolean,
                                                       .action_      = etcli::option_action::set_true,
                                                       .aliases_     = etcli::option_aliases("--overwrite")})),
            .positionals_ = etcli::positionals(etcli::pos({.name_          = "source",
                                                           .description_   = "Files to copy",
                                                           .value_         = etcli::value_kind::text,
                                                           .required_      = true,
                                                           .maximum_count_ = 8,
                                                           .completion_    = etcli::file_completion()})),
        }),
        etcli::cmd({
            .name_        = "list",
            .summary_     = "List matching files",
            .aliases_     = etcli::command_aliases("ls"),
            .options_     = etcli::options(etcli::opt({.long_name_   = "--include",
                                                       .short_name_  = 'i',
                                                       .description_ = "Pattern to include; repeatable",
                                                       .value_       = etcli::value_kind::text,
                                                       .action_      = etcli::option_action::append}),
                                           etcli::opt({.long_name_   = "--sort",
                                                       .description_ = "Sort order",
                                                       .value_       = etcli::value_kind::choice,
                                                       .action_      = etcli::option_action::set,
                                                       .completion_  = etcli::choice_completion("name", "size")}),
                                           etcli::opt({.long_name_   = "--json",
                                                       .description_ = "Print JSON",
                                                       .value_       = etcli::value_kind::boolean,
                                                       .action_      = etcli::option_action::set_true}),
                                           etcli::opt({.long_name_   = "--text",
                                                       .description_ = "Print plain text",
                                                       .value_       = etcli::value_kind::boolean,
                                                       .action_      = etcli::option_action::set_true})),
            .constraints_ = etcli::constraints(etcli::constraint({.kind_    = etcli::constraint_kind::mutual_exclusion,
                                                                  .name_    = "format",
                                                                  .members_ = etcli::members("--json", "--text")})),
        })),
});

static_assert(etcli::valid(tree));
// [tree]

auto print_help(std::size_t command) -> int {
  std::array<char, 2048> page{};
  etcli::text_sink       sink{page};
  if (etcli::render_help(tree, command, sink).truncated_) {
    std::println(std::cerr, "files: help text does not fit in {} bytes", page.size());
    return 1;
  }
  std::print("{}", sink.view());
  return 0;
}

auto print_error(etcli::parse_error const& error) -> int {
  std::array<char, 256> message{};
  etcli::text_sink      sink{message};
  etcli::render_parse_error(tree, error, sink);
  std::println(std::cerr, "files: {}", sink.view());
  return exit_usage;
}

// The options every command inherits from the root.
struct globals {
  std::size_t verbosity_{};
  bool        color_{true};
};

template <typename State>
auto read_globals(State const& state) -> globals {
  globals result{};
  // [count]
  // An inherited option is read with the index of the command that declares
  // it (the root), whichever subcommand matched.
  result.verbosity_ = state.option_count(root_cmd, verbose_opt);
  // [count]

  // [negation]
  // `--color` sets true and `--no-color` sets false; the last one wins.
  auto const color = etcli::apply_option_action<tree, root_cmd, color_opt>(state.options().occurrences());
  if (color && color->present()) {
    result.color_ = color->value();
  }
  // [negation]
  return result;
}

template <typename State>
auto run_copy(State const& state, globals const& global) -> int {
  std::println("copy: to={} force={} verbosity={} color={}", state.option_value(copy_cmd, to_opt),
               state.option_present(copy_cmd, force_opt), global.verbosity_, global.color_);
  // [variadic]
  for (std::size_t index = 0; index < state.positional_count(source_pos); ++index) {
    std::println("  source: {}", state.positional_value(source_pos, index));
  }
  // [variadic]
  return 0;
}

template <typename State>
auto run_list(State const& state, globals const& global) -> int {
  // [append]
  // Repeated values are written into storage the caller owns.
  std::array<std::string_view, 8> include_storage{};
  auto const includes = etcli::apply_option_action<tree, list_cmd, include_opt>(state.options().occurrences(), include_storage);
  if (!includes) {
    std::println(std::cerr, "files: at most {} --include patterns", include_storage.size());
    return exit_usage;
  }
  // [append]

  // [choice]
  // The parse has already checked the value against the candidates (`--sort date`
  // never gets here), so converting it cannot fail; it yields the index of the
  // declared candidate.
  auto const sort = etcli::apply_option_action<tree, list_cmd, sort_opt>(state.options().occurrences());
  if (!sort) {
    return exit_usage;
  }
  constexpr auto const&  sort_choices = tree.nodes_[list_cmd].options_[sort_opt].completion_;
  std::string_view const order        = sort->present() ? etcli::choice_name(sort->value(), sort_choices) : "name";
  // [choice]

  // The "format" group allows at most one of --json and --text; the parser
  // has already rejected both together.
  std::string_view format = "text";
  if (state.option_present(list_cmd, json_opt)) {
    format = "json";
  } else if (state.option_present(list_cmd, text_opt)) {
    format = "text";
  }
  std::println("list: sort={} format={} verbosity={} color={}", order, format, global.verbosity_, global.color_);
  for (auto const pattern : includes->values()) {
    std::println("  include: {}", pattern);
  }
  return 0;
}

} // namespace

auto main(int argc, char const* const* argv) -> int {
  auto const arguments = etcli::borrowed_arguments::from_process(argc, argv);
  auto const state     = etcli::parse<tree>(arguments);

  // The parse stopped at `--help` or `-h`; the page is for the command selected
  // up to that token, so `files list --help` shows `list`.
  if (state.help_requested()) {
    return print_help(state.command_index());
  }
  if (state.failed()) {
    return print_error(state.error());
  }

  // [dispatch]
  // The program switches on the index of the matched command; `etcli.run`
  // does this with handlers. An alias selects the same index.
  auto const global = read_globals(state);
  switch (state.command_index()) {
  case copy_cmd:
    return run_copy(state, global);
  case list_cmd:
    return run_list(state, global);
  default:
    return print_help(root_cmd);
  }
  // [dispatch]
}
