// greet: a single-command tool.
//
// Shows the smallest complete program: declare a tree with the value API,
// parse argv, answer `--help`, report parse errors, and read the typed result.
// The tree is checked at compile time; parsing and rendering allocate
// nothing.
//
//   greet --name Ada --times 2 --shout
import std;
import etcli;

namespace {

// --- the command tree ---------------------------------------------------------
// [declare]
constexpr auto tree = etcli::cmd({
    .name_    = "greet",
    .summary_ = "Print a greeting",
    .options_ = etcli::options(etcli::opt({.long_name_     = "--name",
                                           .short_name_    = 'n',
                                           .description_   = "Who to greet",
                                           .value_         = etcli::value_kind::text,
                                           .action_        = etcli::option_action::set,
                                           .default_value_ = "world"}),
                               etcli::opt({.long_name_     = "--times",
                                           .short_name_    = 't',
                                           .description_   = "How many times",
                                           .value_         = etcli::value_kind::signed_integer,
                                           .action_        = etcli::option_action::set,
                                           .default_value_ = "1"}),
                               etcli::opt({.long_name_ = "--shout", .description_ = "Use capital letters"})),
});

static_assert(etcli::valid(tree));
// [declare]

// Option indices, in declaration order. They are also the positions of the
// options' fields in the typed result.
constexpr std::size_t root       = 0;
constexpr std::size_t name_opt   = 0;
constexpr std::size_t times_opt  = 1;
constexpr std::size_t shout_opt  = 2;
constexpr int         exit_usage = 2;

// [help]
// Render help for one command into a fixed buffer and print it.
auto print_help(std::size_t command) -> int {
  std::array<char, 1024> page{};
  etcli::text_sink       sink{page};
  if (etcli::render_help(tree, command, sink).truncated_) {
    std::println(std::cerr, "greet: help text does not fit in {} bytes", page.size());
    return 1;
  }
  std::print("{}", sink.view());
  return 0;
}
// [help]

// [error]
// Render a parse error into a fixed buffer and print it to stderr.
auto print_error(etcli::parse_error const& error) -> int {
  std::array<char, 256> message{};
  etcli::text_sink      sink{message};
  etcli::render_parse_error(tree, error, sink);
  std::println(std::cerr, "greet: {}", sink.view());
  std::println(std::cerr, "Try 'greet --help'.");
  return exit_usage;
}
// [error]

} // namespace

auto main(int argc, char const* const* argv) -> int {
  // [parse]
  auto const arguments = etcli::borrowed_arguments::from_process(argc, argv);
  auto const state     = etcli::parse<tree>(arguments);

  // `--help` and `-h` are the parse's own: it stops there with a help outcome
  // (nothing after the token is read, so a later error does not hide it) and the
  // program renders the page.
  if (state.help_requested()) {
    return print_help(state.command_index());
  }
  if (state.failed()) {
    return print_error(state.error());
  }
  // [parse]

  // [values]
  // `result_from` applies every option's action, converts each value to its
  // declared kind and fills in the declared defaults. The result is a tuple of
  // the command's options in declaration order: a `std::string_view` for
  // `--name` and a `std::int64_t` for `--times`, whether or not they were given.
  etcli::result_storage<tree, root> storage{};
  auto const                        result = etcli::result_from<tree, root>(state, storage);
  if (!result) {
    // Only `--times` can fail to convert.
    std::println(std::cerr, "greet: --times needs a whole number");
    return exit_usage;
  }
  std::string_view const name  = std::get<name_opt>(*result);
  std::int64_t const     count = std::get<times_opt>(*result);
  bool const             shout = std::get<shout_opt>(*result);
  // [values]

  for (std::int64_t round = 0; round < count; ++round) {
    if (shout) {
      std::string loud{name};
      std::ranges::transform(loud, loud.begin(), [](char letter) {
        return letter >= 'a' && letter <= 'z' ? static_cast<char>(letter - 'a' + 'A') : letter;
      });
      std::println("HELLO, {}!", loud);
    } else {
      std::println("Hello, {}.", name);
    }
  }
  return 0;
}
