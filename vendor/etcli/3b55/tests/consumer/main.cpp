// Standing proof that the INSTALLED etcli package is usable: this file is
// built by a project that knows nothing about etcli's source tree, finds it
// via find_package(etcli), imports all three modules (`etcli`, `etcli.run` and `etcli.generate`), and
// drives the library the way it is meant to be driven — declare a struct,
// derive a command tree from it, parse argv against it, then run a program
// with `etcli.run` and its `stdio_writer`.
//
// Deliberately uses the DERIVED path rather than the value API. Both are
// supported, but the derived path is the one that spans the most machinery in
// one line (introspect -> derive -> declaration -> validation -> parse), so a
// packaging regression anywhere in that chain shows up here.
// `stdout` and `stderr` are macros, which `import std;` cannot carry; a program
// that wants them includes <cstdio>, before the imports.
#include <cstdio>

import std;
import etcli;
import etcli.run;
import etcli.generate;

// --- a caller's command struct --------------------------------------------
struct tool_options {
  bool             verbose_{};
  std::string_view output_{};
  bool             dry_run_{};
};

// --- the ADR 0003 seam, specialized from a consumer TU --------------------
//
// This is the part that disappears when reflection lands: `describe` will have
// a default definition derived from std::meta::members_of, and a consumer will
// write the struct above and nothing else.
namespace etcli {
template <>
struct describe<tool_options> {
  static constexpr std::array<field_info, 3> fields{{
      {.name_ = "verbose_", .index_ = 0, .value_ = value_kind_of<bool>()},
      {.name_ = "output_", .index_ = 1, .value_ = value_kind_of<std::string_view>()},
      {.name_ = "dry_run_", .index_ = 2, .value_ = value_kind_of<bool>()},
  }};
};
} // namespace etcli

static_assert(etcli::field_count<tool_options>() == 3);
static_assert(etcli::description_is_well_formed<tool_options>());

// --- the tree, derived rather than written --------------------------------
// The summary is kept under the default 32-character text capacity
// (`capacities::max_text_`). A longer one is stored truncated, `overflowed()`
// reports it, and `valid()` below rejects the tree at compile time — which is
// exactly the intended behavior, and worth knowing before it looks like a
// derivation bug.
constexpr auto tree = etcli::cmd_from<tool_options>("tool", "Consumer fixture");

// A derived tree is subject to the same consteval validation as any other.
static_assert(etcli::valid(tree));

auto main() -> int {
  std::array<std::string_view, 2> tokens{"--verbose", "--output=out.bin"};
  auto const                      arguments = etcli::borrowed_arguments::from_arguments(tokens);
  auto const                      state     = etcli::parse<tree>(arguments);

  if (state.failed()) {
    // Diagnostics render into caller storage, like everything else here.
    std::array<char, 256> message{};
    etcli::text_sink      sink{message};
    etcli::render_parse_error(tree, state.error(), sink);
    std::println("consumer: {}", sink.view());
    return 1;
  }
  if (!state.option_present(0, 0) || state.option_value(0, 1) != "out.bin") {
    std::println("consumer: unexpected option state");
    return 1;
  }
  if (state.option_present(0, 2)) {
    std::println("consumer: --dry-run should be absent");
    return 1;
  }

  // Help rendering, measured first so the buffer is exactly the size the page
  // needs — no allocation, and the measurement comes from the same code path
  // that produces the text.
  etcli::text_sink measure{std::span<char>{}};
  auto const       needed = etcli::render_help(tree, 0, measure).required_;

  std::array<char, 512> page{};
  if (needed > page.size()) {
    std::println("consumer: help needs {} bytes, buffer holds {}", needed, page.size());
    return 1;
  }
  etcli::text_sink help{page};
  if (etcli::render_help(tree, 0, help).truncated_) {
    std::println("consumer: help truncated despite measuring first");
    return 1;
  }

  std::println("etcli {} — installed package parses a derived tree: verbose={} output={} dry-run={}", etcli::version(),
               state.option_present(0, 0), state.option_value(0, 1), state.option_present(0, 2));
  std::print("{}", help.view());

  // The second module: run the same tree through `etcli.run`, writing through
  // a writer over stdout, and report that its exit code and handler agree.
  std::size_t calls   = 0;
  auto const  handler = [&calls](etcli::invocation<tree, 0> const& call) -> etcli::handler_result {
    calls += std::get<0>(call.result()) ? 1U : 0U;
    return {};
  };
  auto const          table = etcli::handlers<tree>(etcli::on<"">(handler));
  etcli::stdio_writer standard_out{stdout};
  etcli::stdio_writer standard_error{stderr};
  auto const code = etcli::run(tree, table, arguments, etcli::run_options{.stdout_ = standard_out, .stderr_ = standard_error});
  if (code != 0 || calls != 1) {
    std::println("consumer: etcli.run returned {} with {} handler call(s)", code, calls);
    return 1;
  }
  std::println("etcli.run answered: exit code {}, handler called {} time", code, calls);

  // The third module: write a completion script and the schema of the same tree
  // into sinks, as constants and into caller storage, and check they agree.
  constexpr auto         script = etcli::completion_script<etcli::shell::bash, tree>();
  std::array<char, 8192> storage{};
  etcli::text_sink       script_sink{storage};
  auto const             written = etcli::completion_script<etcli::shell::bash>(tree, script_sink);
  if (written.truncated_ || script_sink.view() != script.view() || script.view().empty()) {
    std::println("consumer: the completion script does not match its constant");
    return 1;
  }
  constexpr auto schema = etcli::schema_json<tree>();
  if (!schema.view().starts_with("{\"schemaVersion\":1,")) {
    std::println("consumer: the schema does not start as it must");
    return 1;
  }
  std::println("etcli.generate wrote: {} bytes of bash completion, {} bytes of schema", script.size(), schema.size());
  return 0;
}
