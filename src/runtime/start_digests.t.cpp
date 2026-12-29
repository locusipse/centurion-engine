// Verifies what a host learns about a bundle run it is about to start: the content digest of the bundle and of every
// child it lists, also through them, and which of them is not installed.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.runtime;
import centurion.engine.store;
import centurion.engine.workflow;
import std;

#include "manifest_testing.hpp"

namespace {

namespace rt = centurion::engine::runtime;
namespace st = centurion::engine::store;

constexpr auto script = R"lua(return workflow.complete("{}"))lua";

// What the host's check was last told.
struct seen {
  std::string                    root_{};
  std::vector<rt::child_content> children_{};
  int                            asked_{};
  bool                           hold_{false};
};

class workspace {
  std::filesystem::path _path;

public:
  workspace()
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-digests-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }
  ~workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }
  workspace(workspace const&)                    = delete;
  auto operator=(workspace const&) -> workspace& = delete;

  [[nodiscard]] auto path() const -> std::filesystem::path const& {
    return _path;
  }

  auto write(std::string const& folder, std::string const& file, std::string_view text) const -> void {
    std::filesystem::create_directories((_path / folder / file).parent_path());
    std::ofstream(_path / folder / file) << text;
  }

  // A bundle folder named as the bundle, on a surface that loads modules.
  auto bundle(std::string const& name, std::string_view children = "[]", std::string_view code = script) const -> void {
    write(name, "bundle.json", centurion::engine::testing::manifest_text({.name_ = name, .children_ = children}));
    write(name, "main.lua", code);
  }
};

auto open(std::filesystem::path const& database, std::shared_ptr<seen> const& check) -> rt::runtime {
  auto options      = rt::runtime_options{};
  options.database_ = st::options{.path_ = database};
  if (check) {
    options.start_check_ =
        [check](rt::start_subject const& subject) -> std::expected<std::optional<rt::start_question>, std::string> {
      ++check->asked_;
      check->root_     = std::string{subject.content_sha256_};
      check->children_ = {subject.children_.begin(), subject.children_.end()};
      if (check->hold_) {
        return rt::start_question{.prompt_ = "May this run start?"};
      }
      return std::optional<rt::start_question>{};
    };
  }
  auto opened = rt::runtime::open(std::move(options));
  INFO((opened ? std::string_view{} : opened.error().message()));
  REQUIRE(opened.has_value());
  return std::move(*opened);
}

auto install(rt::runtime& host, workspace const& space, std::string const& folder, std::span<const rt::lua_module> modules = {})
    -> rt::installed_bundle_report {
  auto installed = rt::install_bundles(
      host.bundles(), space.path() / folder, [&host] { return host.new_identifier(); }, rt::utc_now(), modules);
  INFO((installed ? std::string_view{} : installed.error().message()));
  REQUIRE(installed.has_value());
  REQUIRE(installed->size() == 1U);
  return installed->front();
}

auto start(rt::runtime& host, std::string const& name, std::string const& key = "k") {
  return rt::start_bundle_run(host, rt::bundle_start{.name_ = name, .principal_ = "local", .request_key_ = key});
}

auto digest_of(std::filesystem::path const& folder) -> std::string {
  auto read = rt::read_bundle(folder);
  REQUIRE(read.has_value());
  return read->content_sha256_;
}

// One line a child: its name, and its digest or that it is missing.
auto listed(seen const& check) -> std::vector<std::string> {
  auto out = std::vector<std::string>{};
  for (auto const& child : check.children_) {
    out.push_back(std::format("{}@{} {}", child.name_, child.version_, child.installed_ ? child.content_sha256_ : "missing"));
  }
  return out;
}

} // namespace

TEST_CASE("a bundle's content digest tells every difference of its own files apart", "[runtime][bundle][digest]") {
  auto const module = [](std::string name, std::string source) {
    return st::definition_module{.name_ = std::move(name), .source_sha256_ = {}, .source_ = std::move(source)};
  };
  auto const base = rt::bundle_content_sha256("{}", "a", std::vector{module("m", "b")});
  CHECK(base.size() == 64U);
  CHECK(base == rt::bundle_content_sha256("{}", "a", std::vector{module("m", "b")}));
  CHECK(base != rt::bundle_content_sha256("{} ", "a", std::vector{module("m", "b")}));
  // The same bytes, split differently.
  CHECK(base != rt::bundle_content_sha256("{}a", "", std::vector{module("m", "b")}));
  CHECK(base != rt::bundle_content_sha256("{}", "am", std::vector{module("", "b")}));
  CHECK(base != rt::bundle_content_sha256("{}", "a", std::vector{module("mb", "")}));
  CHECK(rt::bundle_content_sha256("{}", "a", {}) != rt::bundle_content_sha256("{}", "a", std::vector{module("", "")}));
  CHECK(rt::bundle_content_sha256("{}", "a", std::vector{module("x", "1"), module("y", "2")}) ==
        rt::bundle_content_sha256("{}", "a", std::vector{module("y", "2"), module("x", "1")}));
}

TEST_CASE("a bundle's content digest does not change with the host's modules", "[runtime][bundle][digest]") {
  auto const space = workspace{};
  space.bundle("alone");
  space.write("alone", "lib/own.lua", "return 1");
  auto const expected = digest_of(space.path() / "alone");

  auto const older = std::vector<rt::lua_module>{{.name_ = "host.one", .source_ = "return 1"}};
  auto const newer =
      std::vector<rt::lua_module>{{.name_ = "host.one", .source_ = "return 2"}, {.name_ = "host.two", .source_ = "return 3"}};
  auto check    = std::make_shared<seen>();
  auto database = 0;
  for (auto const& modules : {std::vector<rt::lua_module>{}, older, newer}) {
    auto host = open(space.path() / std::format("{}.db", ++database), check);
    CHECK(install(host, space, "alone", modules).content_sha256_ == expected);
    REQUIRE(start(host, "alone").has_value());
    CHECK(check->root_ == expected);
    // Installing the same folder again changes nothing.
    CHECK(install(host, space, "alone", modules).reinstalled_);
  }

  space.write("alone", "lib/own.lua", "return 2");
  CHECK(digest_of(space.path() / "alone") != expected);
}

TEST_CASE("a start names every child the bundle lists, also through them", "[runtime][start][digest]") {
  auto const space = workspace{};
  // `top` lists a child that is not installed; `mid` and `leaf` list each other, and `mid` lists `top` again.
  space.bundle("top", R"(["mid@1","gone@1","top@1"])");
  space.bundle("mid", R"(["leaf@1","top@1"])");
  space.bundle("leaf", R"(["mid@1","deeper@7"])");
  auto       check = std::make_shared<seen>();
  auto       host  = open(space.path() / "engine.db", check);
  auto const top   = install(host, space, "top");
  auto const mid   = install(host, space, "mid");
  auto const leaf  = install(host, space, "leaf");

  REQUIRE(start(host, "top").has_value());
  CHECK(check->root_ == top.content_sha256_);
  CHECK(listed(*check) == std::vector<std::string>{"deeper@7 missing", "gone@1 missing",
                                                   std::format("leaf@1 {}", leaf.content_sha256_),
                                                   std::format("mid@1 {}", mid.content_sha256_)});

  // A retired child cannot run, so it counts as not installed.
  REQUIRE(host.bundles().retire("leaf", 1, rt::utc_now()).has_value());
  REQUIRE(start(host, "top", "k2").has_value());
  CHECK(listed(*check) ==
        std::vector<std::string>{"gone@1 missing", "leaf@1 missing", std::format("mid@1 {}", mid.content_sha256_)});
}

TEST_CASE("a held start is asked about with the digests of the moment", "[runtime][start][digest][held]") {
  auto const space = workspace{};
  space.bundle("top", R"(["late@1"])");
  space.bundle("late");
  auto       check = std::make_shared<seen>();
  auto       host  = open(space.path() / "engine.db", check);
  auto const top   = install(host, space, "top");
  check->hold_     = true;
  auto run         = start(host, "top");
  REQUIRE(run.has_value());
  CHECK(listed(*check) == std::vector<std::string>{"late@1 missing"});

  auto const late = install(host, space, "late");
  check->hold_    = false;
  check->root_.clear();
  REQUIRE(host.settle_start(run->id_, st::start_decision::admit, "local").has_value());
  CHECK(check->asked_ == 2);
  CHECK(check->root_ == top.content_sha256_);
  CHECK(listed(*check) == std::vector<std::string>{std::format("late@1 {}", late.content_sha256_)});
}

TEST_CASE("a start that lists too many children is refused", "[runtime][start][digest][limit]") {
  auto const space = workspace{};
  auto       list  = std::string{"["};
  for (std::size_t index = 0; index <= rt::max_listed_children; ++index) {
    list += std::format(R"({}"c{}@1")", index == 0 ? "" : ",", index);
  }
  space.bundle("wide", list + "]");
  auto check = std::make_shared<seen>();
  auto host  = open(space.path() / "engine.db", check);
  install(host, space, "wide");

  auto run = start(host, "wide");
  REQUIRE_FALSE(run.has_value());
  CHECK(run.error().message().starts_with("children_too_many\n"));
  CHECK(check->asked_ == 0);
}

TEST_CASE("a bundle installed before digests has none until a new version", "[runtime][bundle][digest][upgrade]") {
  auto const space = workspace{};
  space.bundle("old");
  space.write("old", "lib/own.lua", "return 1");
  space.bundle("plain");
  auto check = std::make_shared<seen>();
  auto host  = open(space.path() / "engine.db", check);

  // As an earlier engine stored them: nothing says which modules are the bundle's own.
  for (auto const* name : {"old", "plain"}) {
    auto read = rt::read_bundle(space.path() / name);
    REQUIRE(read.has_value());
    REQUIRE(host.bundles()
                .install(st::install_workflow_bundle_request{
                    .id_           = host.new_identifier(),
                    .identity_     = st::workflow_bundle_identity{.name_                  = read->name_,
                                                                  .version_               = read->version_,
                                                                  .input_contract_json_   = read->input_contract_json_,
                                                                  .input_contract_sha256_ = read->input_contract_sha256_,
                                                                  .authorized_principals_ = read->authorized_principals_,
                                                                  .grants_                = read->grants_,
                                                                  .pools_                 = read->pools_,
                                                                  .manifest_json_         = read->manifest_json_},
                    .definition_   = st::workflow_definition{.id_                    = host.new_identifier(),
                                                             .name_                  = read->name_,
                                                             .version_               = read->version_,
                                                             .source_                = read->source_,
                                                             .source_sha256_         = read->source_sha256_,
                                                             .lua_version_           = read->lua_version_,
                                                             .engine_version_        = read->engine_version_,
                                                             .capabilities_json_     = "{}",
                                                             .default_policy_json_   = "{}",
                                                             .origin_                = st::workflow_origin::file,
                                                             .created_by_session_id_ = std::nullopt,
                                                             .created_at_            = rt::utc_now(),
                                                             .modules_               = read->modules_},
                    .installed_at_ = rt::utc_now()})
                .has_value());
    REQUIRE(host.bundles().publish(read->name_, read->version_, rt::utc_now()).has_value());
    CHECK(install(host, space, name).reinstalled_);
  }

  // Without modules everything stored is the bundle's own.
  REQUIRE(start(host, "plain").has_value());
  CHECK(check->root_ == digest_of(space.path() / "plain"));
  REQUIRE(start(host, "old", "k2").has_value());
  CHECK(check->root_.empty());
}

TEST_CASE("a new host's modules leave an installed bundle as it is", "[runtime][bundle][digest][upgrade]") {
  auto const space = workspace{};
  space.bundle("alone", "[]", "local host = require(\"host.one\")\nreturn workflow.complete(host)");
  space.write("alone", "lib/own.lua", "return 1");
  auto const older = std::vector<rt::lua_module>{{.name_ = "host.one", .source_ = R"(return '{"by":"old"}')"}};
  auto const newer = std::vector<rt::lua_module>{{.name_ = "host.one", .source_ = R"(return '{"by":"new"}')"}};
  auto       check = std::make_shared<seen>();
  auto       host  = open(space.path() / "engine.db", check);
  auto const first = install(host, space, "alone", older);
  CHECK_FALSE(first.kept_host_modules_);
  auto open_run = start(host, "alone", "before");
  REQUIRE(open_run.has_value());

  auto const again = install(host, space, "alone", newer);
  CHECK(again.reinstalled_);
  CHECK(again.kept_host_modules_);
  CHECK(again.content_sha256_ == first.content_sha256_);

  // The run that was open and a new one both run the copy kept at the first install.
  auto later = start(host, "alone", "after");
  REQUIRE(later.has_value());
  REQUIRE(host.drain().has_value());
  for (auto const& id : {open_run->id_, later->id_}) {
    auto run = host.workflows().run(id);
    REQUIRE((run.has_value() && run->has_value()));
    INFO((**run).error_json_.value_or("no error"));
    CHECK((**run).result_json_.value_or("") == R"({"by":"old"})");
    CHECK(host.replay(id).value().verdict_ == centurion::engine::workflow::replay_verdict::consistent);
  }

  // A change of the bundle's own files under the same version is still refused.
  space.write("alone", "lib/own.lua", "return 2");
  auto changed = rt::install_bundles(
      host.bundles(), space.path() / "alone", [&host] { return host.new_identifier(); }, rt::utc_now(), newer);
  REQUIRE_FALSE(changed.has_value());
  CHECK(changed.error().code() == rt::error_code::conflict);
}

TEST_CASE("an installed bundle's digests can be read outside a start, and match its folder", "[runtime][bundle][digest]") {
  auto const space = workspace{};
  space.bundle("top", R"(["mid@1","gone@2"])");
  space.bundle("mid");
  auto host = open(space.path() / "engine.db", nullptr);
  // Installed under another name than its manifest says, as a host may.
  auto read = rt::read_bundle(space.path() / "top");
  REQUIRE(read.has_value());
  read->name_ = "mine/top";
  REQUIRE(rt::install_bundle(host.bundles(), *read, [&host] { return host.new_identifier(); }, rt::utc_now()).has_value());
  install(host, space, "mid");

  auto content = rt::read_installed_content(host, "mine/top", 1, "local");
  REQUIRE(content.has_value());
  CHECK(content->content_sha256_ == digest_of(space.path() / "top"));
  REQUIRE(content->children_.size() == 2U);
  CHECK(content->children_[0].name_ == "gone");
  CHECK_FALSE(content->children_[0].installed_);
  CHECK(content->children_[1].content_sha256_ == digest_of(space.path() / "mid"));

  CHECK(rt::read_installed_content(host, "mine/top", 2, "local").error().code() == rt::error_code::not_found);
  CHECK(rt::read_installed_content(host, "mine/top", 1, "stranger").error().code() == rt::error_code::not_found);
}

TEST_CASE("a start says which bundles keep another copy of the host's modules", "[runtime][start][digest]") {
  auto const space = workspace{};
  space.bundle("top", R"(["stale@1","fresh@1","gone@1"])");
  space.bundle("stale");
  space.bundle("fresh");
  auto const module    = rt::lua_module{.name_ = "host.one", .source_ = "return 1"};
  auto       kept      = std::map<std::string, bool>{};
  auto       options   = rt::runtime_options{};
  options.database_    = st::options{.path_ = space.path() / "engine.db"};
  options.lua_modules_ = {module};
  options.start_check_ =
      [&kept](rt::start_subject const& subject) -> std::expected<std::optional<rt::start_question>, std::string> {
    kept["top"] = subject.kept_host_modules_;
    for (auto const& child : subject.children_) {
      kept[child.name_] = child.kept_host_modules_;
    }
    return std::optional<rt::start_question>{};
  };
  auto host = rt::runtime::open(std::move(options));
  REQUIRE(host.has_value());
  // As a tool without the host's module installs them first.
  install(*host, space, "stale");
  install(*host, space, "top");
  CHECK(install(*host, space, "stale", host->lua_modules()).kept_host_modules_);
  install(*host, space, "fresh", host->lua_modules());

  REQUIRE(start(*host, "top").has_value());
  CHECK(kept == std::map<std::string, bool>{{"top", true}, {"stale", true}, {"fresh", false}, {"gone", false}});

  auto content = rt::read_installed_content(*host, "fresh", 1, "local");
  REQUIRE(content.has_value());
  CHECK_FALSE(content->kept_host_modules_);
  CHECK(rt::read_installed_content(*host, "stale", 1, "local").value().kept_host_modules_);
}

TEST_CASE("only 64 lowercase hexadecimal characters are a stored digest", "[runtime][bundle][digest]") {
  auto const read = [](std::string capabilities) {
    auto definition               = st::workflow_definition{};
    definition.source_            = "return 1";
    definition.capabilities_json_ = std::move(capabilities);
    return rt::installed_content_sha256(definition, "{}");
  };
  auto const good = std::string(64, 'a');
  CHECK(read(std::format(R"({{"content_sha256":"{}"}})", good)) == good);
  CHECK(read(R"({"content_sha256":"zz\u001b"})").empty());
  CHECK(read(std::format(R"({{"content_sha256":"{}"}})", std::string(63, 'a'))).empty());
  CHECK(read(std::format(R"({{"content_sha256":"{}"}})", std::string(64, 'A'))).empty());
  CHECK(read(R"({"content_sha256":7})").empty());
}
