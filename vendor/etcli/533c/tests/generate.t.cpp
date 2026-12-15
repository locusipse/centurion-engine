// @file generate.t.cpp
// @brief Unit tests for `etcli.generate`: whole outputs asserted at compile time,
// the constant forms, truncation, listing options, the packaging artifacts and
// the schema's JSON.
//
// The comparison with etcli-zig's output is in generate_golden.t.cpp; here the
// expected text is in the test, so a change to a generated file fails the build
// and is re-approved by editing it, as render.t.cpp does for help.
#include <catch2/catch_test_macros.hpp>

import std;
import etcli;
import etcli.generate;

namespace {

constexpr auto tree = etcli::cmd({
    .name_    = "tool",
    .summary_ = "Sample tool",
    .options_ =
        etcli::options(etcli::opt({.long_name_   = "--verbose",
                                   .short_name_  = 'v',
                                   .description_ = "Be loud",
                                   .value_       = etcli::value_kind::boolean,
                                   .action_      = etcli::option_action::set_true}),
                       etcli::opt({.long_name_   = "--mode",
                                   .description_ = "Run mode",
                                   .value_       = etcli::value_kind::choice,
                                   .action_      = etcli::option_action::set,
                                   .completion_  = etcli::choice_completion("fast", "slow")}),
                       etcli::opt({.long_name_   = "--old",
                                   .description_ = "Legacy",
                                   .value_       = etcli::value_kind::boolean,
                                   .action_      = etcli::option_action::set_true,
                                   .visibility_  = etcli::visibility::deprecated,
                                   .deprecation_ = etcli::deprecation{.replacement_ = "--mode", .message_ = "soon gone"}}),
                       etcli::opt({.long_name_   = "--secret",
                                   .description_ = "Hidden",
                                   .value_       = etcli::value_kind::boolean,
                                   .action_      = etcli::option_action::set_true,
                                   .visibility_  = etcli::visibility::hidden})),
    .subcommands_ = etcli::subcommands(
        etcli::cmd({
            .name_        = "copy",
            .summary_     = "Copy files",
            .options_     = etcli::options(etcli::opt({.long_name_   = "--force",
                                                       .short_name_  = 'f',
                                                       .description_ = "Overwrite",
                                                       .value_       = etcli::value_kind::boolean,
                                                       .action_      = etcli::option_action::set_true})),
            .positionals_ = etcli::positionals(
                etcli::pos(
                    {.name_ = "source", .description_ = "Input path", .value_ = etcli::value_kind::path, .required_ = true}),
                etcli::pos(
                    {.name_ = "dest", .description_ = "Output path", .value_ = etcli::value_kind::path, .required_ = false})),
        }),
        etcli::cmd({.name_        = "remote",
                    .summary_     = "Manage remotes",
                    .subcommands_ = etcli::subcommands(etcli::cmd({.name_ = "add", .summary_ = "Add a remote"}))}),
        etcli::cmd({.name_ = "debug", .summary_ = "Debug", .visibility_ = etcli::visibility::hidden})),
});

static_assert(etcli::valid(tree));

inline constexpr auto docs = etcli::docs<tree>(etcli::document<"copy">({
    .examples_ =
        etcli::examples(etcli::example({.title_ = "Basic", .command_ = "tool copy a b", .description_ = "Copies a to b."})),
    .exit_codes_ = etcli::exit_statuses(etcli::exit_status({.code_ = 0, .description_ = "Success."})),
}));

} // namespace

namespace {

constexpr auto mini = etcli::cmd({
    .name_    = "mini",
    .summary_ = "Mini \"tool\"",
    .options_ = etcli::options(etcli::opt({.long_name_     = "--level",
                                           .short_name_    = 'l',
                                           .description_   = "Verbosity\tlevel",
                                           .value_         = etcli::value_kind::signed_integer,
                                           .action_        = etcli::option_action::set,
                                           .default_value_ = "3",
                                           .environment_   = "MINI_LEVEL"})),
});

// A note with a backslash and two control characters, for the escapes.
inline constexpr auto mini_docs = etcli::docs<mini>(etcli::document<"">({
    .notes_   = etcli::lines("Back\\slash \x01 and \x1f"),
    .license_ = "MIT",
}));

inline constexpr etcli::completion_options with_hidden{.include_hidden_ = true};
inline constexpr etcli::completion_options without_deprecated{.include_deprecated_ = false};

// --- whole outputs, compared in a constant expression -------------------------

constexpr auto fish_script = etcli::completion_script<etcli::shell::fish, tree>();
static_assert(fish_script.view() == "# tool fish completion (auto-generated)\n"
                                    "\n"
                                    "function __fish_tool_path\n"
                                    "    set -l cmd (commandline -opc)\n"
                                    "    set -l path\n"
                                    "    set -l first 1\n"
                                    "    set -l skip_next 0\n"
                                    "    for word in $cmd[2..]\n"
                                    "        if test $skip_next -eq 1\n"
                                    "            set skip_next 0\n"
                                    "            continue\n"
                                    "        end\n"
                                    "        switch $word\n"
                                    "            case '--mode'\n"
                                    "                set skip_next 1\n"
                                    "                continue\n"
                                    "\n"
                                    "            case '-*'\n"
                                    "                continue\n"
                                    "        end\n"
                                    "        if test $first -eq 1\n"
                                    "            set path $word\n"
                                    "            set first 0\n"
                                    "        else\n"
                                    "            set path \"$path $word\"\n"
                                    "        end\n"
                                    "    end\n"
                                    "    test \"$path\" = \"$argv[1]\"\n"
                                    "end\n"
                                    "\n"
                                    "complete -c tool -n '__fish_tool_path \"\"' -f -a 'copy' -d 'Copy files'\n"
                                    "complete -c tool -n '__fish_tool_path \"\"' -f -a 'remote' -d 'Manage remotes'\n"
                                    "complete -c tool -n '__fish_tool_path \"\"' -f -l 'verbose' -s v -d 'Be loud'\n"
                                    "complete -c tool -n '__fish_tool_path \"\"' -f -l 'mode' -a 'fast slow' -d 'Run mode'\n"
                                    "complete -c tool -n '__fish_tool_path \"\"' -f -l 'old' -d 'Legacy'\n"
                                    "complete -c tool -n '__fish_tool_path \"copy\"' -f -l 'force' -s f -d 'Overwrite'\n"
                                    "complete -c tool -n '__fish_tool_path \"remote\"' -f -a 'add' -d 'Add a remote'\n");

// [man-page]
constexpr auto copy_page = etcli::man_page<tree, "copy", docs>();
static_assert(copy_page.view() == ".TH \"TOOL-COPY\" \"1\" \"1970-01-01\" \"\" \"\"\n"
                                  ".SH NAME\n"
                                  "tool-copy \\- Copy files\n"
                                  ".SH SYNOPSIS\n"
                                  ".B tool copy\n"
                                  ".RI \" [OPTIONS] <source> [dest]\"\n"
                                  ".SH DESCRIPTION\n"
                                  "Copy files\n"
                                  ".SH OPTIONS\n"
                                  ".TP\n"
                                  ".B \\-\\-verbose, \\-v\n"
                                  "type: bool\n"
                                  "Be loud\n"
                                  ".TP\n"
                                  ".B \\-\\-mode fast|slow\n"
                                  "type: choice, value: fast|slow\n"
                                  "Run mode\n"
                                  ".TP\n"
                                  ".B \\-\\-old\n"
                                  "type: bool\n"
                                  "Legacy\n"
                                  "Deprecated; use --mode; soon gone.\n"
                                  ".TP\n"
                                  ".B \\-\\-force, \\-f\n"
                                  "type: bool\n"
                                  "Overwrite\n"
                                  ".SH ARGUMENTS\n"
                                  ".TP\n"
                                  ".I source\n"
                                  "type: path\n"
                                  "Input path\n"
                                  ".TP\n"
                                  ".I dest\n"
                                  "type: path, optional\n"
                                  "Output path\n"
                                  ".SH EXAMPLES\n"
                                  ".SS Basic\n"
                                  ".TP\n"
                                  ".B tool copy a b\n"
                                  "Copies a to b.\n"
                                  ".SH EXIT STATUS\n"
                                  ".TP\n"
                                  ".B 0\n"
                                  "Success.\n");
// [man-page]

// Without a documentation table the page has no EXAMPLES or EXIT STATUS, and the
// root lists its commands.
constexpr auto root_page = etcli::man_page<tree, "">();
static_assert(root_page.view() == ".TH \"TOOL\" \"1\" \"1970-01-01\" \"\" \"\"\n"
                                  ".SH NAME\n"
                                  "tool \\- Sample tool\n"
                                  ".SH SYNOPSIS\n"
                                  ".B tool\n"
                                  ".RI \" [OPTIONS] <command>\"\n"
                                  ".SH DESCRIPTION\n"
                                  "Sample tool\n"
                                  ".SH COMMANDS\n"
                                  ".TP\n"
                                  ".B copy\n"
                                  "Copy files\n"
                                  ".TP\n"
                                  ".B remote\n"
                                  "Manage remotes\n"
                                  ".SH OPTIONS\n"
                                  ".TP\n"
                                  ".B \\-\\-verbose, \\-v\n"
                                  "type: bool\n"
                                  "Be loud\n"
                                  ".TP\n"
                                  ".B \\-\\-mode fast|slow\n"
                                  "type: choice, value: fast|slow\n"
                                  "Run mode\n"
                                  ".TP\n"
                                  ".B \\-\\-old\n"
                                  "type: bool\n"
                                  "Legacy\n"
                                  "Deprecated; use --mode; soon gone.\n");

constexpr auto mini_schema = etcli::schema_json<mini, mini_docs>();
static_assert(
    mini_schema.view() ==
    "{\"schemaVersion\":1,\"layout\":\"flat\",\"root\":\"mini\",\"commands\":[{\"name\":\"mini\",\"aliases\":[],\"hidden\":false,"
    "\"deprecated\":null,\"path\":[],\"command\":\"mini\",\"summary\":\"Mini \\\"tool\\\"\",\"description\":\"Mini "
    "\\\"tool\\\"\","
    "\"subcommands\":[],\"flags\":[{\"long\":\"--level\",\"aliases\":[],\"hidden\":false,\"deprecated\":null,\"short\":\"l\","
    "\"kind\":\"int\",\"choices\":[],\"list\":false,\"count\":false,\"required\":false,\"source\":\"local\",\"valueName\":\"N\","
    "\"default\":3,\"description\":\"Verbosity\\tlevel\",\"completion\":{\"kind\":\"none\",\"values\":[]},\"env\":\"MINI_LEVEL\","
    "\"envBehavior\":\"cli-run-fallback\"}],\"flagGroups\":[],\"positionals\":[],\"docs\":{\"examples\":[],\"exitCodes\":[],"
    "\"notes\":[\"Back\\\\slash \\u0001 and \\u001f\"],\"seeAlso\":[],\"files\":[],\"bugs\":[],\"authors\":[],\"homepage\":\"\","
    "\"license\":\"MIT\",\"copyright\":\"\",\"version\":\"\",\"sourceUrl\":\"\"}}]}");

} // namespace

TEST_CASE("a constant is exactly as long as its output", "[generate][constant]") {
  // The size is part of the type: `generated<N>` holds N characters, not a buffer
  // with room to spare.
  static_assert(fish_script.size() == fish_script.view().size());
  static_assert(std::same_as<std::remove_cvref_t<decltype(fish_script)>, etcli::generated<fish_script.size()>>);
  static_assert(std::string_view{fish_script} == fish_script.view());
  static_assert(fish_script == etcli::completion_script<etcli::shell::fish, tree>());
  static_assert(fish_script.view() != etcli::completion_script<etcli::shell::bash, tree>().view());
  CHECK(fish_script.size() > 0);
}

TEST_CASE("the runtime form and the constant form agree", "[generate][constant]") {
  // [sink]
  std::array<char, 8192> storage{};
  etcli::text_sink       sink{storage};
  auto const             result = etcli::completion_script<etcli::shell::fish>(tree, sink);
  CHECK_FALSE(result.truncated_);
  CHECK(result.size_ == fish_script.size());
  CHECK(sink.view() == fish_script.view());
  // [sink]

  std::array<char, 8192> page{};
  etcli::text_sink       page_sink{page};
  CHECK_FALSE(etcli::man_page(tree, 1, docs, page_sink).truncated_);
  CHECK(page_sink.view() == copy_page.view());
}

TEST_CASE("a sink too small reports truncation and the size the output needs", "[generate][truncation]") {
  // [truncation]
  std::array<char, 16> tiny{};
  etcli::text_sink     sink{tiny};
  auto const           result = etcli::completion_script<etcli::shell::fish>(tree, sink);
  CHECK(result.truncated_);
  CHECK(result.size_ == tiny.size());
  CHECK(result.required_ == fish_script.size());
  CHECK(sink.view() == fish_script.view().substr(0, tiny.size()));

  // An empty span measures: the same code path says how much room to make.
  etcli::text_sink measure{std::span<char>{}};
  CHECK(etcli::man_page(tree, 1, docs, measure).required_ == copy_page.size());
  // [truncation]
  etcli::text_sink measure_schema{std::span<char>{}};
  CHECK(etcli::schema_json(mini, mini_docs, measure_schema).required_ == mini_schema.size());
}

TEST_CASE("hidden and deprecated entries are listed only when asked", "[generate][listing]") {
  constexpr auto plain  = etcli::completion_script<etcli::shell::fish, tree>();
  constexpr auto hidden = etcli::completion_script<etcli::shell::fish, tree, with_hidden>();
  constexpr auto no_old = etcli::completion_script<etcli::shell::fish, tree, without_deprecated>();
  static_assert(plain.view().find("'secret'") == std::string_view::npos);
  static_assert(plain.view().find("'debug'") == std::string_view::npos);
  static_assert(plain.view().find("'old'") != std::string_view::npos);
  static_assert(hidden.view().find("'secret'") != std::string_view::npos);
  static_assert(hidden.view().find("'debug'") != std::string_view::npos);
  static_assert(no_old.view().find("'old'") == std::string_view::npos);
  static_assert(no_old.view().find("'verbose'") != std::string_view::npos);
  CHECK(hidden.size() > plain.size());
  CHECK(plain.size() > no_old.size());
}

TEST_CASE("man page names and the pages of a tree", "[generate][man]") {
  constexpr auto name = etcli::man_page_name<tree, "remote add">();
  static_assert(name.view() == "tool-remote-add");
  static_assert(etcli::man_page_name<tree, "">().view() == "tool");

  // The root and every visible descendant, depth first: `debug` is hidden.
  static_assert(etcli::man_page_count(tree) == 4);
  static_assert(etcli::man_page_command(tree, 0) == 0);
  static_assert(etcli::man_page_command(tree, 1) == 1);
  static_assert(etcli::man_page_command(tree, 2) == 2);
  static_assert(etcli::man_page_command(tree, 3) == 3);
  static_assert(etcli::man_page_command(tree, 4) == etcli::npos);
  static_assert(etcli::man_page_count(tree, {.include_hidden_ = true}) == 5);

  std::array<char, 64> buffer{};
  etcli::text_sink     sink{buffer};
  CHECK(etcli::man_page_name(tree, 3, sink).required_ == 15);
  CHECK(sink.view() == "tool-remote-add");

  // All the pages in one sink are the pages one by one.
  std::array<char, 16384> all{};
  etcli::text_sink        all_sink{all};
  auto const              total = etcli::man_pages(tree, docs, all_sink);
  CHECK_FALSE(total.truncated_);
  std::size_t expected = 0;
  for (std::size_t ordinal = 0; ordinal < etcli::man_page_count(tree); ++ordinal) {
    etcli::text_sink measure{std::span<char>{}};
    expected += etcli::man_page(tree, etcli::man_page_command(tree, ordinal), docs, measure).required_;
  }
  CHECK(total.required_ == expected);
  CHECK(all_sink.view().starts_with(root_page.view().substr(0, 40)));
}

TEST_CASE("a man section outside 1 to 9 writes nothing", "[generate][man]") {
  std::array<char, 64> buffer{};
  etcli::text_sink     sink{buffer};
  CHECK(etcli::man_page(tree, 0, etcli::no_docs, sink, {.section_ = 0}).required_ == 0);
  CHECK(etcli::man_page(tree, 0, etcli::no_docs, sink, {.section_ = 10}).required_ == 0);
  CHECK(etcli::man_page(tree, 99, etcli::no_docs, sink).required_ == 0);
  CHECK(sink.view().empty());
}

TEST_CASE("a documentation table finds what it holds", "[generate][docs]") {
  static_assert(docs.find(1) != nullptr);
  static_assert(docs.find(0) == nullptr);
  static_assert(docs.find(2) == nullptr);
  static_assert(etcli::no_docs.find(0) == nullptr);
  static_assert(docs.find(1)->examples_.count_ == 1);
  static_assert(docs.find(1)->exit_codes_.items_[0].code_ == 0);
  CHECK(docs.slots_.size() == 1);
}

namespace {

// A JSON recogniser: enough of RFC 8259 to say whether a string is one value.
struct json_reader {
  std::string_view text_;
  std::size_t      at_{0};

  auto skip() -> void {
    while (at_ < text_.size() && (text_[at_] == ' ' || text_[at_] == '\n' || text_[at_] == '\t' || text_[at_] == '\r')) {
      ++at_;
    }
  }
  auto eat(char c) -> bool {
    skip();
    if (at_ < text_.size() && text_[at_] == c) {
      ++at_;
      return true;
    }
    return false;
  }
  auto literal(std::string_view word) -> bool {
    skip();
    if (text_.substr(at_, word.size()) == word) {
      at_ += word.size();
      return true;
    }
    return false;
  }
  auto string() -> bool {
    if (!eat('"')) {
      return false;
    }
    while (at_ < text_.size()) {
      auto const c = static_cast<unsigned char>(text_[at_++]);
      if (c == '"') {
        return true;
      }
      if (c < 0x20) {
        return false; // a raw control character is not JSON
      }
      if (c == '\\') {
        if (at_ >= text_.size()) {
          return false;
        }
        auto const e = text_[at_++];
        if (e == 'u') {
          for (int digit = 0; digit < 4; ++digit) {
            if (at_ >= text_.size() || !std::isxdigit(static_cast<unsigned char>(text_[at_++]))) {
              return false;
            }
          }
        } else if (std::string_view{"\"\\/bfnrt"}.find(e) == std::string_view::npos) {
          return false;
        }
      }
    }
    return false;
  }
  auto number() -> bool {
    skip();
    auto const start = at_;
    if (at_ < text_.size() && text_[at_] == '-') {
      ++at_;
    }
    while (at_ < text_.size() && std::isdigit(static_cast<unsigned char>(text_[at_]))) {
      ++at_;
    }
    if (at_ < text_.size() && text_[at_] == '.') {
      ++at_;
      while (at_ < text_.size() && std::isdigit(static_cast<unsigned char>(text_[at_]))) {
        ++at_;
      }
    }
    return at_ > start;
  }
  auto value() -> bool {
    skip();
    if (at_ >= text_.size()) {
      return false;
    }
    switch (text_[at_]) {
    case '{':
      ++at_;
      if (eat('}')) {
        return true;
      }
      do {
        skip();
        if (!string() || !eat(':') || !value()) {
          return false;
        }
      } while (eat(','));
      return eat('}');
    case '[':
      ++at_;
      if (eat(']')) {
        return true;
      }
      do {
        if (!value()) {
          return false;
        }
      } while (eat(','));
      return eat(']');
    case '"':
      return string();
    case 't':
      return literal("true");
    case 'f':
      return literal("false");
    case 'n':
      return literal("null");
    default:
      return number();
    }
  }
  auto whole() -> bool {
    auto const ok = value();
    skip();
    return ok && at_ == text_.size();
  }
};

// A description holding every C0 control character but NUL, a quote and a backslash.
constexpr auto controls = [] {
  std::array<char, 34> text{};
  for (std::size_t index = 0; index < 31; ++index) {
    text[index] = static_cast<char>(index + 1);
  }
  text[31] = '"';
  text[32] = '\\';
  return text;
}();

constexpr etcli::capacities hostile_caps{.max_text_ = 48};
using hostile_cli = etcli::declaration_profile<hostile_caps>;

constexpr auto hostile = hostile_cli::cmd({
    .name_    = "tool",
    .summary_ = "Hostile",
    .options_ = hostile_cli::options(
        hostile_cli::opt({.long_name_   = "--text",
                          .description_ = etcli::fixed_string<hostile_caps.max_text_>{std::string_view{controls.data(), 33}},
                          .value_       = etcli::value_kind::text,
                          .action_      = etcli::option_action::set})),
});

static_assert(etcli::valid(hostile));

} // namespace

TEST_CASE("the schema is valid JSON with every control character escaped", "[generate][schema]") {
  std::array<char, 8192> storage{};
  for (auto const* known : {&mini_schema}) {
    CHECK(json_reader{known->view()}.whole());
  }
  CHECK(json_reader{etcli::schema_json<tree, docs>().view()}.whole());

  etcli::text_sink sink{storage};
  auto const       result = etcli::schema_json(hostile, etcli::no_docs, sink);
  REQUIRE_FALSE(result.truncated_);
  auto const text = sink.view();
  CHECK(json_reader{text}.whole());
  for (char const character : text) {
    CHECK(static_cast<unsigned char>(character) >= 0x20);
  }
  for (std::string_view const expected :
       {"\\u0001", "\\u0002", "\\u0007", "\\b", "\\t", "\\n", "\\u000b", "\\f", "\\r", "\\u000e", "\\u001f", "\\\"", "\\\\"}) {
    CHECK(text.find(expected) != std::string_view::npos);
  }
}

TEST_CASE("the schema's switches", "[generate][schema]") {
  static constexpr etcli::schema_options lean{.include_docs_ = false, .include_environment_ = false};
  static constexpr etcli::schema_options nested{.include_command_tree_ = true};
  constexpr auto                         plain = etcli::schema_json<mini, mini_docs, lean>();
  static_assert(plain.view().find("\"docs\"") == std::string_view::npos);
  static_assert(plain.view().find("\"env\"") == std::string_view::npos);
  static_assert(plain.view().find("Verbosity") == std::string_view::npos);
  constexpr auto tree_form = etcli::schema_json<mini, mini_docs, nested>();
  static_assert(tree_form.view().find("\"commandTree\":{") != std::string_view::npos);
  static_assert(tree_form.view().find("\"children\":[]") != std::string_view::npos);
  CHECK(json_reader{tree_form.view()}.whole());
  CHECK(json_reader{plain.view()}.whole());
}

TEST_CASE("artifacts carry names, hints and the generators' output", "[generate][artifacts]") {
  constexpr auto bash  = etcli::completion_artifact<etcli::shell::bash, tree>();
  constexpr auto zsh   = etcli::completion_artifact<etcli::shell::zsh, tree>();
  constexpr auto fish  = etcli::completion_artifact<etcli::shell::fish, tree>();
  constexpr auto json  = etcli::schema_artifact<tree, docs>();
  constexpr auto page  = etcli::man_page_artifact<tree, "remote add", docs>();
  constexpr auto pages = etcli::man_page_artifacts<tree, docs>();

  static_assert(bash.name_ == "tool.bash");
  static_assert(bash.destination_hint_ == "share/bash-completion/completions");
  static_assert(bash.category_ == etcli::artifact_category::bash_completion);
  static_assert(bash.data_ == etcli::completion_script<etcli::shell::bash, tree>().view());
  static_assert(zsh.name_ == "_tool");
  static_assert(zsh.destination_hint_ == "share/zsh/site-functions");
  static_assert(zsh.data_ == etcli::completion_script<etcli::shell::zsh, tree>().view());
  static_assert(fish.name_ == "tool.fish");
  static_assert(fish.destination_hint_ == "share/fish/vendor_completions.d");
  static_assert(fish.data_ == fish_script.view());
  static_assert(json.name_ == "tool.schema.json");
  static_assert(json.destination_hint_ == "share/doc/schemas");
  static_assert(json.category_ == etcli::artifact_category::schema_json);
  static_assert(json.data_ == etcli::schema_json<tree, docs>().view());
  static_assert(page.name_ == "tool-remote-add.1");
  static_assert(page.destination_hint_ == "share/man/man1");
  static_assert(page.category_ == etcli::artifact_category::man_page);
  static_assert(page.data_ == etcli::man_page<tree, "remote add", docs>().view());

  static_assert(pages.size() == 4);
  static_assert(pages[0].name_ == "tool.1");
  static_assert(pages[1].name_ == "tool-copy.1");
  static_assert(pages[1].data_ == copy_page.view());
  static_assert(pages[2].name_ == "tool-remote.1");
  static_assert(pages[3].name_ == "tool-remote-add.1");
  static_assert(pages[0].data_ == etcli::man_page<tree, "", docs>().view());

  static_assert(etcli::destination_hint(etcli::artifact_category::unknown).empty());
  static_assert(etcli::destination_hint(etcli::artifact_category::man_page) == "share/man/man1");
  CHECK(pages[0] == etcli::man_page_artifact<tree, "", docs>());
  CHECK(bash != zsh);
}
