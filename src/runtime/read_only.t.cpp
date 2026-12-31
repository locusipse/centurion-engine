// Verifies a runtime that opens its database for reading only: it changes no file, migrates and records nothing, refuses
// every call that writes, and answers queries, also beside a live writer.
#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>
#include <sys/stat.h>

import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.extension;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.engine.workflow;
import std;

#include "manifest_testing.hpp"

namespace {

namespace rt = centurion::engine::runtime;
namespace st = centurion::engine::store;
namespace fs = std::filesystem;

class workspace {
  fs::path _path;

public:
  workspace()
      : _path(fs::temp_directory_path() /
              std::format("centurion-read-only-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
    fs::create_directories(_path / "db");
  }
  ~workspace() {
    std::error_code ignored;
    fs::permissions(_path / "db", fs::perms::owner_all, fs::perm_options::add, ignored);
    fs::remove_all(_path, ignored);
  }
  workspace(workspace const&)                    = delete;
  auto operator=(workspace const&) -> workspace& = delete;

  [[nodiscard]] auto path() const -> fs::path const& {
    return _path;
  }
  [[nodiscard]] auto database() const -> fs::path {
    return _path / "db" / "engine.db";
  }
  [[nodiscard]] auto writer() const -> rt::runtime_options {
    return rt::runtime_options{.database_ = st::options{.path_ = database()}};
  }
  [[nodiscard]] auto reader() const -> rt::runtime_options {
    auto options       = writer();
    options.read_only_ = true;
    return options;
  }
};

auto open(rt::runtime_options options) -> rt::runtime {
  auto opened = rt::runtime::open(std::move(options));
  INFO((opened ? std::string_view{} : opened.error().message()));
  REQUIRE(opened.has_value());
  return std::move(*opened);
}

constexpr auto script = R"lua(return workflow.complete(workflow.input()))lua";

auto start(rt::runtime& host, std::string const& name = "echo") {
  return rt::start_script_run(host, rt::script_start{.source_ = script, .name_ = name, .principal_ = "local"});
}

auto started(rt::runtime& host, std::string const& name = "echo") -> std::string {
  auto run = start(host, name);
  INFO((run ? std::string_view{} : run.error().message()));
  REQUIRE(run.has_value());
  return run->id_;
}

// A database with one run that has not been evaluated, closed cleanly.
auto seeded(workspace const& space) -> std::string {
  auto host = open(space.writer());
  return started(host);
}

// Every file of the database's folder and its bytes, but for SQLite's shared memory, which every reader writes.
auto files(fs::path const& folder) -> std::map<std::string, std::string> {
  auto out = std::map<std::string, std::string>{};
  for (auto const& entry : fs::directory_iterator(folder)) {
    auto const name = entry.path().filename().string();
    if (name.ends_with("-shm")) {
      continue;
    }
    auto stream = std::ifstream(entry.path(), std::ios::binary);
    out[name]   = std::string{std::istreambuf_iterator<char>{stream}, std::istreambuf_iterator<char>{}};
  }
  return out;
}

// The database file's own bytes.
auto bytes(workspace const& space) -> std::string {
  return files(space.database().parent_path()).at("engine.db");
}

auto execute(fs::path const& database, std::string const& sql) -> void {
  sqlite3* connection = nullptr;
  REQUIRE(sqlite3_open(database.c_str(), &connection) == SQLITE_OK);
  CHECK(sqlite3_exec(connection, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
}

class done_handler final : public centurion::engine::extension::activity_handler {
public:
  auto execute(centurion::engine::async::task_scope& /*owned_work*/, centurion::engine::activity::activity_context /*context*/)
      -> centurion::engine::async::task<centurion::engine::activity::execution_result> override {
    co_return centurion::engine::activity::execution_result{
        .status_        = centurion::engine::activity::execution_status::succeeded,
        .result_json_   = R"({"ok":true})",
        .error_class_   = {},
        .error_message_ = {},
        .error_json_    = {},
        .retry_after_   = std::nullopt,
    };
  }
};

// The registry that serves `test.work@1`; declared before the runtime that uses it.
struct work_extension {
  centurion::engine::async::thread_executor               executor_;
  std::shared_ptr<centurion::engine::extension::registry> registry_{std::make_shared<centurion::engine::extension::registry>()};

  work_extension() {
    auto const digest     = std::string(64, 'a');
    auto const descriptor = centurion::engine::extension::activity_descriptor{.namespace_             = "test",
                                                                              .name_                  = "work",
                                                                              .contract_version_      = 1,
                                                                              .input_schema_digest_   = digest,
                                                                              .result_schema_digest_  = digest,
                                                                              .result_nullable_       = false,
                                                                              .effect_                = st::activity_effect::pure,
                                                                              .required_capabilities_ = {},
                                                                              .max_concurrent_attempts_ = 4};
    REQUIRE(registry_->register_extension(descriptor, [] { return std::make_unique<done_handler>(); }, executor_).has_value());
    REQUIRE(registry_->authorize(descriptor.qualified_name(), {}).has_value());
  }
};

constexpr auto calls_work = "return workflow.complete(workflow.activity('a', 'test.work@1', '{}'))\n";

} // namespace

TEST_CASE("a read-only open of a missing database creates nothing", "[runtime][read-only]") {
  auto const space  = workspace{};
  auto const opened = rt::runtime::open(space.reader());
  REQUIRE_FALSE(opened.has_value());
  CHECK(opened.error().code() == rt::error_code::open);
  CHECK(fs::is_empty(space.database().parent_path()));

  auto options             = space.reader();
  options.database_.path_  = ":memory:";
  auto const memory_opened = rt::runtime::open(std::move(options));
  REQUIRE_FALSE(memory_opened.has_value());
  CHECK(memory_opened.error().code() == rt::error_code::open);
}

TEST_CASE("a read-only open changes no byte and records neither contracts nor pools", "[runtime][read-only]") {
  auto const space = workspace{};
  auto const run   = seeded(space);
  auto const work  = work_extension{};
  auto const was   = bytes(space);
  {
    auto options        = space.reader();
    options.extensions_ = work.registry_;
    options.pools_      = std::vector<st::pool_definition>{{.name_ = "build", .capacity_ = 2}};
    auto host           = open(std::move(options));

    auto found = host.workflows().run(run);
    REQUIRE(found.has_value());
    CHECK(found->has_value());
    auto pools = host.pools().definitions();
    REQUIRE(pools.has_value());
    CHECK(pools->empty());
    CHECK(std::ranges::contains(host.contract_names(), "test.work@1"));
  }
  CHECK(bytes(space) == was);
  auto const after = files(space.database().parent_path());
  if (after.contains("engine.db-wal")) {
    CHECK(after.at("engine.db-wal").empty());
  }
}

TEST_CASE("the store's own option opens the runtime read-only", "[runtime][read-only]") {
  auto const space = workspace{};
  seeded(space);
  auto options                 = space.writer();
  options.database_.read_only_ = true;
  auto       host              = open(std::move(options));
  auto const refused           = start(host);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code() == rt::error_code::read_only);
}

TEST_CASE("a read-only open refuses an older schema and migrates nothing", "[runtime][read-only]") {
  auto const space = workspace{};
  seeded(space);
  {
    auto connection = st::database::open(st::options{.path_ = space.database(), .create_ = false});
    REQUIRE(connection.has_value());
    auto migrations = st::engine_migrations();
    REQUIRE(migrations.has_value());
    auto reverted = migrations->revert(*connection);
    REQUIRE(reverted.has_value());
    REQUIRE(reverted->has_value());
  }
  // The writer that made the database left its daemon lock file; a reader takes none and makes none.
  fs::remove(space.database().string() + ".serve.lock");
  auto const was    = bytes(space);
  auto const opened = rt::runtime::open(space.reader());
  REQUIRE_FALSE(opened.has_value());
  CHECK(opened.error().code() == rt::error_code::schema_older);
  CHECK(bytes(space) == was);
  CHECK_FALSE(fs::exists(space.database().string() + ".serve.lock"));
}

TEST_CASE("a read-only open calls a database with no schema an older one", "[runtime][read-only]") {
  auto const space = workspace{};
  execute(space.database(), "CREATE TABLE other (a)");
  auto const was    = bytes(space);
  auto const opened = rt::runtime::open(space.reader());
  REQUIRE_FALSE(opened.has_value());
  CHECK(opened.error().code() == rt::error_code::schema_older);
  CHECK(bytes(space) == was);
}

TEST_CASE("a read-only open refuses a newer schema as a writable one does", "[runtime][read-only]") {
  auto const space = workspace{};
  seeded(space);
  execute(space.database(), "INSERT INTO _engine_migrations (version, description, success, checksum, execution_time) "
                            "VALUES (9999, 'later', 1, x'00', 0)");
  auto const was      = bytes(space);
  auto const reader   = rt::runtime::open(space.reader());
  auto const writable = rt::runtime::open(space.writer());
  REQUIRE_FALSE(reader.has_value());
  REQUIRE_FALSE(writable.has_value());
  CHECK(reader.error().code() == rt::error_code::open);
  CHECK(std::string{reader.error().message()} == std::string{writable.error().message()});
  CHECK(bytes(space) == was);
}

TEST_CASE("a read-only runtime refuses every call that writes", "[runtime][read-only]") {
  auto const space = workspace{};
  auto const run   = seeded(space);
  auto const was   = bytes(space);
  {
    auto       host    = open(space.reader());
    auto const refused = [](auto const& result) {
      REQUIRE_FALSE(result.has_value());
      INFO(result.error().message());
      CHECK(result.error().code() == rt::error_code::read_only);
    };
    refused(start(host));
    refused(rt::start_bundle_run(host, rt::bundle_start{.name_ = "none", .principal_ = "local", .request_key_ = "k"}));
    refused(host.start());
    refused(host.recover());
    refused(host.drain());
    refused(host.run_until_settled(run, std::chrono::seconds{1}));
    refused(host.signal(rt::signal_send{.run_id_ = run, .name_ = "go", .payload_json_ = "{}", .principal_ = "local"}));
    refused(host.settle_start(run, st::start_decision::admit, "local", "k"));

    auto const cancelled = host.controls().control(st::run_control_request{
        .operation_               = st::run_control_operation::cancel,
        .lineage_ref_             = std::nullopt,
        .run_id_                  = run,
        .expected_event_sequence_ = 1,
        .correlation_id_          = run,
        .reason_                  = "stop",
        .requested_at_            = rt::utc_now(),
        .request_                 = {.scope_ = "local", .key_ = "cancel", .operation_digest_ = std::string(64, 'b')},
        .event_factory_ = [](std::string_view, std::string_view, std::optional<std::string_view>, std::uint64_t, std::uint64_t)
            -> std::expected<st::run_control_event_values, st::error> { return st::run_control_event_values{}; },
    });
    REQUIRE_FALSE(cancelled.has_value());
    CHECK(cancelled.error().code() == st::error_code::read_only);

    auto const pruned = host.effects().prune(rt::utc_now());
    REQUIRE_FALSE(pruned.has_value());
    CHECK(pruned.error().code() == st::error_code::read_only);

    auto const configured =
        host.pools().configure(std::vector<st::pool_definition>{{.name_ = "a", .capacity_ = 1}}, rt::utc_now());
    REQUIRE_FALSE(configured.has_value());
    CHECK(configured.error().code() == st::error_code::read_only);

    auto const fired = host.activities().fire_due_timers(rt::utc_now());
    REQUIRE_FALSE(fired.has_value());
    CHECK(fired.error().code() == st::error_code::read_only);
  }
  CHECK(bytes(space) == was);
}

TEST_CASE("a read-only runtime reads what a live writer adds", "[runtime][read-only]") {
  auto const space  = workspace{};
  auto       writer = open(space.writer());
  auto const first  = started(writer, "first");
  REQUIRE(fs::file_size(space.database().string() + "-wal") > 0U);

  auto       reader = open(space.reader());
  auto const sees   = [&reader](std::string const& id) {
    auto found = reader.workflows().run(id);
    REQUIRE(found.has_value());
    return found->has_value();
  };
  CHECK(sees(first));
  auto const second = started(writer, "second");
  CHECK(sees(second));
  CHECK(writer.drain().has_value());
}

TEST_CASE("a read-only open reads a write-ahead log no writer folded in and leaves it", "[runtime][read-only]") {
  auto const space = workspace{};
  auto const copy  = workspace{};
  auto       run   = std::string{};
  {
    auto writer = open(space.writer());
    run         = started(writer);
    // What a writer that was killed leaves: the database and its log, with no shared memory.
    fs::copy_file(space.database(), copy.database());
    fs::copy_file(space.database().string() + "-wal", copy.database().string() + "-wal");
  }
  auto const was = files(copy.database().parent_path());
  {
    auto host  = open(copy.reader());
    auto found = host.workflows().run(run);
    REQUIRE(found.has_value());
    CHECK(found->has_value());
  }
  CHECK(files(copy.database().parent_path()) == was);
}

TEST_CASE("a read-only open in a folder it may not write needs the files SQLite would make there", "[runtime][read-only]") {
  auto const space  = workspace{};
  auto const folder = space.database().parent_path();

  SECTION("closed cleanly, with no log and no shared memory, the open fails") {
    seeded(space);
    REQUIRE_FALSE(fs::exists(space.database().string() + "-shm"));
    fs::permissions(folder, fs::perms::owner_write, fs::perm_options::remove);
    auto const opened = rt::runtime::open(space.reader());
    REQUIRE_FALSE(opened.has_value());
    CHECK(opened.error().code() == rt::error_code::open);
  }
  SECTION("beside a writer's log and shared memory, it reads") {
    auto       writer = open(space.writer());
    auto const run    = started(writer);
    fs::permissions(folder, fs::perms::owner_write, fs::perm_options::remove);
    auto host  = open(space.reader());
    auto found = host.workflows().run(run);
    REQUIRE(found.has_value());
    CHECK(found->has_value());
    fs::permissions(folder, fs::perms::owner_write, fs::perm_options::add);
  }
}

TEST_CASE("a read-only runtime checks a script against a contract that was never recorded", "[runtime][read-only]") {
  auto const space = workspace{};
  seeded(space);
  auto const work = work_extension{};
  auto const was  = bytes(space);
  {
    auto options        = space.reader();
    options.extensions_ = work.registry_;
    auto host           = open(std::move(options));
    for (auto const* version : {"lua-5.5-v4", "lua-5.5-v15"}) {
      auto checked = rt::check_script(host, calls_work, version, "{}");
      INFO(version);
      REQUIRE(checked.has_value());
      INFO(checked->error_json_.value_or(""));
      CHECK(checked->status_ == centurion::engine::workflow::evaluation_status::schedule_activity);
    }
  }
  CHECK(bytes(space) == was);
}

TEST_CASE("a read-only runtime replays a run", "[runtime][read-only]") {
  auto const space = workspace{};
  auto const work  = work_extension{};
  auto       run   = std::string{};
  {
    auto options        = space.writer();
    options.extensions_ = work.registry_;
    auto writer         = open(std::move(options));
    auto made           = rt::start_script_run(
        writer, rt::script_start{.source_ = calls_work, .name_ = "work", .engine_version_ = "lua-5.5-v4", .principal_ = "local"});
    REQUIRE(made.has_value());
    run = made->id_;
    REQUIRE(writer.run_until_settled(run, std::chrono::seconds{30}).has_value());
  }
  auto const was = bytes(space);
  {
    auto options        = space.reader();
    options.extensions_ = work.registry_;
    auto host           = open(std::move(options));
    auto replayed       = host.replay(run);
    INFO((replayed ? std::string_view{} : replayed.error().message()));
    REQUIRE(replayed.has_value());
    CHECK(replayed->verdict_ == centurion::engine::workflow::replay_verdict::consistent);
  }
  CHECK(bytes(space) == was);
}

TEST_CASE("migrating a database opened for reading only is refused before any lock", "[runtime][read-only]") {
  auto const space = workspace{};
  SECTION("an empty file") {
    execute(space.database(), "CREATE TABLE other (a)");
  }
  SECTION("an older schema") {
    seeded(space);
    auto connection = st::database::open(st::options{.path_ = space.database(), .create_ = false});
    REQUIRE(connection.has_value());
    auto migrations = st::engine_migrations();
    REQUIRE(migrations.has_value());
    REQUIRE(migrations->revert(*connection).has_value());
  }
  SECTION("this program's schema") {
    seeded(space);
  }
  auto const lock = fs::path{space.database().string() + ".serve.lock"};
  fs::remove(lock);
  auto const was        = bytes(space);
  auto       connection = st::database::open(st::options{.path_ = space.database(), .read_only_ = true});
  REQUIRE(connection.has_value());
  auto const migrated = st::migrate(*connection);
  REQUIRE_FALSE(migrated.has_value());
  CHECK(migrated.error().code() == st::error_code::read_only);
  CHECK_FALSE(fs::exists(lock));
  auto migrations = st::engine_migrations();
  REQUIRE(migrations.has_value());
  auto const run = migrations->run(*connection);
  REQUIRE_FALSE(run.has_value());
  CHECK(run.error().code() == st::error_code::read_only);
  auto const reverted = migrations->revert(*connection);
  REQUIRE_FALSE(reverted.has_value());
  CHECK(reverted.error().code() == st::error_code::read_only);
  CHECK(bytes(space) == was);
}
