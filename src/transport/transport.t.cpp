// The daemon transport: the lock, the handshake, the read operations, principal isolation and following.
#include <catch2/catch_test_macros.hpp>

#include <poll.h>
#include <sqlite3.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

import std;

#include "../runtime/manifest_testing.hpp"
import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.crypto;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.engine.telemetry;
import centurion.engine.transport;
import centurion.engine.wire;

namespace {

namespace rt        = centurion::engine::runtime;
namespace store     = centurion::engine::store;
namespace transport = centurion::engine::transport;
namespace wire      = centurion::engine::wire;
namespace json      = centurion::engine::json;
namespace extension = centurion::engine::extension;
namespace activity  = centurion::engine::activity;
namespace async     = centurion::engine::async;
namespace crypto    = centurion::engine::crypto;

using namespace std::chrono_literals;

// A short directory: socket paths are limited to 103 bytes.
struct scratch {
  std::filesystem::path path_;
  scratch() {
    auto pattern = std::string{"/tmp/cet-XXXXXX"};
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    path_ = pattern;
  }
  scratch(scratch const&)                    = delete;
  auto operator=(scratch const&) -> scratch& = delete;
  ~scratch() {
    auto ignored = std::error_code{};
    std::filesystem::remove_all(path_, ignored);
  }
  [[nodiscard]] auto database() const -> std::filesystem::path {
    return path_ / "engine.db";
  }
};

// A blocking test client over the wire module.
class client {
  int                _descriptor{-1};
  wire::frame_reader _reader{};

public:
  explicit client(std::filesystem::path const& socket) {
    _descriptor = ::socket(AF_UNIX, SOCK_STREAM, 0);
    REQUIRE(_descriptor >= 0);
    auto address       = ::sockaddr_un{};
    address.sun_family = AF_UNIX;
    std::ranges::copy(socket.string(), address.sun_path);
    REQUIRE(::connect(_descriptor, reinterpret_cast<::sockaddr const*>(&address), sizeof address) == 0);
  }
  client(client const&)                    = delete;
  auto operator=(client const&) -> client& = delete;
  ~client() {
    ::close(_descriptor);
  }

  auto send_raw(std::string_view body) -> void {
    auto frame = wire::encode_frame(body);
    REQUIRE(frame.has_value());
    REQUIRE(::send(_descriptor, frame->data(), frame->size(), 0) == static_cast<::ssize_t>(frame->size()));
  }

  auto send(wire::client_message const& message) -> void {
    auto body = wire::encode(message);
    REQUIRE(body.has_value());
    send_raw(*body);
  }

  // The next message, or none when the server closed the connection or nothing came in time.
  auto next(std::chrono::milliseconds wait = 10s) -> std::optional<wire::server_message> {
    auto const deadline = std::chrono::steady_clock::now() + wait;
    while (true) {
      auto body = _reader.next();
      REQUIRE(body.has_value());
      if (*body) {
        auto message = wire::parse_server_message(**body);
        REQUIRE(message.has_value());
        return std::move(*message);
      }
      auto const left =
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
      if (left <= 0) {
        return std::nullopt;
      }
      auto ready = ::pollfd{.fd = _descriptor, .events = POLLIN, .revents = 0};
      if (::poll(&ready, 1, static_cast<int>(left)) <= 0) {
        return std::nullopt;
      }
      auto       buffer = std::array<char, 4096>{};
      auto const read   = ::read(_descriptor, buffer.data(), buffer.size());
      if (read <= 0) {
        return std::nullopt;
      }
      _reader.feed(std::string_view{buffer.data(), static_cast<std::size_t>(read)});
    }
  }

  auto hello(std::string scope = "test") -> wire::welcome {
    send(wire::hello{.protocols_ = {1}, .client_ = "transport-test", .scope_ = std::move(scope)});
    auto answer = next();
    REQUIRE(answer.has_value());
    REQUIRE(std::holds_alternative<wire::welcome>(*answer));
    return std::get<wire::welcome>(*answer);
  }

  // Sends a request and returns its response.
  auto call(std::uint64_t id, std::string op, std::string args = "{}") -> wire::response {
    send(wire::request{.id_ = id, .op_ = std::move(op), .args_json_ = std::move(args)});
    auto answer = next();
    REQUIRE(answer.has_value());
    REQUIRE(std::holds_alternative<wire::response>(*answer));
    auto response = std::get<wire::response>(*answer);
    CHECK(response.id_ == id);
    return response;
  }
};

auto principal(std::string_view scope) -> std::string {
  return std::string{scope}; // the daemon's own uid is principals by scope
}

// A daemon over a file database: the lock, a started runtime and a server.
struct served_daemon {
  scratch                               space_{};
  std::optional<transport::daemon_lock> lock_{};
  std::optional<rt::runtime>            host_{};
  std::optional<transport::server>      server_{};
  // Acts as another process would: its own connection to the same file, never the daemon's.
  std::optional<rt::runtime> caller_{};

  // @p before runs once the daemon's runtime has started and before its server does, so a daemon that retires when
  // idle starts with the work it is given there.
  explicit served_daemon(transport::serve_options options = {}, std::shared_ptr<extension::registry> extensions = {},
                         std::function<void(served_daemon&)> const& before = {}, bool takes_slot_code = false) {
    auto locked = transport::daemon_lock::acquire(space_.database());
    REQUIRE(locked.has_value());
    lock_.emplace(std::move(*locked));
    auto opened = rt::runtime::open(rt::runtime_options{
        .database_ = {.path_ = space_.database()}, .extensions_ = extensions, .accepts_slot_code_ = takes_slot_code});
    REQUIRE(opened.has_value());
    host_.emplace(std::move(*opened));
    REQUIRE(host_->recover().has_value());
    REQUIRE(host_->start().has_value());
    // The caller only starts runs and reads; it never starts a scheduler, so it never claims.
    auto other = rt::runtime::open(rt::runtime_options{.database_ = {.path_ = space_.database()}, .extensions_ = extensions});
    REQUIRE(other.has_value());
    caller_.emplace(std::move(*other));
    if (before) {
      before(*this);
    }
    auto started = transport::server::start(*host_, *lock_, std::move(options));
    REQUIRE(started.has_value());
    server_.emplace(std::move(*started));
  }
  served_daemon(served_daemon const&)                    = delete;
  auto operator=(served_daemon const&) -> served_daemon& = delete;
  ~served_daemon() {
    caller_.reset();
    server_.reset();
    if (host_) {
      static_cast<void>(host_->stop());
    }
  }

  auto start(std::string source, std::string owner) -> std::string {
    auto run = rt::start_script_run(*caller_, rt::script_start{.source_         = std::move(source),
                                                               .name_           = "script",
                                                               .engine_version_ = "lua-5.5-v9",
                                                               .input_json_     = "{}",
                                                               .principal_      = std::move(owner),
                                                               .auto_resume_    = true,
                                                               .budget_         = {}});
    REQUIRE(run.has_value());
    return run->id_;
  }

  auto wait_until(std::string_view run_id, store::run_status status) -> void {
    auto const deadline = std::chrono::steady_clock::now() + 10s;
    while (std::chrono::steady_clock::now() < deadline) {
      auto store_run = caller_->workflows().run(run_id);
      if (store_run && *store_run && (*store_run)->status_ == status) {
        return;
      }
      std::this_thread::sleep_for(10ms);
    }
    FAIL("the run did not reach the status in time");
  }
};

constexpr auto waits_for_signal = R"lua(
return workflow.complete(workflow.receive("go", "go"))
)lua";

auto field(std::string const& text, std::string_view pointer) -> std::string {
  auto document = json::document::parse(text);
  REQUIRE(document.has_value());
  auto found = document->at_pointer(pointer);
  REQUIRE(found.has_value());
  auto minified = json::minify(*found);
  REQUIRE(minified.has_value());
  return *minified;
}

} // namespace

TEST_CASE("the daemon lock is exclusive, names its holder, and is released with it", "[transport][lock]") {
  auto const space = scratch{};
  CHECK_FALSE(transport::served_by(space.database()).has_value());
  {
    auto held = transport::daemon_lock::acquire(space.database());
    REQUIRE(held.has_value());
    CHECK(transport::served_by(space.database()) == ::getpid());
    auto second = transport::daemon_lock::acquire(space.database());
    REQUIRE_FALSE(second.has_value());
    CHECK(second.error().code() == transport::error_code::conflict);
    CHECK(second.error().message() == std::format("database is served by pid {}", ::getpid()));
  }
  CHECK_FALSE(transport::served_by(space.database()).has_value());
  CHECK(transport::daemon_lock::acquire(space.database()).has_value());
}

TEST_CASE("the socket is owner-only, replaces a stale one, and goes away on stop", "[transport][socket]") {
  auto       served = served_daemon{};
  auto const socket = transport::socket_path(served.space_.database());
  CHECK(served.server_->socket() == socket);
  struct ::stat status{};
  REQUIRE(::stat(socket.c_str(), &status) == 0);
  CHECK((status.st_mode & 0777) == 0600);
  served.server_->stop();
  CHECK_FALSE(std::filesystem::exists(socket));

  // A socket file left behind by a daemon that is gone is replaced by the next lock holder.
  auto const stale   = ::socket(AF_UNIX, SOCK_STREAM, 0);
  auto       address = ::sockaddr_un{};
  address.sun_family = AF_UNIX;
  std::ranges::copy(socket.string(), address.sun_path);
  REQUIRE(::bind(stale, reinterpret_cast<::sockaddr const*>(&address), sizeof address) == 0);
  ::close(stale);
  REQUIRE(std::filesystem::is_socket(socket));
  auto restarted = transport::server::start(*served.host_, *served.lock_, {});
  REQUIRE(restarted.has_value());
  auto connected = client{socket};
  CHECK(connected.hello().principal_ == principal("test"));
}

TEST_CASE("a server refuses a runtime that opened its database for reading only", "[transport][socket][read-only]") {
  auto const space    = scratch{};
  auto const database = space.database();
  auto const options  = rt::runtime_options{.database_ = store::options{.path_ = database}};
  REQUIRE(rt::runtime::open(options).has_value());
  // In rollback-journal mode a connection that may write sets the journal mode, which changes the file.
  sqlite3* connection = nullptr;
  REQUIRE(sqlite3_open(database.c_str(), &connection) == SQLITE_OK);
  CHECK(sqlite3_exec(connection, "PRAGMA journal_mode = DELETE", nullptr, nullptr, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
  auto const bytes = [&database] {
    auto stream = std::ifstream(database, std::ios::binary);
    return std::string{std::istreambuf_iterator<char>{stream}, std::istreambuf_iterator<char>{}};
  };
  auto const was     = bytes();
  auto       reading = options;
  reading.read_only_ = true;
  auto host          = rt::runtime::open(std::move(reading));
  REQUIRE(host.has_value());
  auto locked = transport::daemon_lock::acquire(database);
  REQUIRE(locked.has_value());
  {
    auto started = transport::server::start(*host, *locked, {.read_only_ = true});
    REQUIRE_FALSE(started.has_value());
    CHECK(started.error().code() == transport::error_code::invalid);
  }
  CHECK(bytes() == was);
}

TEST_CASE("a server whose scheduler cannot go on retires", "[transport][socket][scheduler]") {
  auto const space                       = scratch{};
  auto       options                     = rt::runtime_options{.database_ = store::options{.path_ = space.database()}};
  options.scheduling_.fallback_interval_ = 20ms;
  auto host                              = rt::runtime::open(std::move(options));
  REQUIRE(host.has_value());
  auto locked = transport::daemon_lock::acquire(space.database());
  REQUIRE(locked.has_value());
  REQUIRE(host->start().has_value());
  auto started = transport::server::start(*host, *locked, {});
  REQUIRE(started.has_value());
  CHECK_FALSE(started->wait_retiring(300ms));

  sqlite3* connection = nullptr;
  REQUIRE(sqlite3_open(space.database().c_str(), &connection) == SQLITE_OK);
  sqlite3_busy_timeout(connection, 5000);
  CHECK(sqlite3_exec(connection, "ALTER TABLE durable_timers RENAME TO gone", nullptr, nullptr, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);

  CHECK(started->wait_retiring(10s));
  CHECK_FALSE(host->stop().has_value());
}

TEST_CASE("a server notices the failure of a scheduler started after it", "[transport][socket][scheduler]") {
  auto const space                       = scratch{};
  auto       options                     = rt::runtime_options{.database_ = store::options{.path_ = space.database()}};
  options.scheduling_.fallback_interval_ = 20ms;
  auto host                              = rt::runtime::open(std::move(options));
  REQUIRE(host.has_value());
  auto locked = transport::daemon_lock::acquire(space.database());
  REQUIRE(locked.has_value());
  auto started = transport::server::start(*host, *locked, {});
  REQUIRE(started.has_value());
  REQUIRE(host->start().has_value());
  // Longer than the server's longest wait between two looks.
  CHECK_FALSE(started->wait_retiring(1500ms));

  sqlite3* connection = nullptr;
  REQUIRE(sqlite3_open(space.database().c_str(), &connection) == SQLITE_OK);
  sqlite3_busy_timeout(connection, 5000);
  CHECK(sqlite3_exec(connection, "ALTER TABLE durable_timers RENAME TO gone", nullptr, nullptr, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);

  CHECK(started->wait_retiring(10s));
  CHECK_FALSE(host->stop().has_value());
}

TEST_CASE("a read-only socket serves scoped queries and refuses writes", "[transport][socket]") {
  auto       served = served_daemon{transport::serve_options{.read_only_ = true}};
  auto const id     = served.start(waits_for_signal, "owner");
  served.wait_until(id, store::run_status::waiting_signal);
  auto const args  = std::format(R"({{"run_id":"{}"}})", id);
  auto       owner = client{served.server_->socket()};
  CHECK(owner.hello("owner").ops_ == std::vector<std::string>{"bundle.list", "bundle.get", "run.get", "run.list", "run.follow",
                                                              "interaction.list", "activity.pending", "run.effects",
                                                              "daemon.status", "pool.list"});
  CHECK(owner.call(1, "run.get", args).outcome_.has_value());
  auto request = std::uint64_t{2};
  for (auto const* op :
       {"run.start_bundle", "run.start_script", "run.pause", "run.resume", "run.cancel", "run.signal", "interaction.answer",
        "worker.register", "activity.complete", "daemon.stop", "daemon.hold", "daemon.release"}) {
    auto response = owner.call(request++, op, args);
    REQUIRE_FALSE(response.outcome_.has_value());
    CHECK(response.outcome_.error().code_ == wire::status::unsupported);
  }
  auto other = client{served.server_->socket()};
  other.hello("other");
  auto hidden = other.call(1, "run.get", args);
  REQUIRE_FALSE(hidden.outcome_.has_value());
  CHECK(hidden.outcome_.error().code_ == wire::status::not_found);
  CHECK(field(owner.call(request, "run.get", args).outcome_.value(), "/run/status") == R"("waiting_signal")");
}

TEST_CASE("bundle inspection reads frozen source only while the version is visible", "[transport][socket]") {
  auto served = served_daemon{transport::serve_options{.read_only_ = true}};
  auto dir    = served.space_.path_ / "bundle";
  std::filesystem::create_directory(dir);
  std::ofstream(dir / "bundle.json") << [] {
    auto text = centurion::engine::testing::manifest_text(
        {.name_ = "inspect", .engine_version_ = "lua-5.5-v10", .principals_ = R"(["owner"])"});
    text.replace(text.find("main.lua"), 8, "entry.lua");
    return text;
  }();
  std::ofstream(dir / "entry.lua") << "return workflow.complete('{}')";
  std::ofstream(dir / "helper.lua") << "return 42";
  auto& host = *served.caller_;
  REQUIRE(rt::install_bundles(host.bundles(), dir, [&host] { return host.new_identifier(); }, rt::utc_now()).has_value());
  std::filesystem::remove_all(dir);
  auto owner = client{served.server_->socket()};
  owner.hello("owner");
  constexpr auto selector = R"({"name":"inspect","version":1})";
  auto           entry    = owner.call(1, "bundle.get", selector);
  REQUIRE(entry.outcome_.has_value());
  CHECK(field(*entry.outcome_, "/source") == R"lua("return workflow.complete('{}')")lua");
  CHECK(field(*entry.outcome_, "/manifest/purpose") == R"("A test workflow.")");
  CHECK(field(*entry.outcome_, "/manifest/schema_version") == "2");
  auto listed = owner.call(4, "bundle.list");
  REQUIRE(listed.outcome_.has_value());
  CHECK(field(*listed.outcome_, "/bundles/0/purpose") == R"("A test workflow.")");
  auto module = owner.call(2, "bundle.get", R"({"name":"inspect","version":1,"module":"helper"})");
  REQUIRE(module.outcome_.has_value());
  CHECK(field(*module.outcome_, "/source") == R"("return 42")");
  auto other = client{served.server_->socket()};
  other.hello("other");
  auto hidden = other.call(1, "bundle.get", selector);
  REQUIRE_FALSE(hidden.outcome_.has_value());
  CHECK(hidden.outcome_.error().code_ == wire::status::not_found);
  REQUIRE(host.bundles().retire("inspect", 1, rt::utc_now()).has_value());
  auto retired = owner.call(3, "bundle.get", selector);
  REQUIRE_FALSE(retired.outcome_.has_value());
  CHECK(retired.outcome_.error().code_ == wire::status::not_found);
}

TEST_CASE("a bundle installed without a manifest is listed and read with none", "[transport][socket]") {
  auto served = served_daemon{transport::serve_options{.read_only_ = true}};
  auto dir    = served.space_.path_ / "bundle";
  std::filesystem::create_directory(dir);
  std::ofstream(dir / "bundle.json") << centurion::engine::testing::manifest_text(
      {.name_ = "old", .principals_ = R"(["owner"])"});
  std::ofstream(dir / "main.lua") << "return workflow.complete('{}')";
  auto& host = *served.caller_;
  REQUIRE(rt::install_bundles(host.bundles(), dir, [&host] { return host.new_identifier(); }, rt::utc_now()).has_value());
  // Back to the schema before manifests and forward again, as a database from before them was upgraded.
  auto const migrations = store::engine_migrations();
  REQUIRE(migrations.has_value());
  // Slots (16) and held starts (15) lie over the manifests (14).
  REQUIRE(migrations->revert(host.database()).value() == std::optional<std::int64_t>{16});
  REQUIRE(migrations->revert(host.database()).value() == std::optional<std::int64_t>{15});
  REQUIRE(migrations->revert(host.database()).value() == std::optional<std::int64_t>{14});
  REQUIRE(store::migrate(host.database()).has_value());
  auto owner = client{served.server_->socket()};
  owner.hello("owner");
  auto entry = owner.call(1, "bundle.get", R"({"name":"old","version":1})");
  REQUIRE(entry.outcome_.has_value());
  CHECK(field(*entry.outcome_, "/manifest") == "null");
  auto listed = owner.call(2, "bundle.list");
  REQUIRE(listed.outcome_.has_value());
  CHECK(field(*listed.outcome_, "/bundles/0/purpose") == "null");
}

TEST_CASE("starting an earlier bundle over the socket names manifest_form", "[transport][socket]") {
  auto served = served_daemon{};
  auto dir    = served.space_.path_ / "bundle";
  std::filesystem::create_directory(dir);
  std::ofstream(dir / "bundle.json") << centurion::engine::testing::manifest_text(
      {.name_ = "old", .principals_ = R"(["owner"])"});
  std::ofstream(dir / "main.lua") << "return workflow.complete('{}')";
  auto& host = *served.caller_;
  REQUIRE(rt::install_bundles(host.bundles(), dir, [&host] { return host.new_identifier(); }, rt::utc_now()).has_value());
  auto const migrations = store::engine_migrations();
  REQUIRE(migrations.has_value());
  // Slots (16) and held starts (15) lie over the manifests (14).
  REQUIRE(migrations->revert(host.database()).value() == std::optional<std::int64_t>{16});
  REQUIRE(migrations->revert(host.database()).value() == std::optional<std::int64_t>{15});
  REQUIRE(migrations->revert(host.database()).value() == std::optional<std::int64_t>{14});
  REQUIRE(store::migrate(host.database()).has_value());
  auto owner = client{served.server_->socket()};
  owner.hello("owner");
  auto refused = owner.call(1, "run.start_bundle", R"({"bundle":"old","request_key":"k"})");
  REQUIRE_FALSE(refused.outcome_.has_value());
  CHECK(refused.outcome_.error().code_ == wire::status::invalid);
  CHECK(field(refused.outcome_.error().details_json_, "/reason") == R"("manifest_form")");
  CHECK(refused.outcome_.error().message_.starts_with("bundle old@1 is in the earlier form."));
}

TEST_CASE("a socket path that is too long is refused, naming --socket", "[transport][socket]") {
  auto served     = served_daemon{};
  auto options    = transport::serve_options{};
  options.socket_ = served.space_.path_ / std::string(120, 's');
  auto refused    = transport::server::start(*served.host_, *served.lock_, options);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code() == transport::error_code::invalid);
  CHECK(refused.error().message().contains("--socket"));
}

TEST_CASE("the handshake answers welcome, or an error and a close", "[transport][handshake]") {
  auto       served = served_daemon{};
  auto const socket = served.server_->socket();

  auto       greeted = client{socket};
  auto const welcome = greeted.hello("app");
  CHECK(welcome.protocol_ == 1);
  CHECK(welcome.principal_ == principal("app"));
  CHECK(welcome.ops_ ==
        std::vector<std::string>{"bundle.list",   "bundle.get",       "run.start_bundle",   "run.start_script", "run.get",
                                 "run.list",      "run.follow",       "run.pause",          "run.resume",       "run.cancel",
                                 "run.signal",    "interaction.list", "interaction.answer", "activity.pending", "run.effects",
                                 "daemon.status", "daemon.stop",      "daemon.hold",        "daemon.release",   "pool.list",
                                 "pool.acquire",  "pool.status",      "pool.release"});
  CHECK(welcome.limits_.max_frame_bytes_ == wire::default_max_frame_bytes);
  // The daemon names itself and digests the contracts it serves, here none.
  CHECK(welcome.server_ == std::format("centurion-engine {}", welcome.engine_));
  CHECK(welcome.contracts_ == crypto::sha256_hex(""));

  auto future = client{socket};
  future.send(wire::hello{.protocols_ = {7}, .client_ = "later", .scope_ = "default"});
  auto refused = future.next();
  REQUIRE(refused.has_value());
  auto const& error = std::get<wire::connection_error>(*refused);
  CHECK(error.failure_.code_ == wire::status::unsupported_protocol);
  CHECK(error.supported_ == std::vector<std::uint32_t>{1});
  CHECK_FALSE(future.next(2s).has_value());

  auto rude = client{socket};
  rude.send(wire::request{.id_ = 1, .op_ = "run.list", .args_json_ = "{}"});
  auto closed = rude.next();
  REQUIRE(closed.has_value());
  CHECK(std::get<wire::connection_error>(*closed).failure_.code_ == wire::status::protocol);
  CHECK_FALSE(rude.next(2s).has_value());

  auto garbled = client{socket};
  garbled.send_raw("not json");
  auto broken = garbled.next();
  REQUIRE(broken.has_value());
  CHECK(std::get<wire::connection_error>(*broken).failure_.code_ == wire::status::protocol);
}

TEST_CASE("a principal lists and gets only the runs it owns", "[transport][principal]") {
  auto       served = served_daemon{};
  auto const mine   = served.start(waits_for_signal, principal("alice"));
  auto const yours  = served.start(waits_for_signal, principal("bob"));
  served.wait_until(mine, store::run_status::waiting_signal);
  served.wait_until(yours, store::run_status::waiting_signal);

  auto alice = client{served.server_->socket()};
  alice.hello("alice");
  auto listed = alice.call(1, "run.list");
  REQUIRE(listed.outcome_.has_value());
  CHECK(field(*listed.outcome_, "/runs/0/id") == std::format("\"{}\"", mine));
  CHECK(field(*listed.outcome_, "/runs/0/status") == "\"waiting_signal\"");
  CHECK(field(*listed.outcome_, "/next") == "null");
  CHECK_FALSE(json::document::parse(*listed.outcome_)->at_pointer("/runs/1").has_value());

  auto got = alice.call(2, "run.get", std::format(R"({{"run_id":"{}"}})", mine));
  REQUIRE(got.outcome_.has_value());
  CHECK(field(*got.outcome_, "/run/id") == std::format("\"{}\"", mine));
  CHECK(field(*got.outcome_, "/activities") == "[]");

  // Another principal's run is as unknown as a run that doesn't exist.
  for (auto const& id : {yours, std::string{"01a248f8-b455-7ae6-9b02-f01a5a8a1e7d"}}) {
    auto hidden = alice.call(3, "run.get", std::format(R"({{"run_id":"{}"}})", id));
    REQUIRE_FALSE(hidden.outcome_.has_value());
    CHECK(hidden.outcome_.error().code_ == wire::status::not_found);
  }
  auto pending = alice.call(4, "activity.pending", std::format(R"({{"run_id":"{}"}})", yours));
  REQUIRE_FALSE(pending.outcome_.has_value());
  CHECK(pending.outcome_.error().code_ == wire::status::not_found);

  // A run's effect log, under the same rule.
  auto effects = alice.call(5, "run.effects", std::format(R"({{"run_id":"{}"}})", mine));
  REQUIRE(effects.outcome_.has_value());
  CHECK(field(*effects.outcome_, "/calls") == "[]");
  auto theirs = alice.call(6, "run.effects", std::format(R"({{"run_id":"{}"}})", yours));
  REQUIRE_FALSE(theirs.outcome_.has_value());
  CHECK(theirs.outcome_.error().code_ == wire::status::not_found);

  auto carol = client{served.server_->socket()};
  carol.hello("carol");
  auto empty = carol.call(1, "run.list", R"({"status":"all"})");
  REQUIRE(empty.outcome_.has_value());
  CHECK(field(*empty.outcome_, "/runs") == "[]");
}

TEST_CASE("run.list filters by status and pages with a cursor", "[transport][list]") {
  auto       served = served_daemon{};
  auto const owner  = principal("pager");
  auto       ids    = std::vector<std::string>{};
  for (auto index = 0; index < 3; ++index) {
    ids.push_back(served.start(waits_for_signal, owner));
  }
  auto const done = served.start(R"lua(return workflow.complete('{"done":true}'))lua", owner);
  served.wait_until(done, store::run_status::completed);
  for (auto const& id : ids) {
    served.wait_until(id, store::run_status::waiting_signal);
  }

  auto pager = client{served.server_->socket()};
  pager.hello("pager");
  auto const count = [](std::string const& result) {
    auto document = json::document::parse(result);
    REQUIRE(document.has_value());
    return document->at_pointer("/runs")->get_array()->size();
  };
  CHECK(count(*pager.call(1, "run.list").outcome_) == 4);
  CHECK(count(*pager.call(2, "run.list", R"({"status":"live"})").outcome_) == 3);
  CHECK(count(*pager.call(3, "run.list", R"({"status":"completed"})").outcome_) == 1);

  auto first = pager.call(4, "run.list", R"({"limit":2})");
  REQUIRE(first.outcome_.has_value());
  CHECK(count(*first.outcome_) == 2);
  auto const cursor = field(*first.outcome_, "/next");
  REQUIRE(cursor != "null");
  auto second = pager.call(5, "run.list", std::format(R"({{"limit":2,"after":{}}})", cursor));
  REQUIRE(second.outcome_.has_value());
  CHECK(count(*second.outcome_) == 2);
  CHECK(field(*second.outcome_, "/runs/1/id") == std::format("\"{}\"", ids.front()));
}

TEST_CASE("operations refuse unknown ops, unknown args and bad values as invalid", "[transport][args]") {
  auto served = served_daemon{};
  auto caller = client{served.server_->socket()};
  caller.hello();
  for (auto const& [op, args] : std::vector<std::pair<std::string, std::string>>{
           {"run.teleport", "{}"},
           {"run.list", R"({"stauts":"live"})"},
           {"run.list", R"({"status":"sleepy"})"},
           {"run.list", R"({"limit":0})"},
           {"run.list", R"({"limit":"ten"})"},
           {"run.get", "{}"},
           {"run.follow", R"({"run_id":""})"},
       }) {
    INFO(op << " " << args);
    auto refused = caller.call(9, op, args);
    REQUIRE_FALSE(refused.outcome_.has_value());
    CHECK(refused.outcome_.error().code_ == wire::status::invalid);
  }
}

TEST_CASE("run.follow replays, pushes new events as they commit, and ends terminal with the cursor", "[transport][follow]") {
  auto       served = served_daemon{};
  auto const owner  = principal("follower");
  auto const run    = served.start(waits_for_signal, owner);
  served.wait_until(run, store::run_status::waiting_signal);

  auto follower = client{served.server_->socket()};
  follower.hello("follower");
  follower.send(wire::request{.id_ = 5, .op_ = "run.follow", .args_json_ = std::format(R"({{"run_id":"{}"}})", run)});

  // The history so far, in sequence order.
  auto       sequence         = std::uint64_t{0};
  auto const replayed_through = [&] {
    auto stored = served.caller_->workflows().run(run);
    REQUIRE(stored.has_value());
    return (*stored)->last_event_sequence_;
  }();
  while (sequence < replayed_through) {
    auto message = follower.next();
    REQUIRE(message.has_value());
    auto const& item = std::get<wire::event>(*message);
    CHECK(item.id_ == 5);
    auto const next = std::stoull(field(item.data_json_, "/sequence"));
    CHECK(next == sequence + 1);
    sequence = next;
  }

  // A signal makes the run move; its events are pushed without being asked for, then the stream ends.
  auto sent = served.caller_->signal(rt::signal_send{.run_id_       = run,
                                                     .name_         = "go",
                                                     .payload_json_ = R"({"ok":true})",
                                                     .principal_    = owner,
                                                     .lineage_ref_  = std::nullopt,
                                                     .request_key_  = {}});
  REQUIRE(sent.has_value());
  auto saw_completed = false;
  while (true) {
    auto message = follower.next();
    REQUIRE(message.has_value());
    if (auto const* ended = std::get_if<wire::stream_end>(&*message)) {
      CHECK(ended->id_ == 5);
      CHECK(ended->reason_ == wire::end_reason::terminal);
      CHECK(ended->cursor_ == sequence);
      break;
    }
    auto const& item = std::get<wire::event>(*message);
    auto const  next = std::stoull(field(item.data_json_, "/sequence"));
    CHECK(next == sequence + 1);
    sequence      = next;
    saw_completed = saw_completed || field(item.data_json_, "/type") == "\"workflow.completed\"";
  }
  CHECK(saw_completed);

  // Following from the end of a settled run ends at once, with the same cursor.
  follower.send(wire::request{
      .id_ = 6, .op_ = "run.follow", .args_json_ = std::format(R"({{"run_id":"{}","after_sequence":{}}})", run, sequence)});
  auto again = follower.next();
  REQUIRE(again.has_value());
  CHECK(std::get<wire::stream_end>(*again).cursor_ == sequence);
}

TEST_CASE("a follow is refused for a run the principal doesn't own, and ends cancelled or on shutdown", "[transport][follow]") {
  auto       served = served_daemon{};
  auto const run    = served.start(waits_for_signal, principal("owner"));
  served.wait_until(run, store::run_status::waiting_signal);

  auto stranger = client{served.server_->socket()};
  stranger.hello("stranger");
  auto refused = stranger.call(1, "run.follow", std::format(R"({{"run_id":"{}"}})", run));
  REQUIRE_FALSE(refused.outcome_.has_value());
  CHECK(refused.outcome_.error().code_ == wire::status::not_found);

  auto owner = client{served.server_->socket()};
  owner.hello("owner");
  auto const follow = [&](std::uint64_t id) {
    owner.send(wire::request{
        .id_ = id, .op_ = "run.follow", .args_json_ = std::format(R"({{"run_id":"{}","until_settled":false}})", run)});
    auto last = std::uint64_t{0};
    while (true) {
      auto message = owner.next(1s);
      if (!message) {
        return last; // replayed everything, and nothing more is coming
      }
      auto const next = std::stoull(field(std::get<wire::event>(*message).data_json_, "/sequence"));
      CHECK(next == last + 1);
      last = next;
    }
  };
  auto const cursor = follow(2);
  owner.send(wire::cancel{.id_ = 2});
  auto cancelled = owner.next();
  REQUIRE(cancelled.has_value());
  CHECK(std::get<wire::stream_end>(*cancelled).reason_ == wire::end_reason::cancelled);
  CHECK(std::get<wire::stream_end>(*cancelled).cursor_ == cursor);

  // The id can be reused at once: the new stream replays from its own cursor, untouched by the old one's jobs.
  CHECK(follow(2) == cursor);
  owner.send(wire::cancel{.id_ = 2});
  REQUIRE(owner.next().has_value());

  follow(3);
  served.server_->stop();
  auto stopped = owner.next();
  REQUIRE(stopped.has_value());
  CHECK(std::get<wire::stream_end>(*stopped).reason_ == wire::end_reason::shutdown);
  CHECK(std::get<wire::stream_end>(*stopped).cursor_ == cursor);
}

TEST_CASE("too many open requests are refused as resource_exhausted", "[transport][limits]") {
  auto options           = transport::serve_options{};
  options.max_in_flight_ = 1;
  auto       served      = served_daemon{options};
  auto const run         = served.start(waits_for_signal, principal("busy"));
  served.wait_until(run, store::run_status::waiting_signal);
  auto busy = client{served.server_->socket()};
  CHECK(busy.hello("busy").limits_.max_in_flight_ == 1);
  busy.send(
      wire::request{.id_ = 1, .op_ = "run.follow", .args_json_ = std::format(R"({{"run_id":"{}","until_settled":false}})", run)});
  busy.send(wire::request{.id_ = 2, .op_ = "run.list", .args_json_ = "{}"});
  while (true) {
    auto message = busy.next();
    REQUIRE(message.has_value());
    if (auto const* answer = std::get_if<wire::response>(&*message)) {
      CHECK(answer->id_ == 2);
      REQUIRE_FALSE(answer->outcome_.has_value());
      CHECK(answer->outcome_.error().code_ == wire::status::resource_exhausted);
      break;
    }
  }
}

TEST_CASE("a script start over the socket is idempotent on its request key", "[transport][mutations]") {
  auto served = served_daemon{};
  auto alice  = client{served.server_->socket()};
  alice.hello("alice");
  auto const start = [&](std::uint64_t id, std::string_view key, std::string_view source) {
    return alice.call(
        id, "run.start_script",
        std::format(R"({{"name":"echo","source":{},"engine_version":"lua-5.5-v9","input":{{"n":1}},"request_key":"{}"}})",
                    json::writer{}.value(source).finish().value(), key));
  };
  constexpr auto echo  = "return workflow.complete(workflow.input())";
  auto           first = start(1, "k1", echo);
  REQUIRE(first.outcome_.has_value());
  auto const run = field(*first.outcome_, "/run/id");
  CHECK(field(*first.outcome_, "/run/input") == R"({"n":1})");

  // The same start under the same key is the same run; the key reused for another start is a conflict.
  auto again = start(2, "k1", echo);
  REQUIRE(again.outcome_.has_value());
  CHECK(field(*again.outcome_, "/run/id") == run);
  auto other = start(3, "k1", "return workflow.complete('{}')");
  REQUIRE_FALSE(other.outcome_.has_value());
  CHECK(other.outcome_.error().code_ == wire::status::conflict);

  auto keyless = alice.call(4, "run.start_script", R"({"name":"echo","source":"return 1"})");
  REQUIRE_FALSE(keyless.outcome_.has_value());
  CHECK(keyless.outcome_.error().code_ == wire::status::invalid);
  CHECK(keyless.outcome_.error().message_ == R"(missing arg "request_key")");

  auto const id = run.substr(1, run.size() - 2);
  served.wait_until(id, store::run_status::completed);
  auto got = alice.call(5, "run.get", std::format(R"({{"run_id":"{}"}})", id));
  REQUIRE(got.outcome_.has_value());
  CHECK(field(*got.outcome_, "/run/result") == R"({"n":1})");

  auto bob = client{served.server_->socket()};
  bob.hello("bob");
  auto hidden = bob.call(1, "run.get", std::format(R"({{"run_id":"{}"}})", id));
  REQUIRE_FALSE(hidden.outcome_.has_value());
  CHECK(hidden.outcome_.error().code_ == wire::status::not_found);

  // No bundle is installed: the catalog is empty, and a bundle start is refused as not_found.
  auto bundles = alice.call(6, "bundle.list");
  REQUIRE(bundles.outcome_.has_value());
  CHECK(*bundles.outcome_ == R"({"bundles":[]})");
  auto unknown = alice.call(7, "run.start_bundle", R"({"bundle":"render","input":{},"request_key":"b1"})");
  REQUIRE_FALSE(unknown.outcome_.has_value());
  CHECK(unknown.outcome_.error().code_ == wire::status::not_found);
}

TEST_CASE("a daemon whose host runs no bundle code says so when such a bundle is started", "[transport][socket]") {
  auto served = served_daemon{{}, {}, {}, false};
  auto dir    = served.space_.path_ / "bundle";
  std::filesystem::create_directory(dir);
  std::ofstream(dir / "bundle.json") << centurion::engine::testing::manifest_text(
      {.name_           = "stepped",
       .engine_version_ = "lua-5.5-v15",
       .principals_     = R"(["owner"])",
       .activities_     = R"([{"name":"add","module":"add","surface":"lua-5.5-activity-v1"}])"});
  std::ofstream(dir / "main.lua") << "return workflow.complete(workflow.activity('one', 'add', '{}'))";
  std::ofstream(dir / "add.lua") << "return {}";
  auto& host = *served.caller_;
  REQUIRE(rt::install_bundles(host.bundles(), dir, [&host] { return host.new_identifier(); }, rt::utc_now()).has_value());
  auto owner = client{served.server_->socket()};
  owner.hello("owner");
  auto started = owner.call(1, "run.start_bundle", R"({"bundle":"stepped","request_key":"k"})");
  REQUIRE_FALSE(started.outcome_.has_value());
  CHECK(started.outcome_.error().code_ == wire::status::invalid);
  CHECK(field(started.outcome_.error().details_json_, "/reason") == R"("bundle_activities_refused")");
}

TEST_CASE("a start over the socket gives a slot's code only to a daemon that takes it", "[transport][socket]") {
  for (auto const takes : {false, true}) {
    auto served = served_daemon{{}, {}, {}, takes};
    auto dir    = served.space_.path_ / "bundle";
    std::filesystem::create_directory(dir);
    std::ofstream(dir / "bundle.json") << centurion::engine::testing::manifest_text(
        {.name_           = "slotted",
         .engine_version_ = "lua-5.5-v13",
         .principals_     = R"(["owner"])",
         .slots_          = R"([{"name":"check","input":{"required":{}},"output":{"required":{}}}])"});
    std::ofstream(dir / "main.lua") << "return workflow.complete(workflow.slot('one', 'check', '{}'))";
    auto& host = *served.caller_;
    REQUIRE(rt::install_bundles(host.bundles(), dir, [&host] { return host.new_identifier(); }, rt::utc_now()).has_value());
    auto owner = client{served.server_->socket()};
    owner.hello("owner");
    auto shaped = owner.call(1, "run.start_bundle", R"({"bundle":"slotted","request_key":"a","slots":{"check":"return 1"}})");
    REQUIRE_FALSE(shaped.outcome_.has_value());
    CHECK(shaped.outcome_.error().code_ == wire::status::invalid);
    auto started =
        owner.call(2, "run.start_bundle", R"({"bundle":"slotted","request_key":"k","slots":{"check":{"source":"return {}"}}})");
    if (!takes) {
      REQUIRE_FALSE(started.outcome_.has_value());
      CHECK(field(started.outcome_.error().details_json_, "/reason") == R"("slot_not_accepted")");
      continue;
    }
    REQUIRE(started.outcome_.has_value());
    auto id = field(*started.outcome_, "/run/id");
    served.wait_until(id.substr(1, id.size() - 2), store::run_status::completed);
  }
}

TEST_CASE("run control over the socket is the owner's, fenced on a sequence, and replays on its key", "[transport][mutations]") {
  auto       served = served_daemon{};
  auto const run    = served.start(waits_for_signal, principal("alice"));
  served.wait_until(run, store::run_status::waiting_signal);
  auto alice = client{served.server_->socket()};
  alice.hello("alice");
  auto bob = client{served.server_->socket()};
  bob.hello("bob");

  auto refused = bob.call(1, "run.cancel", std::format(R"({{"run_id":"{}","request_key":"c1"}})", run));
  REQUIRE_FALSE(refused.outcome_.has_value());
  CHECK(refused.outcome_.error().code_ == wire::status::not_found);

  auto stale = alice.call(1, "run.pause", std::format(R"({{"run_id":"{}","request_key":"p0","expected_sequence":1}})", run));
  REQUIRE_FALSE(stale.outcome_.has_value());
  CHECK(stale.outcome_.error().code_ == wire::status::conflict);
  auto const current =
      field(*alice.call(2, "run.get", std::format(R"({{"run_id":"{}"}})", run)).outcome_, "/run/last_event_sequence");
  CHECK(stale.outcome_.error().details_json_ == std::format(R"({{"sequence":{}}})", current));

  auto paused = alice.call(3, "run.pause", std::format(R"({{"run_id":"{}","request_key":"p1"}})", run));
  REQUIRE(paused.outcome_.has_value());
  served.wait_until(run, store::run_status::paused);
  auto resumed = alice.call(4, "run.resume", std::format(R"({{"run_id":"{}","request_key":"r1"}})", run));
  REQUIRE(resumed.outcome_.has_value());
  served.wait_until(run, store::run_status::waiting_signal);

  auto cancelled = alice.call(5, "run.cancel", std::format(R"({{"run_id":"{}","request_key":"c1"}})", run));
  REQUIRE(cancelled.outcome_.has_value());
  CHECK(field(*cancelled.outcome_, "/replayed") == "false");
  served.wait_until(run, store::run_status::cancelled);
  auto replayed = alice.call(6, "run.cancel", std::format(R"({{"run_id":"{}","request_key":"c1"}})", run));
  REQUIRE(replayed.outcome_.has_value());
  CHECK(field(*replayed.outcome_, "/replayed") == "true");
}

TEST_CASE("interactions are listed for their owner and answered over the socket", "[transport][mutations]") {
  auto       served = served_daemon{};
  auto const run    = served.start(
      R"lua(return workflow.complete(workflow.interact("approve", [[{"version":1,"prompt":"Go?","type":"approval"}]])))lua",
      principal("alice"));
  served.wait_until(run, store::run_status::waiting_user);
  auto alice = client{served.server_->socket()};
  alice.hello("alice");
  auto bob = client{served.server_->socket()};
  bob.hello("bob");

  auto listed = alice.call(1, "interaction.list");
  REQUIRE(listed.outcome_.has_value());
  CHECK(field(*listed.outcome_, "/interactions/0/run_id") == std::format("\"{}\"", run));
  CHECK(field(*listed.outcome_, "/interactions/0/type") == R"("approval")");
  CHECK(field(*listed.outcome_, "/interactions/0/held_start") == "false");
  CHECK(field(*listed.outcome_, "/interactions/0/prompt") == R"("Go?")");
  auto const id  = field(*listed.outcome_, "/interactions/0/id");
  auto       got = alice.call(2, "run.get", std::format(R"({{"run_id":"{}"}})", run));
  REQUIRE(got.outcome_.has_value());
  CHECK(field(*got.outcome_, "/interactions/0/id") == id);

  auto none = bob.call(1, "interaction.list");
  REQUIRE(none.outcome_.has_value());
  CHECK(*none.outcome_ == R"({"interactions":[]})");
  auto hidden = bob.call(2, "interaction.list", std::format(R"({{"run_id":"{}"}})", run));
  REQUIRE_FALSE(hidden.outcome_.has_value());
  CHECK(hidden.outcome_.error().code_ == wire::status::not_found);
  auto stolen =
      bob.call(3, "interaction.answer", std::format(R"({{"interaction_id":{},"answer":"approve","request_key":"a1"}})", id));
  REQUIRE_FALSE(stolen.outcome_.has_value());

  // An answer fenced on a sequence the run has moved past is a conflict naming the current one.
  auto const current =
      field(*alice.call(5, "run.get", std::format(R"({{"run_id":"{}"}})", run)).outcome_, "/run/last_event_sequence");
  auto stale =
      alice.call(6, "interaction.answer",
                 std::format(R"({{"interaction_id":{},"answer":"approve","request_key":"a0","expected_sequence":1}})", id));
  REQUIRE_FALSE(stale.outcome_.has_value());
  CHECK(stale.outcome_.error().code_ == wire::status::conflict);
  CHECK(stale.outcome_.error().details_json_ == std::format(R"({{"sequence":{}}})", current));

  auto answered = alice.call(
      3, "interaction.answer",
      std::format(R"({{"interaction_id":{},"answer":"approve","request_key":"a1","expected_sequence":{}}})", id, current));
  REQUIRE(answered.outcome_.has_value());
  CHECK(field(*answered.outcome_, "/outcome") == R"("answered")");
  CHECK(field(*answered.outcome_, "/released") == "true");
  auto replayed = alice.call(
      4, "interaction.answer",
      std::format(R"({{"interaction_id":{},"answer":"approve","request_key":"a1","expected_sequence":{}}})", id, current));
  REQUIRE(replayed.outcome_.has_value());
  CHECK(field(*replayed.outcome_, "/replayed") == "true");
  served.wait_until(run, store::run_status::completed);
}

namespace {

auto signal_args(std::string_view run, std::string_view name, std::string_view key, std::string_view extra = "") -> std::string {
  return std::format(R"({{"run_id":"{}","name":"{}","request_key":"{}"{}}})", run, name, key, extra);
}

} // namespace

TEST_CASE("run.signal over the socket delivers to a waiting run, queues otherwise, and replays on its key",
          "[transport][mutations][signal]") {
  auto       served = served_daemon{};
  auto const run    = served.start(waits_for_signal, principal("alice"));
  served.wait_until(run, store::run_status::waiting_signal);
  auto alice = client{served.server_->socket()};
  alice.hello("alice");

  // A name the run is not waiting on is queued in its inbox.
  auto queued = alice.call(1, "run.signal", signal_args(run, "later", "q1"));
  REQUIRE(queued.outcome_.has_value());
  CHECK(field(*queued.outcome_, "/outcome") == R"("queued")");
  CHECK(field(*queued.outcome_, "/ordinal") == "1");
  CHECK(field(*queued.outcome_, "/replayed") == "false");

  // The name it waits on is delivered at once and wakes it.
  auto delivered = alice.call(2, "run.signal", signal_args(run, "go", "s1", R"(,"payload":{"ok":true})"));
  REQUIRE(delivered.outcome_.has_value());
  CHECK(field(*delivered.outcome_, "/outcome") == R"("delivered")");
  CHECK(field(*delivered.outcome_, "/ordinal") == "2");
  CHECK(field(*delivered.outcome_, "/replayed") == "false");
  auto const signal_id = field(*delivered.outcome_, "/signal_id");
  served.wait_until(run, store::run_status::completed);
  CHECK(field(*alice.call(3, "run.get", std::format(R"({{"run_id":"{}"}})", run)).outcome_, "/run/result") == R"({"ok":true})");

  // The same send under the same key replays its first outcome, even after the run ended.
  auto again = alice.call(4, "run.signal", signal_args(run, "go", "s1", R"(,"payload":{"ok":true})"));
  REQUIRE(again.outcome_.has_value());
  CHECK(field(*again.outcome_, "/signal_id") == signal_id);
  CHECK(field(*again.outcome_, "/outcome") == R"("delivered")");
  CHECK(field(*again.outcome_, "/replayed") == "true");

  // The key reused for another signal is a conflict, without a reason.
  auto reused = alice.call(5, "run.signal", signal_args(run, "go", "s1", R"(,"payload":{"ok":false})"));
  REQUIRE_FALSE(reused.outcome_.has_value());
  CHECK(reused.outcome_.error().code_ == wire::status::conflict);
  CHECK(reused.outcome_.error().details_json_ == "{}");
}

TEST_CASE("run.signal and runtime::signal share a request's digest, so each replays the other's send",
          "[transport][mutations][signal]") {
  auto       served = served_daemon{};
  auto const owner  = principal("alice");
  auto const run    = served.start(waits_for_signal, owner);
  served.wait_until(run, store::run_status::waiting_signal);
  auto alice = client{served.server_->socket()};
  alice.hello("alice");

  // In-process first, then over the socket.
  auto first = served.caller_->signal(rt::signal_send{.run_id_       = run,
                                                      .name_         = "later",
                                                      .payload_json_ = R"({"n":1})",
                                                      .principal_    = owner,
                                                      .lineage_ref_  = std::nullopt,
                                                      .request_key_  = "k1"});
  REQUIRE(first.has_value());
  auto over = alice.call(1, "run.signal", signal_args(run, "later", "k1", R"(,"payload":{"n":1})"));
  REQUIRE(over.outcome_.has_value());
  CHECK(field(*over.outcome_, "/signal_id") == std::format("\"{}\"", first->signal_id_));
  CHECK(field(*over.outcome_, "/replayed") == "true");

  // Over the socket first, then in-process.
  auto sent = alice.call(2, "run.signal", signal_args(run, "later", "k2", R"(,"payload":{"n":2})"));
  REQUIRE(sent.outcome_.has_value());
  auto back = served.caller_->signal(rt::signal_send{.run_id_       = run,
                                                     .name_         = "later",
                                                     .payload_json_ = R"({"n":2})",
                                                     .principal_    = owner,
                                                     .lineage_ref_  = std::nullopt,
                                                     .request_key_  = "k2"});
  REQUIRE(back.has_value());
  CHECK(back->replayed_);
  CHECK(field(*sent.outcome_, "/signal_id") == std::format("\"{}\"", back->signal_id_));
  CHECK(field(*sent.outcome_, "/ordinal") == std::to_string(back->ordinal_));
}

TEST_CASE("run.signal is refused for a stranger, an ended run, a moved run, a full inbox and bad args",
          "[transport][mutations][signal]") {
  auto       served = served_daemon{};
  auto const owner  = principal("alice");
  auto const run    = served.start(waits_for_signal, owner);
  served.wait_until(run, store::run_status::waiting_signal);
  auto alice = client{served.server_->socket()};
  alice.hello("alice");
  auto bob = client{served.server_->socket()};
  bob.hello("bob");

  auto stranger = bob.call(1, "run.signal", signal_args(run, "go", "b1"));
  REQUIRE_FALSE(stranger.outcome_.has_value());
  CHECK(stranger.outcome_.error().code_ == wire::status::not_found);
  auto missing = alice.call(1, "run.signal", signal_args("no-such-run", "go", "m1"));
  REQUIRE_FALSE(missing.outcome_.has_value());
  CHECK(missing.outcome_.error().code_ == wire::status::not_found);

  for (auto const& [id, args, message] : std::array{
           std::tuple{2, signal_args(run, "no spaces", "i1"), std::string_view{}},
           std::tuple{3, signal_args(run, "go", "i2", R"(,"lineage":"x")"), std::string_view{R"(unknown arg "lineage")"}},
           std::tuple{4, std::format(R"({{"run_id":"{}","name":"go"}})", run), std::string_view{R"(missing arg "request_key")"}},
           std::tuple{5, std::format(R"({{"run_id":"{}","request_key":"i3"}})", run), std::string_view{R"(missing arg "name")"}},
       }) {
    auto refused = alice.call(static_cast<std::uint64_t>(id), "run.signal", args);
    REQUIRE_FALSE(refused.outcome_.has_value());
    CHECK(refused.outcome_.error().code_ == wire::status::invalid);
    if (!message.empty()) {
      CHECK(refused.outcome_.error().message_ == message);
    }
  }

  // A fence the run has moved past is a conflict naming the current sequence; the current one is taken.
  auto const current =
      field(*alice.call(6, "run.get", std::format(R"({{"run_id":"{}"}})", run)).outcome_, "/run/last_event_sequence");
  auto stale = alice.call(7, "run.signal", signal_args(run, "later", "f1", R"(,"expected_sequence":1)"));
  REQUIRE_FALSE(stale.outcome_.has_value());
  CHECK(stale.outcome_.error().code_ == wire::status::conflict);
  CHECK(stale.outcome_.error().details_json_ == std::format(R"({{"sequence":{}}})", current));
  auto fenced = alice.call(8, "run.signal", signal_args(run, "later", "f2", std::format(R"(,"expected_sequence":{})", current)));
  REQUIRE(fenced.outcome_.has_value());
  CHECK(field(*fenced.outcome_, "/outcome") == R"("queued")");

  // The inbox holds at most 1,000 unconsumed signals; the next is resource_exhausted, and so is its retry.
  for (auto sent = 1; sent < 1'000; ++sent) {
    auto queued = served.caller_->signal(rt::signal_send{.run_id_       = run,
                                                         .name_         = "later",
                                                         .payload_json_ = "{}",
                                                         .principal_    = owner,
                                                         .lineage_ref_  = std::nullopt,
                                                         .request_key_  = std::format("fill-{}", sent)});
    REQUIRE(queued.has_value());
  }
  for (auto const id : {9U, 10U}) {
    auto full = alice.call(id, "run.signal", signal_args(run, "later", "full"));
    REQUIRE_FALSE(full.outcome_.has_value());
    CHECK(full.outcome_.error().code_ == wire::status::resource_exhausted);
  }

  // An ended run takes no signals: a conflict with the reason, so a client can tell it from a reused key; a retry
  // gets the same refusal.
  auto cancelled = alice.call(11, "run.cancel", std::format(R"({{"run_id":"{}","request_key":"c1"}})", run));
  REQUIRE(cancelled.outcome_.has_value());
  served.wait_until(run, store::run_status::cancelled);
  for (auto const id : {12U, 13U}) {
    auto ended = alice.call(id, "run.signal", signal_args(run, "go", "e1"));
    REQUIRE_FALSE(ended.outcome_.has_value());
    CHECK(ended.outcome_.error().code_ == wire::status::conflict);
    CHECK(ended.outcome_.error().details_json_ == R"({"reason":"ended"})");
  }
}

// ---------------------------------------------------------------------------
// remote workers

namespace {

auto remote_contract(store::activity_effect effect = store::activity_effect::idempotent) -> extension::activity_descriptor {
  return extension::activity_descriptor{.namespace_               = "test",
                                        .name_                    = "remote",
                                        .contract_version_        = 1,
                                        .input_schema_digest_     = std::string(64, '0'),
                                        .result_schema_digest_    = std::string(64, '0'),
                                        .result_nullable_         = false,
                                        .effect_                  = effect,
                                        .required_capabilities_   = {},
                                        .max_concurrent_attempts_ = 4};
}

// A daemon that accepts `test.remote@1` from remote workers. The proxies' executor outlives the daemon.
struct worker_daemon {
  std::unique_ptr<async::thread_executor> proxies_{std::make_unique<async::thread_executor>()};
  std::optional<served_daemon>            daemon_{};

  explicit worker_daemon(store::activity_effect    effect = store::activity_effect::idempotent,
                         std::chrono::milliseconds lease  = 30s) {
    auto registry = std::make_shared<extension::registry>();
    auto hub      = transport::worker_hub::create({remote_contract(effect)}, *registry, *proxies_, lease);
    REQUIRE(hub.has_value());
    CHECK(hub->contracts() == std::vector<std::string>{"test.remote@1"});
    auto options     = transport::serve_options{};
    options.workers_ = std::move(*hub);
    daemon_.emplace(std::move(options), registry);
  }

  auto socket() const -> std::filesystem::path {
    return daemon_->server_->socket();
  }
};

constexpr auto calls_remote = R"lua(
return workflow.complete(workflow.activity("a", "test.remote@1", '{"x":1}'))
)lua";

// A connected, registered worker.
auto registered_worker(std::filesystem::path const& socket) -> std::unique_ptr<client> {
  auto worker = std::make_unique<client>(socket);
  worker->hello("worker");
  auto registered = worker->call(1, "worker.register", R"({"worker":"w1","contracts":["test.remote@1"]})");
  REQUIRE(registered.outcome_.has_value());
  CHECK(field(*registered.outcome_, "/contracts") == R"(["test.remote@1"])");
  return worker;
}

// Claims until an attempt comes, and returns the claim's answer.
auto claim_one(client& worker, std::uint64_t id) -> std::string {
  auto claimed = worker.call(id, "activity.claim", R"({"max":1,"wait_ms":5000})");
  REQUIRE(claimed.outcome_.has_value());
  REQUIRE(field(*claimed.outcome_, "/attempts/0/contract") == R"("test.remote@1")");
  return *claimed.outcome_;
}

auto fence_of(std::string const& claimed) -> std::string {
  return std::format(R"({{"activity_id":{},"attempt_id":{},"lease_generation":{}}})", field(claimed, "/attempts/0/activity_id"),
                     field(claimed, "/attempts/0/attempt_id"), field(claimed, "/attempts/0/lease_generation"));
}

auto code_of(wire::response const& response) -> wire::status {
  REQUIRE_FALSE(response.outcome_.has_value());
  return response.outcome_.error().code_;
}

} // namespace

TEST_CASE("a remote contracts file is read strictly", "[transport][workers]") {
  auto const space = scratch{};
  auto const write = [&](std::string_view text) {
    auto file   = space.path_ / "contracts.json";
    auto output = std::ofstream{file};
    output << text;
    return file;
  };
  auto read = transport::read_remote_contracts(write(R"({"schema_version":1,"contracts":[
    {"namespace":"media","name":"probe","version":2,"input_schema_digest":"0000000000000000000000000000000000000000000000000000000000000000","result_schema_digest":"0000000000000000000000000000000000000000000000000000000000000000",
     "effect":"at_most_once","result_nullable":true,"max_concurrent_attempts":3,"capabilities":["fs.read"],
     "intent_before_effect":true}]})"));
  REQUIRE(read.has_value());
  REQUIRE(read->size() == 1);
  auto const& contract = read->front();
  CHECK(contract.qualified_name() == "media.probe@2");
  CHECK(contract.effect_ == store::activity_effect::at_most_once);
  CHECK(contract.result_nullable_);
  CHECK(contract.intent_before_effect_);
  CHECK(contract.max_concurrent_attempts_ == 3);
  CHECK(contract.required_capabilities_ == std::vector<std::string>{"fs.read"});

  auto const refused = [&](std::string_view text, std::string_view says) {
    auto outcome = transport::read_remote_contracts(write(text));
    REQUIRE_FALSE(outcome.has_value());
    CHECK(outcome.error().code() == transport::error_code::invalid);
    CHECK(outcome.error().message().contains(says));
  };
  refused("[]", "schema_version must be 1");
  refused(R"({"schema_version":1,"contracts":{}})", "contracts must be an array");
  refused(R"({"schema_version":1,"contracts":[{"namespace":"a","name":"b","version":1,"input_schema_digest":"sha256:x",
    "result_schema_digest":"0000000000000000000000000000000000000000000000000000000000000000","effect":"pure"}]})",
          "a schema digest is a SHA-256");
  refused(
      R"({"schema_version":1,"contracts":[{"namespace":"a","name":"b","version":1,"input_schema_digest":"0000000000000000000000000000000000000000000000000000000000000000",
    "result_schema_digest":"0000000000000000000000000000000000000000000000000000000000000000","effect":"pure","extra":1}]})",
      "contracts[0]: unknown field \"extra\"");
  refused(
      R"({"schema_version":1,"contracts":[{"namespace":"a","name":"b","version":1,"input_schema_digest":"0000000000000000000000000000000000000000000000000000000000000000",
    "result_schema_digest":"0000000000000000000000000000000000000000000000000000000000000000","effect":"risky"}]})",
      "effect is pure");
  refused(
      R"({"schema_version":1,"contracts":[{"namespace":"a","name":"b","version":0,"input_schema_digest":"0000000000000000000000000000000000000000000000000000000000000000",
    "result_schema_digest":"0000000000000000000000000000000000000000000000000000000000000000","effect":"pure"}]})",
      "version is a positive integer");
  refused(R"({"schema_version":1,"contracts":[
    {"namespace":"a","name":"b","version":1,"input_schema_digest":"0000000000000000000000000000000000000000000000000000000000000000","result_schema_digest":"0000000000000000000000000000000000000000000000000000000000000000","effect":"pure"},
    {"namespace":"a","name":"b","version":1,"input_schema_digest":"0000000000000000000000000000000000000000000000000000000000000000","result_schema_digest":"0000000000000000000000000000000000000000000000000000000000000000","effect":"pure"}]})",
          "contracts[1]: a.b@1 is listed twice");
  CHECK_FALSE(transport::read_remote_contracts(space.path_ / "missing.json").has_value());
}

TEST_CASE("a remote worker claims, heartbeats, publishes evidence and completes an attempt", "[transport][workers]") {
  auto       served = worker_daemon{};
  auto&      daemon = *served.daemon_;
  auto const run_id = daemon.start(calls_remote, "app");

  // With no worker asking for work, the contract isn't served and the activity waits, blocked.
  auto app = client{served.socket()};
  app.hello("app");
  auto pending  = std::string{};
  auto deadline = std::chrono::steady_clock::now() + 10s;
  for (auto id = std::uint64_t{2}; pending.empty() && std::chrono::steady_clock::now() < deadline; ++id) {
    auto shown = app.call(id, "run.get", std::format(R"({{"run_id":"{}"}})", run_id));
    REQUIRE(shown.outcome_.has_value());
    if (field(*shown.outcome_, "/activities") != "[]") {
      pending = *shown.outcome_;
    } else {
      std::this_thread::sleep_for(10ms);
    }
  }
  REQUIRE_FALSE(pending.empty());
  CHECK(field(pending, "/activities/0/type") == R"("test.remote@1")");
  CHECK(field(pending, "/activities/0/served") == "false");

  auto worker  = registered_worker(served.socket());
  auto claimed = claim_one(*worker, 2);
  CHECK(field(claimed, "/attempts/0/run_id") == std::format(R"("{}")", run_id));
  CHECK(field(claimed, "/attempts/0/input") == R"({"x":1})");
  CHECK(field(claimed, "/attempts/0/attempt") == "1");
  CHECK(field(claimed, "/attempts/0/evidence") == "[]");
  auto const fence = fence_of(claimed);

  auto beat = worker->call(3, "activity.heartbeat", fence);
  REQUIRE(beat.outcome_.has_value());
  CHECK(field(*beat.outcome_, "/stop") == "false");

  auto intent = worker->call(4, "activity.evidence",
                             std::format(R"({{"fence":{},"kind":"intent","operation_key":"op","content":{{"n":1}}}})", fence));
  REQUIRE(intent.outcome_.has_value());
  CHECK(field(*intent.outcome_, "/repeated") == "false");

  // Another connection can't act on this worker's attempt.
  auto other = registered_worker(served.socket());
  CHECK(code_of(other->call(2, "activity.complete", std::format(R"({{"fence":{},"result":{{}}}})", fence))) ==
        wire::status::fenced);

  auto done = worker->call(5, "activity.complete", std::format(R"({{"fence":{},"result":{{"ok":true}}}})", fence));
  REQUIRE(done.outcome_.has_value());
  CHECK(field(*done.outcome_, "/repeated") == "false");
  // A retry after a lost response is acknowledged; a different result is fenced.
  auto again = worker->call(6, "activity.complete", std::format(R"({{"fence":{},"result":{{"ok":true}}}})", fence));
  REQUIRE(again.outcome_.has_value());
  CHECK(field(*again.outcome_, "/repeated") == "true");
  CHECK(code_of(worker->call(7, "activity.complete", std::format(R"({{"fence":{},"result":{{"ok":false}}}})", fence))) ==
        wire::status::fenced);

  daemon.wait_until(run_id, store::run_status::completed);
  auto const run = daemon.caller_->workflows().run(run_id);
  REQUIRE(run.has_value());
  REQUIRE(run->has_value());
  CHECK((*run)->result_json_ == R"({"ok":true})");
  // Settled, the attempt is gone: a heartbeat for it is fenced.
  CHECK(code_of(worker->call(8, "activity.heartbeat", fence)) == wire::status::fenced);
}

TEST_CASE("a remote worker's activity waits for a slot of a pool and holds it while the worker has it",
          "[transport][workers][pool]") {
  auto       served = worker_daemon{};
  auto&      daemon = *served.daemon_;
  auto const set    = std::vector<store::pool_definition>{{.name_ = "build", .capacity_ = 1}};
  REQUIRE(daemon.caller_->pools().configure(set, rt::utc_now()).has_value());
  REQUIRE(daemon.caller_->pools()
              .request(store::pool_request{.holder_id_        = "elsewhere",
                                           .label_            = "a command",
                                           .uses_             = {{.pool_ = "build", .slots_ = 1}},
                                           .now_              = rt::utc_now(),
                                           .lease_expires_at_ = rt::utc_now() + std::chrono::minutes{5}})
              .has_value());
  auto run = rt::start_script_run(
      *daemon.caller_,
      rt::script_start{.source_ = "return workflow.complete(workflow.activity('a', 'test.remote@1', '{}', {uses = {build = 1}}))",
                       .name_   = "pooled",
                       .engine_version_ = "lua-5.5-v12",
                       .principal_      = "app",
                       .auto_resume_    = true});
  REQUIRE(run.has_value());
  auto const held = [&daemon] {
    auto const listed = daemon.caller_->pools().list(rt::utc_now());
    REQUIRE(listed.has_value());
    return listed->front().held_;
  };

  auto worker = registered_worker(served.socket());
  auto none   = worker->call(2, "activity.claim", R"({"max":1,"wait_ms":500})");
  REQUIRE(none.outcome_.has_value());
  CHECK(field(*none.outcome_, "/attempts") == "[]");
  REQUIRE(daemon.caller_->pools().release("elsewhere", rt::utc_now()).has_value());
  auto const claimed = claim_one(*worker, 3);
  CHECK(held() == 1);
  auto done = worker->call(4, "activity.complete", std::format(R"({{"fence":{},"result":{{}}}})", fence_of(claimed)));
  REQUIRE(done.outcome_.has_value());
  daemon.wait_until(run->id_, store::run_status::completed);
  CHECK(held() == 0);
}

TEST_CASE("a worker that disconnects loses its attempt, and the next worker gets the retry with the evidence",
          "[transport][workers]") {
  auto       served = worker_daemon{};
  auto&      daemon = *served.daemon_;
  auto const run_id = daemon.start(calls_remote, "app");

  auto       first   = registered_worker(served.socket());
  auto       claimed = claim_one(*first, 2);
  auto const fence   = fence_of(claimed);
  REQUIRE(first
              ->call(5, "activity.evidence",
                     std::format(R"({{"fence":{},"kind":"intent","operation_key":"half","content":{{"n":1}}}})", fence))
              .outcome_.has_value());
  auto const published = first->call(
      3, "activity.evidence",
      std::format(R"({{"fence":{},"kind":"checkpoint","operation_key":"half.progress","content":{{"done":1}}}})", fence));
  INFO((published.outcome_ ? std::string{} : published.outcome_.error().message_));
  REQUIRE(published.outcome_.has_value());
  first.reset(); // the connection drops: the attempt is abandoned, and recovery retries an idempotent effect

  auto second = registered_worker(served.socket());
  auto retry  = claim_one(*second, 2);
  CHECK(field(retry, "/attempts/0/attempt") == "2");
  CHECK(field(retry, "/attempts/0/evidence/0/kind") == R"("intent")");
  CHECK(field(retry, "/attempts/0/evidence/1/kind") == R"("checkpoint")");
  CHECK(field(retry, "/attempts/0/evidence/1/content") == R"({"done":1})");

  auto failed = second->call(
      3, "activity.fail",
      std::format(R"({{"fence":{},"error_class":"gone","message":"no such file","retryable":false}})", fence_of(retry)));
  REQUIRE(failed.outcome_.has_value());
  daemon.wait_until(run_id, store::run_status::failed);
}

TEST_CASE("a claim with nothing to do waits, then answers empty; a cancelled run's worker hears stop", "[transport][workers]") {
  auto       served = worker_daemon{};
  auto&      daemon = *served.daemon_;
  auto       worker = registered_worker(served.socket());
  auto const before = std::chrono::steady_clock::now();
  auto       empty  = worker->call(2, "activity.claim", R"({"max":2,"wait_ms":200})");
  REQUIRE(empty.outcome_.has_value());
  CHECK(*empty.outcome_ == R"({"attempts":[]})");
  CHECK(std::chrono::steady_clock::now() - before >= 200ms);

  auto const run_id  = daemon.start(calls_remote, "app");
  auto       claimed = claim_one(*worker, 3);
  auto const fence   = fence_of(claimed);
  auto       app     = client{served.socket()};
  app.hello("app");
  auto cancelled = app.call(2, "run.cancel", std::format(R"({{"run_id":"{}","request_key":"c1"}})", run_id));
  REQUIRE(cancelled.outcome_.has_value());
  daemon.wait_until(run_id, store::run_status::cancelled);
  auto beat = worker->call(4, "activity.heartbeat", fence);
  REQUIRE(beat.outcome_.has_value());
  CHECK(field(*beat.outcome_, "/stop") == "true");
  CHECK(code_of(worker->call(5, "activity.complete", std::format(R"({{"fence":{},"result":{{}}}})", fence))) ==
        wire::status::fenced);
}

TEST_CASE("worker operations need registration, known contracts, and a daemon that accepts remote contracts",
          "[transport][workers]") {
  {
    auto       plain   = served_daemon{};
    auto       caller  = client{plain.server_->socket()};
    auto const welcome = caller.hello();
    CHECK_FALSE(std::ranges::contains(welcome.ops_, "worker.register"));
    CHECK(code_of(caller.call(1, "worker.register", R"({"worker":"w","contracts":["test.remote@1"]})")) ==
          wire::status::unsupported);
  }
  auto served = worker_daemon{};
  auto caller = client{served.socket()};
  CHECK(std::ranges::contains(caller.hello().ops_, "activity.claim"));
  CHECK(code_of(caller.call(1, "activity.claim", R"({"max":1})")) == wire::status::invalid);
  CHECK(code_of(caller.call(2, "worker.register", R"({"worker":"w","contracts":["test.other@1"]})")) == wire::status::invalid);
  REQUIRE(caller.call(3, "worker.register", R"({"worker":"w","contracts":["test.remote@1"]})").outcome_.has_value());
  CHECK(code_of(caller.call(4, "worker.register", R"({"worker":"w","contracts":["test.remote@1"]})")) == wire::status::invalid);
  CHECK(code_of(caller.call(5, "activity.claim", R"({"max":0})")) == wire::status::invalid);
  CHECK(code_of(caller.call(6, "activity.claim", R"({"max":1,"wait_ms":60000})")) == wire::status::invalid);
  CHECK(code_of(caller.call(7, "activity.heartbeat", R"({"activity_id":"a","attempt_id":"b","lease_generation":1})")) ==
        wire::status::fenced);
}

TEST_CASE("a worker that stops heartbeating loses its attempt; one that heartbeats keeps it", "[transport][workers]") {
  auto       served = worker_daemon{store::activity_effect::idempotent, 400ms};
  auto&      daemon = *served.daemon_;
  auto const run_id = daemon.start(calls_remote, "app");

  auto       worker  = registered_worker(served.socket());
  auto       claimed = claim_one(*worker, 2);
  auto const fence   = fence_of(claimed);
  // Heartbeats keep the attempt well past one lease.
  for (auto beat = std::uint64_t{0}; beat < 5; ++beat) {
    std::this_thread::sleep_for(150ms);
    REQUIRE(worker->call(10 + beat, "activity.heartbeat", fence).outcome_.has_value());
  }
  // Then silence: past the lease the attempt is lost, and the retry goes to whoever claims next.
  std::this_thread::sleep_for(600ms);
  CHECK(code_of(worker->call(20, "activity.heartbeat", fence)) == wire::status::fenced);
  auto retry = claim_one(*worker, 21);
  CHECK(field(retry, "/attempts/0/attempt") == "2");
  REQUIRE(worker->call(22, "activity.complete", std::format(R"({{"fence":{},"result":{{"n":2}}}})", fence_of(retry)))
              .outcome_.has_value());
  daemon.wait_until(run_id, store::run_status::completed);
}

// ---------------------------------------------------------------------------
// consumer operations

namespace {

constexpr auto asks_approval =
    R"lua(return workflow.complete(workflow.interact("approve", [[{"version":1,"prompt":"Go?","type":"approval"}]])))lua";

auto read_op(std::string name, transport::operation_handler handler) -> transport::consumer_operation {
  return transport::consumer_operation{
      .name_ = std::move(name), .kind_ = transport::operation_kind::read, .handler_ = std::move(handler), .stream_ = {}};
}

auto mutation_op(std::string name, transport::operation_handler handler) -> transport::consumer_operation {
  return transport::consumer_operation{
      .name_ = std::move(name), .kind_ = transport::operation_kind::mutation, .handler_ = std::move(handler), .stream_ = {}};
}

auto stream_op(std::string name, transport::stream_handler handler) -> transport::consumer_operation {
  return transport::consumer_operation{
      .name_ = std::move(name), .kind_ = transport::operation_kind::stream, .handler_ = {}, .stream_ = std::move(handler)};
}

auto text_arg(std::string_view args_json, std::string_view name) -> std::string {
  auto document = json::document::parse(args_json);
  if (!document) {
    return {};
  }
  return document->at_key(name).and_then([](json::value found) { return found.get<std::string>(); }).value_or("");
}

// What an application with no AI in it might serve (the engine-boundary test): a read of a run it owns, two
// mutations that act on the engine as the caller, and a stream of ticks.
struct consumer_fixture {
  std::atomic<std::thread::id> mutation_thread_{};
  std::atomic_int              mutations_run_{};

  auto operations() -> std::vector<transport::consumer_operation> {
    auto ops = std::vector<transport::consumer_operation>{};
    ops.push_back(read_op("libraryapp.status", [](transport::operation_context const& context, std::string_view args) {
      auto run = context.owned_run(text_arg(args, "run_id"));
      if (!run) {
        return std::expected<std::string, wire::failure>{std::unexpected(run.error())};
      }
      // A read may not act on the engine.
      auto const signal  = context.send_signal(run->id_, "go", "{}", "k");
      auto const answer  = context.answer_interaction("i", "1", "k");
      auto const refused = !signal && signal.error().code_ == wire::status::unsupported && !answer &&
                           answer.error().code_ == wire::status::unsupported;
      return std::expected<std::string, wire::failure>{
          std::format(R"({{"principal":"{}","run":"{}","acts":{}}})", context.principal(), run->id_, !refused)};
    }));
    ops.push_back(mutation_op("libraryapp.approve", [this](transport::operation_context const& context, std::string_view args) {
      mutation_thread_ = std::this_thread::get_id();
      ++mutations_run_;
      return context.answer_interaction(text_arg(args, "interaction_id"), R"("approve")",
                                        std::format("approve:{}", context.request_key().value_or("")));
    }));
    ops.push_back(mutation_op("libraryapp.rescan", [this](transport::operation_context const& context, std::string_view args) {
      ++mutations_run_;
      return context.send_signal(text_arg(args, "run_id"), "go", R"({"by":"rescan"})", *context.request_key());
    }));
    ops.push_back(mutation_op("libraryapp.broken", [](transport::operation_context const&, std::string_view args) {
      if (text_arg(args, "how") == "throws") {
        throw std::runtime_error{"the library is gone"};
      }
      return std::expected<std::string, wire::failure>{"not json"};
    }));
    ops.push_back(stream_op("libraryapp.ticks", [](transport::operation_context const&, std::string_view args) {
      auto document = json::document::parse(args);
      auto count    = std::optional<std::uint64_t>{};
      if (document) {
        if (auto found = document->at_key("count").and_then([](json::value value) { return value.get<std::uint64_t>(); })) {
          count = *found;
        }
      }
      if (!count) {
        return std::expected<transport::stream_poll, wire::failure>{std::unexpected(
            wire::failure{.code_ = wire::status::invalid, .message_ = "missing arg \"count\"", .details_json_ = "{}"})};
      }
      // A count of 0 never ends: it polls with nothing to send until it is cancelled or the server stops.
      auto sent = std::make_shared<std::uint64_t>(0);
      return std::expected<transport::stream_poll, wire::failure>{
          [sent, total = *count](transport::operation_context const&) -> std::expected<transport::stream_step, wire::failure> {
            if (total == 0) {
              return transport::stream_step{.events_ = {}, .more_ = false, .ended_ = false};
            }
            ++*sent;
            return transport::stream_step{
                .events_ = {std::format(R"({{"tick":{}}})", *sent)}, .more_ = *sent < total, .ended_ = *sent == total};
          }};
    }));
    return ops;
  }
};

auto served_with(std::vector<transport::consumer_operation> operations, bool read_only = false) -> transport::serve_options {
  auto options        = transport::serve_options{};
  options.operations_ = std::move(operations);
  options.read_only_  = read_only;
  return options;
}

} // namespace

TEST_CASE("a consumer operation's name needs a consumer prefix that is not the engine's, once, and its handler",
          "[transport][consumer]") {
  auto       served = served_daemon{};
  auto const ok     = [](transport::operation_context const&, std::string_view) {
    return std::expected<std::string, wire::failure>{"{}"};
  };
  auto const refused = [&](std::vector<transport::consumer_operation> operations, std::string_view why) {
    auto options    = served_with(std::move(operations));
    options.socket_ = served.space_.path_ / "other.sock";
    auto started    = transport::server::start(*served.host_, *served.lock_, std::move(options));
    REQUIRE_FALSE(started.has_value());
    CHECK(started.error().code() == transport::error_code::invalid);
    CHECK(std::string_view{started.error().message()}.contains(why));
  };
  refused({read_op("scan", ok)}, "has no consumer prefix");
  refused({read_op(".scan", ok)}, "has no consumer prefix");
  refused({read_op("Media.scan", ok)}, "has no consumer prefix");
  refused({read_op(std::string(33, 'm') + ".scan", ok)}, "has no consumer prefix");
  refused({read_op("libraryapp.", ok)}, "bad name after its prefix");
  refused({read_op("libraryapp.Scan", ok)}, "bad name after its prefix");
  for (auto const* engine : {"bundle", "run", "interaction", "activity", "worker", "daemon"}) {
    refused({read_op(std::format("{}.mine", engine), ok)}, "uses the engine's prefix");
  }
  refused({read_op("libraryapp.scan", ok), mutation_op("libraryapp.scan", ok)}, "is registered twice");
  refused({read_op("libraryapp.scan", {})}, "needs a handler");
  refused({transport::consumer_operation{
              .name_    = "libraryapp.scan",
              .kind_    = transport::operation_kind::read,
              .handler_ = ok,
              .stream_  = [](auto const&, auto) { return std::expected<transport::stream_poll, wire::failure>{}; }}},
          "needs a handler and no stream handler");
  refused({stream_op("libraryapp.watch", {})}, "is a stream");
  refused({transport::consumer_operation{
              .name_ = "libraryapp.watch", .kind_ = transport::operation_kind::stream, .handler_ = ok, .stream_ = {}}},
          "is a stream");
  CHECK_FALSE(std::filesystem::exists(served.space_.path_ / "other.sock"));
}

TEST_CASE("consumer operations are listed after the engine's, and a read-only socket lists and serves only the reads",
          "[transport][consumer]") {
  auto fixture = consumer_fixture{};
  {
    auto served = served_daemon{served_with(fixture.operations())};
    auto caller = client{served.server_->socket()};
    auto ops    = caller.hello("owner").ops_;
    auto engine = transport::served_operations();
    REQUIRE(ops.size() == engine.size() + 5);
    CHECK(std::ranges::equal(std::span{ops}.first(engine.size()), engine));
    CHECK(std::vector(ops.end() - 5, ops.end()) == std::vector<std::string>{"libraryapp.status", "libraryapp.approve",
                                                                            "libraryapp.rescan", "libraryapp.broken",
                                                                            "libraryapp.ticks"});
  }
  auto       served = served_daemon{served_with(fixture.operations(), true)};
  auto const run    = served.start(waits_for_signal, principal("owner"));
  auto       caller = client{served.server_->socket()};
  auto       ops    = caller.hello("owner").ops_;
  CHECK(ops.back() == "libraryapp.status");
  CHECK(std::ranges::count_if(ops, [](std::string const& op) { return op.starts_with("libraryapp."); }) == 1);
  CHECK(caller.call(1, "libraryapp.status", std::format(R"({{"run_id":"{}"}})", run)).outcome_.has_value());
  auto mutation = caller.call(2, "libraryapp.rescan", std::format(R"({{"run_id":"{}","request_key":"r1"}})", run));
  REQUIRE_FALSE(mutation.outcome_.has_value());
  CHECK(mutation.outcome_.error().code_ == wire::status::unsupported);
  auto stream = caller.call(3, "libraryapp.ticks", R"({"count":1})");
  REQUIRE_FALSE(stream.outcome_.has_value());
  CHECK(stream.outcome_.error().code_ == wire::status::unsupported);
  CHECK(fixture.mutations_run_ == 0);
}

TEST_CASE("a consumer read sees the caller's principal and only the runs it owns, and cannot act on the engine",
          "[transport][consumer]") {
  auto       fixture = consumer_fixture{};
  auto       served  = served_daemon{served_with(fixture.operations())};
  auto const run     = served.start(waits_for_signal, principal("owner"));
  auto       owner   = client{served.server_->socket()};
  owner.hello("owner");
  auto read = owner.call(1, "libraryapp.status", std::format(R"({{"run_id":"{}"}})", run));
  REQUIRE(read.outcome_.has_value());
  CHECK(*read.outcome_ == std::format(R"({{"principal":"owner","run":"{}","acts":false}})", run));

  auto stranger = client{served.server_->socket()};
  stranger.hello("stranger");
  auto hidden = stranger.call(1, "libraryapp.status", std::format(R"({{"run_id":"{}"}})", run));
  REQUIRE_FALSE(hidden.outcome_.has_value());
  CHECK(hidden.outcome_.error().code_ == wire::status::not_found);
}

TEST_CASE("a consumer mutation needs a request key, runs on the scheduler's thread, and answers and signals as the caller",
          "[transport][consumer]") {
  auto       fixture = consumer_fixture{};
  auto       served  = served_daemon{served_with(fixture.operations())};
  auto const asked   = served.start(asks_approval, principal("owner"));
  auto const waiting = served.start(waits_for_signal, principal("owner"));
  served.wait_until(asked, store::run_status::waiting_user);
  served.wait_until(waiting, store::run_status::waiting_signal);
  auto owner = client{served.server_->socket()};
  owner.hello("owner");
  auto stranger = client{served.server_->socket()};
  stranger.hello("stranger");
  auto const interaction = field(*owner.call(1, "interaction.list").outcome_, "/interactions/0/id");

  // Without a key, or with one too long, the handler never runs.
  for (auto const& args : {std::format(R"({{"interaction_id":{}}})", interaction),
                           std::format(R"({{"interaction_id":{},"request_key":""}})", interaction),
                           std::format(R"({{"interaction_id":{},"request_key":"{}"}})", interaction, std::string(129, 'k'))}) {
    auto keyless = owner.call(2, "libraryapp.approve", args);
    REQUIRE_FALSE(keyless.outcome_.has_value());
    CHECK(keyless.outcome_.error().code_ == wire::status::invalid);
  }
  CHECK(fixture.mutations_run_ == 0);

  // A principal that doesn't own the run is refused by the engine's own check, as if the run didn't exist.
  auto stolen = stranger.call(3, "libraryapp.approve", std::format(R"({{"interaction_id":{},"request_key":"a1"}})", interaction));
  REQUIRE_FALSE(stolen.outcome_.has_value());
  CHECK(stolen.outcome_.error().code_ == wire::status::not_found);
  auto nudged = stranger.call(4, "libraryapp.rescan", std::format(R"({{"run_id":"{}","request_key":"r1"}})", waiting));
  REQUIRE_FALSE(nudged.outcome_.has_value());
  CHECK(nudged.outcome_.error().code_ == wire::status::not_found);

  // The owner answers and signals; the same key replays.
  auto answered = owner.call(5, "libraryapp.approve", std::format(R"({{"interaction_id":{},"request_key":"a1"}})", interaction));
  REQUIRE(answered.outcome_.has_value());
  CHECK(field(*answered.outcome_, "/outcome") == R"("answered")");
  CHECK(field(*answered.outcome_, "/replayed") == "false");
  auto again = owner.call(6, "libraryapp.approve", std::format(R"({{"interaction_id":{},"request_key":"a1"}})", interaction));
  REQUIRE(again.outcome_.has_value());
  CHECK(field(*again.outcome_, "/replayed") == "true");
  served.wait_until(asked, store::run_status::completed);

  auto sent = owner.call(7, "libraryapp.rescan", std::format(R"({{"run_id":"{}","request_key":"r1"}})", waiting));
  REQUIRE(sent.outcome_.has_value());
  CHECK(field(*sent.outcome_, "/outcome") == R"("delivered")");
  served.wait_until(waiting, store::run_status::completed);
  CHECK(field(*owner.call(8, "run.get", std::format(R"({{"run_id":"{}"}})", waiting)).outcome_, "/run/result") ==
        R"({"by":"rescan"})");

  // The handler ran on the scheduler's thread, where the runtime runs what it is posted.
  auto scheduler = std::promise<std::thread::id>{};
  served.host_->post([&scheduler] { scheduler.set_value(std::this_thread::get_id()); });
  CHECK(scheduler.get_future().get() == fixture.mutation_thread_.load());
}

TEST_CASE("a consumer handler that throws, or answers what isn't JSON, answers internal", "[transport][consumer]") {
  auto fixture = consumer_fixture{};
  auto served  = served_daemon{served_with(fixture.operations())};
  auto caller  = client{served.server_->socket()};
  caller.hello("owner");
  auto thrown = caller.call(1, "libraryapp.broken", R"({"how":"throws","request_key":"b1"})");
  REQUIRE_FALSE(thrown.outcome_.has_value());
  CHECK(thrown.outcome_.error().code_ == wire::status::internal);
  CHECK(thrown.outcome_.error().message_ == "the library is gone");
  auto garbled = caller.call(2, "libraryapp.broken", R"({"how":"garbles","request_key":"b2"})");
  REQUIRE_FALSE(garbled.outcome_.has_value());
  CHECK(garbled.outcome_.error().code_ == wire::status::internal);
  // The connection is still good.
  CHECK(caller.call(3, "run.list").outcome_.has_value());
}

TEST_CASE("a consumer stream sends its events, ends terminal, cancelled or shutdown with its cursor, or is refused",
          "[transport][consumer]") {
  auto fixture = consumer_fixture{};
  auto served  = served_daemon{served_with(fixture.operations())};
  auto caller  = client{served.server_->socket()};
  caller.hello("owner");

  auto refused = caller.call(1, "libraryapp.ticks", "{}");
  REQUIRE_FALSE(refused.outcome_.has_value());
  CHECK(refused.outcome_.error().code_ == wire::status::invalid);

  caller.send(wire::request{.id_ = 2, .op_ = "libraryapp.ticks", .args_json_ = R"({"count":3})"});
  for (auto tick = 1; tick <= 3; ++tick) {
    auto message = caller.next();
    REQUIRE(message.has_value());
    REQUIRE(std::holds_alternative<wire::event>(*message));
    CHECK(std::get<wire::event>(*message).id_ == 2);
    CHECK(std::get<wire::event>(*message).data_json_ == std::format(R"({{"tick":{}}})", tick));
  }
  auto ended = caller.next();
  REQUIRE(ended.has_value());
  REQUIRE(std::holds_alternative<wire::stream_end>(*ended));
  CHECK(std::get<wire::stream_end>(*ended).reason_ == wire::end_reason::terminal);
  CHECK(std::get<wire::stream_end>(*ended).cursor_ == 3);

  // A stream that never ends is cancelled by the client, and its id can be reused at once.
  caller.send(wire::request{.id_ = 2, .op_ = "libraryapp.ticks", .args_json_ = R"({"count":0})"});
  CHECK_FALSE(caller.next(200ms).has_value());
  caller.send(wire::cancel{.id_ = 2});
  auto cancelled = caller.next();
  REQUIRE(cancelled.has_value());
  REQUIRE(std::holds_alternative<wire::stream_end>(*cancelled));
  CHECK(std::get<wire::stream_end>(*cancelled).reason_ == wire::end_reason::cancelled);
  CHECK(std::get<wire::stream_end>(*cancelled).cursor_ == 0);

  // `server::stop()` ends an open stream with shutdown.
  caller.send(wire::request{.id_ = 2, .op_ = "libraryapp.ticks", .args_json_ = R"({"count":0})"});
  CHECK_FALSE(caller.next(200ms).has_value());
  served.server_->stop();
  auto stopped = caller.next();
  REQUIRE(stopped.has_value());
  REQUIRE(std::holds_alternative<wire::stream_end>(*stopped));
  CHECK(std::get<wire::stream_end>(*stopped).reason_ == wire::end_reason::shutdown);
  CHECK(std::get<wire::stream_end>(*stopped).id_ == 2);
}

// ---------------------------------------------------------------------------
// withheld direct actions

TEST_CASE("a daemon serves interaction.answer and run.signal directly unless told not to", "[transport][withheld]") {
  CHECK(transport::serve_options{}.direct_actions_);
  auto served = served_daemon{};
  auto caller = client{served.server_->socket()};
  auto ops    = caller.hello("owner").ops_;
  CHECK(std::ranges::contains(ops, "interaction.answer"));
  CHECK(std::ranges::contains(ops, "run.signal"));
}

TEST_CASE("a daemon without direct actions withholds answers and signals from every scope, before any store work",
          "[transport][withheld]") {
  auto fixture            = consumer_fixture{};
  auto options            = served_with(fixture.operations());
  options.direct_actions_ = false;
  auto       served       = served_daemon{std::move(options)};
  auto const asked        = served.start(asks_approval, principal("owner"));
  auto const waiting      = served.start(waits_for_signal, principal("owner"));
  served.wait_until(asked, store::run_status::waiting_user);
  served.wait_until(waiting, store::run_status::waiting_signal);

  // `welcome` leaves out exactly the two, and still lists the rest and the consumer's operations.
  auto owner = client{served.server_->socket()};
  auto ops   = owner.hello("owner").ops_;
  CHECK_FALSE(std::ranges::contains(ops, "interaction.answer"));
  CHECK_FALSE(std::ranges::contains(ops, "run.signal"));
  CHECK(ops.size() == transport::served_operations().size() - 2 + 5);
  for (auto const* kept : {"interaction.list", "run.pause", "run.cancel", "run.start_script", "libraryapp.approve"}) {
    CHECK(std::ranges::contains(ops, kept));
  }
  auto const interaction = field(*owner.call(1, "interaction.list").outcome_, "/interactions/0/id");

  // Every scope is refused the same, the run's owner too: no scope name is privileged.
  auto id = std::uint64_t{10};
  for (auto const* scope : {"owner", "default", "centuriond"}) {
    auto other = client{served.server_->socket()};
    other.hello(scope);
    auto answered = other.call(++id, "interaction.answer",
                               std::format(R"({{"interaction_id":{},"answer":"approve","request_key":"a1"}})", interaction));
    REQUIRE_FALSE(answered.outcome_.has_value());
    CHECK(answered.outcome_.error().code_ == wire::status::unsupported);
    auto signalled = other.call(++id, "run.signal", signal_args(waiting, "go", "s1"));
    REQUIRE_FALSE(signalled.outcome_.has_value());
    CHECK(signalled.outcome_.error().code_ == wire::status::unsupported);
  }
  // Refused before validation as well: bad args are still unsupported, not invalid.
  auto garbled = owner.call(2, "run.signal", "{\"nope\":1}");
  REQUIRE_FALSE(garbled.outcome_.has_value());
  CHECK(garbled.outcome_.error().code_ == wire::status::unsupported);

  // Nothing was written: the runs still wait, and the refused key is new to the request ledger.
  CHECK(field(*owner.call(3, "run.get", std::format(R"({{"run_id":"{}"}})", asked)).outcome_, "/run/status") ==
        R"("waiting_user")");
  auto later = served.caller_->signal(rt::signal_send{.run_id_       = waiting,
                                                      .name_         = "later",
                                                      .payload_json_ = "{}",
                                                      .principal_    = principal("owner"),
                                                      .lineage_ref_  = std::nullopt,
                                                      .request_key_  = "s1"});
  REQUIRE(later.has_value());
  CHECK_FALSE(later->replayed_);

  // A consumer mutation is the route: it answers and signals as its caller, so a stranger's run is not_found.
  auto stranger = client{served.server_->socket()};
  stranger.hello("stranger");
  auto stolen = stranger.call(1, "libraryapp.approve", std::format(R"({{"interaction_id":{},"request_key":"a1"}})", interaction));
  REQUIRE_FALSE(stolen.outcome_.has_value());
  CHECK(stolen.outcome_.error().code_ == wire::status::not_found);
  auto nudged = stranger.call(2, "libraryapp.rescan", std::format(R"({{"run_id":"{}","request_key":"r1"}})", waiting));
  REQUIRE_FALSE(nudged.outcome_.has_value());
  CHECK(nudged.outcome_.error().code_ == wire::status::not_found);
  auto approved = owner.call(4, "libraryapp.approve", std::format(R"({{"interaction_id":{},"request_key":"a1"}})", interaction));
  REQUIRE(approved.outcome_.has_value());
  CHECK(field(*approved.outcome_, "/outcome") == R"("answered")");
  served.wait_until(asked, store::run_status::completed);
  auto rescanned = owner.call(5, "libraryapp.rescan", std::format(R"({{"run_id":"{}","request_key":"r1"}})", waiting));
  REQUIRE(rescanned.outcome_.has_value());
  CHECK(field(*rescanned.outcome_, "/outcome") == R"("delivered")");
  served.wait_until(waiting, store::run_status::completed);
}

TEST_CASE("withholding direct actions binds socket callers only: an in-process runtime still answers and signals",
          "[transport][withheld]") {
  // The withholding is a route rule, not an authority: a process of the daemon's uid that opens the database itself (here,
  // `caller_`, its own runtime over the same file) answers and signals as before. Consumers name this as their gap.
  auto options            = transport::serve_options{};
  options.direct_actions_ = false;
  auto       served       = served_daemon{std::move(options)};
  auto const owner        = principal("owner");
  auto const asked        = served.start(asks_approval, owner);
  auto const waiting      = served.start(waits_for_signal, owner);
  served.wait_until(asked, store::run_status::waiting_user);
  served.wait_until(waiting, store::run_status::waiting_signal);

  auto reader = client{served.server_->socket()};
  reader.hello("owner");
  auto listed = reader.call(1, "interaction.list");
  REQUIRE(listed.outcome_.has_value());
  auto quoted = field(*listed.outcome_, "/interactions/0/id");
  REQUIRE(quoted.size() > 2);
  auto const id       = quoted.substr(1, quoted.size() - 2);
  auto const response = std::string{R"("approve")"};
  auto const digest   = crypto::sha256_hex(response);
  auto       answered = served.caller_->interactions().answer(store::interaction_answer_request{
      .lineage_ref_           = std::nullopt,
      .interaction_id_        = id,
      .response_json_         = response,
      .response_sha256_       = digest,
      .expected_run_sequence_ = std::nullopt,
      .event_id_              = served.caller_->new_identifier(),
      .correlation_id_        = id,
      .answered_at_           = rt::utc_now(),
      .request_ = store::request_identity{.scope_            = owner,
                                          .key_              = "in-process-answer",
                                          .operation_digest_ = crypto::sha256_hex(std::format("answer\n{}\n\n{}", id, digest))},
  });
  REQUIRE(answered.has_value());
  served.wait_until(asked, store::run_status::completed);

  auto signalled = served.caller_->signal(rt::signal_send{.run_id_       = waiting,
                                                          .name_         = "go",
                                                          .payload_json_ = "{}",
                                                          .principal_    = owner,
                                                          .lineage_ref_  = std::nullopt,
                                                          .request_key_  = "in-process-signal"});
  REQUIRE(signalled.has_value());
  served.wait_until(waiting, store::run_status::completed);
}

// ---------------------------------------------------------------------------
// idle retirement

namespace {

auto idle_after(std::chrono::milliseconds cooldown, std::vector<transport::consumer_operation> operations = {})
    -> transport::serve_options {
  auto options          = served_with(std::move(operations));
  options.idle_exit_    = cooldown;
  options.read_threads_ = 2;
  return options;
}

auto retiring_refusal(wire::response const& response) -> bool {
  return !response.outcome_.has_value() && response.outcome_.error().code_ == wire::status::unavailable &&
         response.outcome_.error().details_json_ == R"({"reason":"retiring"})";
}

} // namespace

TEST_CASE("an idle daemon with an idle exit retires after the cooldown: socket removed, streams ended, requests refused",
          "[transport][idle]") {
  // A run parked on a signal and a follower of it don't keep the daemon up. (A consumer stream does.)
  auto       fixture = consumer_fixture{};
  auto       parked  = std::string{};
  auto const begun   = std::chrono::steady_clock::now();
  auto       served  = served_daemon{idle_after(1s, fixture.operations()), {}, [&parked](served_daemon& daemon) {
                                parked = daemon.start(waits_for_signal, principal("owner"));
                                daemon.wait_until(parked, store::run_status::waiting_signal);
                                     }};
  auto const socket  = served.server_->socket();
  REQUIRE(std::filesystem::exists(socket));
  auto caller = client{socket};
  caller.hello("owner");
  caller.send(wire::request{.id_ = 1, .op_ = "run.follow", .args_json_ = std::format(R"({{"run_id":"{}"}})", parked)});

  REQUIRE(served.server_->wait_retiring(10s));
  CHECK(std::chrono::steady_clock::now() - begun >= 1s);
  CHECK_FALSE(std::filesystem::exists(socket));
  CHECK(served.host_->idle().reason_ == rt::busy_reason::none);

  // Step 2: each open stream ends shutdown with its cursor; the follower's names the last event it sent.
  auto ends = std::map<std::uint64_t, wire::stream_end>{};
  while (ends.empty()) {
    auto message = caller.next();
    REQUIRE(message.has_value());
    if (auto const* end = std::get_if<wire::stream_end>(&*message)) {
      ends.emplace(end->id_, *end);
    }
  }
  CHECK(ends.at(1).reason_ == wire::end_reason::shutdown);
  CHECK(ends.at(1).cursor_ > 0);

  // A request on an open connection is answered, not lost: unavailable, retiring. Reads and writes alike.
  CHECK(retiring_refusal(caller.call(3, "run.list")));
  CHECK(retiring_refusal(
      caller.call(4, "run.signal", std::format(R"({{"run_id":"{}","name":"go","payload":{{}},"request_key":"k"}})", parked))));
  CHECK(retiring_refusal(caller.call(5, "libraryapp.status", std::format(R"({{"run_id":"{}"}})", parked))));

  // Nothing was done to the parked run: it is durable, and the next daemon recovers it.
  auto const run = served.caller_->workflows().run(parked);
  REQUIRE(run.has_value());
  REQUIRE(run->has_value());
  CHECK((*run)->status_ == store::run_status::waiting_signal);
}

namespace {

// `test.quick@1`: succeeds at once.
class quick_handler final : public extension::activity_handler {
public:
  auto execute(async::task_scope& /*owned_work*/, activity::activity_context /*context*/)
      -> async::task<activity::execution_result> override {
    co_return activity::execution_result{.status_        = activity::execution_status::succeeded,
                                         .result_json_   = R"({"ok":true})",
                                         .error_class_   = {},
                                         .error_message_ = {},
                                         .error_json_    = std::nullopt,
                                         .retry_after_   = std::nullopt};
  }
};

} // namespace

TEST_CASE("an idle daemon stays up while a step it serves waits for a slot of a pool", "[transport][idle][pool]") {
  auto executor   = async::thread_executor{};
  auto registry   = std::make_shared<extension::registry>();
  auto descriptor = extension::activity_descriptor{.namespace_               = "test",
                                                   .name_                    = "quick",
                                                   .contract_version_        = 1,
                                                   .input_schema_digest_     = std::string(64, '0'),
                                                   .result_schema_digest_    = std::string(64, '0'),
                                                   .result_nullable_         = false,
                                                   .effect_                  = store::activity_effect::pure,
                                                   .required_capabilities_   = {},
                                                   .max_concurrent_attempts_ = 4};
  REQUIRE(registry->register_extension(descriptor, [] { return std::make_unique<quick_handler>(); }, executor).has_value());
  REQUIRE(registry->authorize(descriptor.qualified_name(), {}).has_value());
  auto run_id = std::string{};
  auto served = served_daemon{
      idle_after(100ms), registry, [&run_id](served_daemon& daemon) {
        auto const set = std::vector<store::pool_definition>{{.name_ = "build", .capacity_ = 1}};
        REQUIRE(daemon.caller_->pools().configure(set, rt::utc_now()).has_value());
        REQUIRE(daemon.caller_->pools()
                    .request(store::pool_request{.holder_id_        = "elsewhere",
                                                 .label_            = "a command",
                                                 .uses_             = {{.pool_ = "build", .slots_ = 1}},
                                                 .now_              = rt::utc_now(),
                                                 .lease_expires_at_ = rt::utc_now() + std::chrono::minutes{5}})
                    .has_value());
        auto run = rt::start_script_run(
            *daemon.caller_, rt::script_start{.source_ = "return workflow.complete(workflow.activity('a', 'test.quick@1', '{}', "
                                                         "{uses = {build = 1}}))",
                                              .name_   = "pooled",
                                              .engine_version_ = "lua-5.5-v12",
                                              .principal_      = "owner",
                                              .auto_resume_    = true});
        REQUIRE(run.has_value());
        run_id             = run->id_;
        auto const until   = std::chrono::steady_clock::now() + 10s;
        auto       blocked = false;
        while (!blocked && std::chrono::steady_clock::now() < until) {
          std::this_thread::sleep_for(10ms);
          auto const listed = daemon.caller_->pools().list(rt::utc_now());
          blocked =
              listed && std::ranges::any_of(listed->front().waiters_, [](auto const& entry) { return entry.waits_for_slot_; });
        }
        REQUIRE(blocked);
      }};
  CHECK_FALSE(served.server_->wait_retiring(2s));
  REQUIRE(served.caller_->pools().release("elsewhere", rt::utc_now()).has_value());
  served.wait_until(run_id, store::run_status::completed);
  CHECK(served.server_->wait_retiring(10s));
}

TEST_CASE("a daemon without an idle exit never retires by itself, and retire() retires it", "[transport][idle]") {
  CHECK_FALSE(transport::serve_options{}.idle_exit_.has_value());
  CHECK(transport::default_idle_exit == 60s);
  CHECK(transport::retire_drain_deadline == 10s);
  auto served = served_daemon{};
  auto caller = client{served.server_->socket()};
  caller.hello("owner");
  CHECK_FALSE(served.server_->wait_retiring(1s));
  CHECK(std::filesystem::exists(served.server_->socket()));

  // An explicit stop goes through the same sequence, whatever the idle state.
  served.server_->retire();
  REQUIRE(served.server_->wait_retiring(5s));
  CHECK(served.server_->retiring());
  CHECK_FALSE(std::filesystem::exists(served.server_->socket()));
  CHECK(retiring_refusal(caller.call(1, "run.list")));
  served.server_->retire(); // idempotent
}

TEST_CASE("a sleeping run keeps its daemon up however far off its timer is, and a waking one does too", "[transport][idle]") {
  auto sleeping = std::string{};
  auto served   = served_daemon{idle_after(0ms), {}, [&sleeping](served_daemon& daemon) {
                                sleeping = daemon.start(R"lua(
workflow.sleep("week", 604800000)
return workflow.complete("{}")
)lua",
                                                        principal("owner"));
                                daemon.wait_until(sleeping, store::run_status::waiting_timer);
                                }};
  CHECK_FALSE(served.server_->wait_retiring(1500ms));
  CHECK(served.host_->idle().reason_ == rt::busy_reason::armed_timer);
  CHECK(std::filesystem::exists(served.server_->socket()));

  // Once the run no longer waits on the timer (cancelled here), nothing keeps the daemon up: with a cooldown of zero it
  // retires as soon as it is idle.
  auto caller = client{served.server_->socket()};
  caller.hello("owner");
  auto cancelled = caller.call(1, "run.cancel", std::format(R"({{"run_id":"{}","request_key":"stop"}})", sleeping));
  INFO(std::string{cancelled.outcome_.has_value() ? *cancelled.outcome_ : cancelled.outcome_.error().message_});
  REQUIRE(cancelled.outcome_.has_value());
  REQUIRE(served.server_->wait_retiring(10s));
}

TEST_CASE("a request in flight keeps the daemon up, and the cooldown runs from when it is answered", "[transport][idle]") {
  auto release  = std::make_shared<std::atomic_bool>(false);
  auto answered = std::make_shared<std::atomic<std::chrono::steady_clock::time_point>>();
  auto ops      = std::vector<transport::consumer_operation>{};
  ops.push_back(read_op("libraryapp.slow", [release, answered](transport::operation_context const&, std::string_view) {
    while (!release->load()) {
      std::this_thread::sleep_for(10ms);
    }
    answered->store(std::chrono::steady_clock::now());
    return std::expected<std::string, wire::failure>{"{}"};
  }));
  auto served = served_daemon{idle_after(1s, std::move(ops))};
  auto caller = client{served.server_->socket()};
  caller.hello("owner");
  caller.send(wire::request{.id_ = 1, .op_ = "libraryapp.slow", .args_json_ = "{}"});
  // Held past the cooldown, it keeps the daemon up.
  CHECK_FALSE(served.server_->wait_retiring(2500ms));
  release->store(true);
  auto response = caller.next();
  REQUIRE(response.has_value());
  REQUIRE(std::holds_alternative<wire::response>(*response));
  CHECK(std::get<wire::response>(*response).outcome_.has_value());
  REQUIRE(served.server_->wait_retiring(10s));
  CHECK(std::chrono::steady_clock::now() - answered->load() >= 1s);
}

TEST_CASE("an open consumer stream keeps the daemon up, and the cooldown runs from when the client cancels it",
          "[transport][idle][consumer]") {
  auto fixture = consumer_fixture{};
  auto served  = served_daemon{idle_after(1s, fixture.operations())};
  auto caller  = client{served.server_->socket()};
  caller.hello("owner");
  caller.send(wire::request{.id_ = 1, .op_ = "libraryapp.ticks", .args_json_ = R"({"count":0})"});
  // Open past the cooldown, it keeps the daemon up.
  CHECK_FALSE(served.server_->wait_retiring(2500ms));
  CHECK(std::filesystem::exists(served.server_->socket()));
  auto status = caller.call(2, "daemon.status");
  REQUIRE(status.outcome_.has_value());
  CHECK(field(*status.outcome_, "/reason") == R"("request_in_flight")");

  caller.send(wire::cancel{.id_ = 1});
  auto const cancelled_at = std::chrono::steady_clock::now();
  auto       cancelled    = caller.next();
  REQUIRE(cancelled.has_value());
  REQUIRE(std::holds_alternative<wire::stream_end>(*cancelled));
  CHECK(std::get<wire::stream_end>(*cancelled).reason_ == wire::end_reason::cancelled);
  REQUIRE(served.server_->wait_retiring(10s));
  CHECK(std::chrono::steady_clock::now() - cancelled_at >= 1s);
}

TEST_CASE("an open consumer stream keeps the daemon up until the server ends it, then the cooldown runs",
          "[transport][idle][consumer]") {
  auto finish = std::make_shared<std::atomic_bool>(false);
  auto ended  = std::make_shared<std::atomic<std::chrono::steady_clock::time_point>>();
  auto ops    = std::vector<transport::consumer_operation>{};
  ops.push_back(stream_op("libraryapp.watch", [finish, ended](transport::operation_context const&, std::string_view) {
    return std::expected<transport::stream_poll, wire::failure>{
        [finish, ended](transport::operation_context const&) -> std::expected<transport::stream_step, wire::failure> {
          if (!finish->load()) {
            return transport::stream_step{.events_ = {}, .more_ = false, .ended_ = false};
          }
          ended->store(std::chrono::steady_clock::now());
          return transport::stream_step{.events_ = {R"({"done":true})"}, .more_ = false, .ended_ = true};
        }};
  }));
  auto served = served_daemon{idle_after(1s, std::move(ops))};
  auto caller = client{served.server_->socket()};
  caller.hello("owner");
  caller.send(wire::request{.id_ = 1, .op_ = "libraryapp.watch", .args_json_ = "{}"});
  CHECK_FALSE(served.server_->wait_retiring(2500ms));
  CHECK(std::filesystem::exists(served.server_->socket()));

  finish->store(true);
  auto event = caller.next(5s);
  REQUIRE(event.has_value());
  REQUIRE(std::holds_alternative<wire::event>(*event));
  auto end = caller.next(5s);
  REQUIRE(end.has_value());
  REQUIRE(std::holds_alternative<wire::stream_end>(*end));
  CHECK(std::get<wire::stream_end>(*end).reason_ == wire::end_reason::terminal);
  REQUIRE(served.server_->wait_retiring(10s));
  CHECK(std::chrono::steady_clock::now() - ended->load() >= 1s);
}

TEST_CASE("retiring ends an open consumer stream shutdown with its cursor", "[transport][idle][consumer]") {
  auto fixture = consumer_fixture{};
  auto served  = served_daemon{idle_after(1s, fixture.operations())};
  auto caller  = client{served.server_->socket()};
  caller.hello("owner");
  caller.send(wire::request{.id_ = 1, .op_ = "libraryapp.ticks", .args_json_ = R"({"count":0})"});
  CHECK_FALSE(caller.next(200ms).has_value());
  served.server_->retire();
  REQUIRE(served.server_->wait_retiring(5s));
  auto end = caller.next();
  REQUIRE(end.has_value());
  REQUIRE(std::holds_alternative<wire::stream_end>(*end));
  CHECK(std::get<wire::stream_end>(*end).id_ == 1);
  CHECK(std::get<wire::stream_end>(*end).reason_ == wire::end_reason::shutdown);
  CHECK(std::get<wire::stream_end>(*end).cursor_ == 0);
}

TEST_CASE("work keeps the daemon up, and the cooldown restarts once it is done", "[transport][idle]") {
  auto served = served_daemon{idle_after(1s)};
  auto caller = client{served.server_->socket()};
  caller.hello("owner");
  // Started over the socket, the run is posted work and then a runnable evaluation: the daemon is busy, so the
  // cooldown starts again only after the run completes.
  constexpr auto napper = "workflow.sleep(\"nap\", 300)\nreturn workflow.complete(\"{}\")";
  auto started = caller.call(1, "run.start_script",
                             std::format(R"({{"name":"napper","source":{},"engine_version":"lua-5.5-v9","request_key":"nap"}})",
                                         json::writer{}.value(napper).finish().value()));
  INFO(std::string{started.outcome_.has_value() ? *started.outcome_ : started.outcome_.error().message_});
  REQUIRE(started.outcome_.has_value());
  auto const quoted = field(*started.outcome_, "/run/id");
  auto const run_id = quoted.substr(1, quoted.size() - 2);
  REQUIRE(served.server_->wait_retiring(10s));
  auto const run = served.caller_->workflows().run(run_id);
  REQUIRE(run.has_value());
  REQUIRE(run->has_value());
  CHECK((*run)->status_ == store::run_status::completed);
}

// ---------------------------------------------------------------------------
// the daemon's own operations and welcome fields

namespace {

auto status_of(client& caller, std::uint64_t id) -> std::string {
  auto status = caller.call(id, "daemon.status");
  INFO(std::string{status.outcome_.has_value() ? *status.outcome_ : status.outcome_.error().message_});
  REQUIRE(status.outcome_.has_value());
  return *status.outcome_;
}

auto hold_on(client& caller, std::uint64_t id, std::string_view reason) -> std::string {
  auto held = caller.call(id, "daemon.hold", std::format(R"({{"reason":"{}"}})", reason));
  INFO(std::string{held.outcome_.has_value() ? *held.outcome_ : held.outcome_.error().message_});
  REQUIRE(held.outcome_.has_value());
  auto const quoted = field(*held.outcome_, "/hold_id");
  return quoted.substr(1, quoted.size() - 2);
}

auto refused_with(wire::response const& response, wire::status code) -> bool {
  return !response.outcome_.has_value() && response.outcome_.error().code_ == code;
}

} // namespace

TEST_CASE("the contracts digest is SHA-256 over the sorted, distinct qualified names, one per line", "[transport][daemon]") {
  CHECK(transport::contracts_digest({}) == crypto::sha256_hex(""));
  auto const names = std::vector<std::string>{"media.probe@2", "a.b@1", "media.probe@2"};
  CHECK(transport::contracts_digest(names) == crypto::sha256_hex("a.b@1\nmedia.probe@2\n"));
  auto const reordered = std::vector<std::string>{"a.b@1", "media.probe@2"};
  CHECK(transport::contracts_digest(reordered) == transport::contracts_digest(names));
  CHECK(transport::contracts_digest(std::vector<std::string>{"a.b@2"}) !=
        transport::contracts_digest(std::vector<std::string>{"a.b@1"}));
}

TEST_CASE("welcome names the daemon's server and digests the contracts it serves, its workers' too", "[transport][daemon]") {
  auto served = worker_daemon{};
  CHECK(std::ranges::equal(served.daemon_->host_->contract_names(), std::vector<std::string>{"test.remote@1"}));
  auto caller  = client{served.socket()};
  auto welcome = caller.hello("app");
  CHECK(welcome.contracts_ == crypto::sha256_hex("test.remote@1\n"));
  CHECK(welcome.server_ == std::format("centurion-engine {}", welcome.engine_));

  // A consumer binary names itself.
  auto options    = transport::serve_options{};
  options.server_ = "libraryapp 3.2.0";
  auto named      = served_daemon{std::move(options)};
  auto other      = client{named.server_->socket()};
  CHECK(other.hello("app").server_ == "libraryapp 3.2.0");
  CHECK(field(status_of(other, 1), "/server") == R"("libraryapp 3.2.0")");
}

TEST_CASE("daemon.status reports the mode, cooldown, uptime, holds and why the daemon is not retiring", "[transport][daemon]") {
  {
    auto served = served_daemon{};
    auto caller = client{served.server_->socket()};
    caller.hello("owner");
    auto const status = status_of(caller, 1);
    CHECK(field(status, "/mode") == R"("long_running")");
    CHECK(field(status, "/idle_exit_ms") == "null");
    CHECK(field(status, "/reason") == R"("long_running")");
    CHECK(field(status, "/pid") == std::to_string(::getpid()));
    CHECK(field(status, "/connections") == "1");
    CHECK(field(status, "/holds") == "[]");
    CHECK(field(status, "/contracts") == std::format(R"("{}")", crypto::sha256_hex("")));
    CHECK(std::stoull(field(status, "/uptime_ms")) < 60'000);
    // Its args are closed, as every operation's are.
    CHECK(refused_with(caller.call(2, "daemon.status", R"({"verbose":true})"), wire::status::invalid));
    CHECK(refused_with(caller.call(3, "daemon.restart"), wire::status::invalid));
  }
  {
    // Idle, it waits out its cooldown, and says how long is left.
    auto served = served_daemon{idle_after(60s)};
    auto caller = client{served.server_->socket()};
    caller.hello("owner");
    auto status   = std::string{};
    auto deadline = std::chrono::steady_clock::now() + 10s;
    while (std::chrono::steady_clock::now() < deadline) {
      status = status_of(caller, 1);
      if (field(status, "/reason") == R"("within_cooldown")") {
        break;
      }
      std::this_thread::sleep_for(20ms);
    }
    CHECK(field(status, "/mode") == R"("on_demand")");
    CHECK(field(status, "/idle_exit_ms") == "60000");
    REQUIRE(field(status, "/reason") == R"("within_cooldown")");
    auto const left = std::stoull(field(status, "/retires_in_ms"));
    CHECK(left > 50'000);
    CHECK(left <= 60'000);
  }
  {
    // A sleeping run keeps it up: an armed timer.
    auto served = served_daemon{idle_after(0ms), {}, [](served_daemon& daemon) {
                                  auto const sleeping = daemon.start(R"lua(
workflow.sleep("week", 604800000)
return workflow.complete("{}")
)lua",
                                                                     principal("owner"));
                                  daemon.wait_until(sleeping, store::run_status::waiting_timer);
                                }};
    auto caller = client{served.server_->socket()};
    caller.hello("owner");
    auto status   = std::string{};
    auto deadline = std::chrono::steady_clock::now() + 10s;
    while (std::chrono::steady_clock::now() < deadline) {
      status = status_of(caller, 1);
      if (field(status, "/reason") == R"("armed_timer")") {
        break;
      }
      std::this_thread::sleep_for(20ms);
    }
    CHECK(field(status, "/reason") == R"("armed_timer")");
  }
}

TEST_CASE("a hold keeps an idle daemon up, is listed, and the cooldown runs again from its release", "[transport][daemon]") {
  auto served = served_daemon{idle_after(500ms)};
  auto viewer = client{served.server_->socket()};
  viewer.hello("explorer");
  auto const first  = hold_on(viewer, 1, "explorer: 2 browser connections");
  auto const second = hold_on(viewer, 2, "explorer: a request");
  CHECK(first != second);
  CHECK_FALSE(served.server_->wait_retiring(1500ms));

  auto const status = status_of(viewer, 3);
  CHECK(field(status, "/reason") == R"("held")");
  CHECK(field(status, "/holds/0/id") == std::format(R"("{}")", first));
  CHECK(field(status, "/holds/0/reason") == R"("explorer: 2 browser connections")");
  CHECK(field(status, "/holds/0/principal") == std::format(R"("{}")", principal("explorer")));
  CHECK(field(status, "/holds/0/since").ends_with(R"(Z")"));
  CHECK(field(status, "/holds/1/id") == std::format(R"("{}")", second));

  // Releasing one of two keeps it held; releasing the last starts the full cooldown from then.
  CHECK(viewer.call(4, "daemon.release", std::format(R"({{"hold_id":"{}"}})", first)).outcome_ == R"({"released":true})");
  CHECK_FALSE(served.server_->wait_retiring(1s));
  CHECK(field(status_of(viewer, 5), "/reason") == R"("held")");
  auto const released = std::chrono::steady_clock::now();
  CHECK(viewer.call(6, "daemon.release", std::format(R"({{"hold_id":"{}"}})", second)).outcome_ == R"({"released":true})");
  REQUIRE(served.server_->wait_retiring(10s));
  CHECK(std::chrono::steady_clock::now() - released >= 500ms);
  CHECK_FALSE(served.server_->stop_requested());
  // A retiring daemon refuses a new hold as it refuses any request.
  CHECK(retiring_refusal(viewer.call(7, "daemon.hold", R"({"reason":"late"})")));
}

TEST_CASE("a hold lives no longer than its connection", "[transport][daemon]") {
  auto served = served_daemon{idle_after(300ms)};
  auto other  = client{served.server_->socket()};
  other.hello("owner");
  {
    auto viewer = client{served.server_->socket()};
    viewer.hello("explorer");
    hold_on(viewer, 1, "one");
    hold_on(viewer, 2, "two");
    CHECK_FALSE(served.server_->wait_retiring(1s));
    CHECK(field(status_of(other, 1), "/holds/1/reason") == R"("two")");
  }
  // The viewer closed without releasing: both holds go with it, and the daemon retires a cooldown later.
  auto const closed = std::chrono::steady_clock::now();
  REQUIRE(served.server_->wait_retiring(10s));
  CHECK(std::chrono::steady_clock::now() - closed >= 300ms);
}

TEST_CASE("a connection releases only its own holds, and holds' args are checked", "[transport][daemon]") {
  auto served = served_daemon{idle_after(60s)};
  auto viewer = client{served.server_->socket()};
  viewer.hello("explorer");
  auto other = client{served.server_->socket()};
  other.hello("explorer"); // the same principal on another connection still holds nothing there
  auto const held = hold_on(viewer, 1, "mine");
  CHECK(refused_with(other.call(1, "daemon.release", std::format(R"({{"hold_id":"{}"}})", held)), wire::status::not_found));
  CHECK(refused_with(viewer.call(2, "daemon.release", R"({"hold_id":"hold-999"})"), wire::status::not_found));
  CHECK(refused_with(viewer.call(3, "daemon.release", "{}"), wire::status::invalid));
  CHECK(refused_with(viewer.call(4, "daemon.hold", R"({"why":"x"})"), wire::status::invalid));
  CHECK(refused_with(
      viewer.call(5, "daemon.hold", std::format(R"({{"reason":"{}"}})", std::string(transport::max_hold_reason_bytes + 1, 'r'))),
      wire::status::invalid));
  CHECK(field(status_of(other, 2), "/holds/0/id") == std::format(R"("{}")", held));
  // A reason is optional; a connection's holds are bounded.
  auto request = std::uint64_t{10};
  for (std::size_t taken = 1; taken < transport::max_holds_per_connection; ++taken) {
    REQUIRE(viewer.call(request++, "daemon.hold").outcome_.has_value());
  }
  CHECK(refused_with(viewer.call(request++, "daemon.hold"), wire::status::resource_exhausted));
  CHECK(viewer.call(request, "daemon.release", std::format(R"({{"hold_id":"{}"}})", held)).outcome_.has_value());
}

TEST_CASE("daemon.stop retires a long-running, held daemon from any scope of its uid, and answers before it retires",
          "[transport][daemon]") {
  auto       served = served_daemon{};
  auto const parked = served.start(waits_for_signal, principal("owner"));
  served.wait_until(parked, store::run_status::waiting_signal);
  auto viewer = client{served.server_->socket()};
  viewer.hello("owner");
  hold_on(viewer, 1, "explorer: 1 browser connection");
  viewer.send(wire::request{.id_ = 2, .op_ = "run.follow", .args_json_ = std::format(R"({{"run_id":"{}"}})", parked)});

  // Stopping is the uid's, not a scope's: a caller with scope `default`, which owns nothing here, may stop it.
  auto stopper = client{served.server_->socket()};
  stopper.hello("default");
  CHECK(refused_with(stopper.call(1, "daemon.stop", R"({"force":true})"), wire::status::invalid));
  CHECK_FALSE(served.server_->retiring());
  CHECK(stopper.call(2, "daemon.stop").outcome_ == R"({"retiring":true})");
  REQUIRE(served.server_->wait_retiring(5s));
  CHECK(served.server_->stop_requested());
  CHECK_FALSE(std::filesystem::exists(served.server_->socket()));

  // The holder's follow ends shutdown, and every new request is refused as retiring, a second stop too.
  auto ended = false;
  while (!ended) {
    auto message = viewer.next();
    REQUIRE(message.has_value());
    if (auto const* end = std::get_if<wire::stream_end>(&*message)) {
      CHECK(end->id_ == 2);
      CHECK(end->reason_ == wire::end_reason::shutdown);
      ended = true;
    }
  }
  CHECK(retiring_refusal(viewer.call(3, "daemon.status")));
  CHECK(retiring_refusal(stopper.call(3, "daemon.stop")));
  // The parked run is untouched; the next daemon recovers it.
  auto const run = served.caller_->workflows().run(parked);
  REQUIRE(run.has_value());
  REQUIRE(run->has_value());
  CHECK((*run)->status_ == store::run_status::waiting_signal);
}

namespace {

namespace telemetry = centurion::engine::telemetry;

// Keeps the spans and metric points a pipeline sends it.
struct telemetry_record {
  std::mutex                           mutex_;
  std::vector<telemetry::span>         spans_;
  std::vector<telemetry::metric_point> metrics_;
};

class telemetry_recorder final : public telemetry::exporter {
  std::shared_ptr<telemetry_record> _into;

public:
  explicit telemetry_recorder(std::shared_ptr<telemetry_record> into) : _into(std::move(into)) {
  }
  auto export_spans(std::span<telemetry::span const> batch, std::chrono::steady_clock::time_point /*deadline*/) -> bool override {
    std::scoped_lock const lock{_into->mutex_};
    _into->spans_.insert(_into->spans_.end(), batch.begin(), batch.end());
    return true;
  }
  auto export_metrics(std::span<telemetry::metric_point const> batch, std::chrono::steady_clock::time_point /*deadline*/)
      -> bool override {
    std::scoped_lock const lock{_into->mutex_};
    _into->metrics_.insert(_into->metrics_.end(), batch.begin(), batch.end());
    return true;
  }
  auto export_logs(std::span<telemetry::log_record const> /*batch*/, std::chrono::steady_clock::time_point /*deadline*/)
      -> bool override {
    return true;
  }
};

auto attribute_text(telemetry::attributes const& attributes, std::string_view key) -> std::string {
  for (auto const& attribute : attributes) {
    if (attribute.key_ == key) {
      if (auto const* value = std::get_if<std::string>(&attribute.value_)) {
        return *value;
      }
    }
  }
  return {};
}

} // namespace

TEST_CASE("each daemon request ends a daemon.request span and its duration, by operation and error code",
          "[transport][telemetry]") {
  auto recorded = std::make_shared<telemetry_record>();
  auto pipeline = std::make_shared<telemetry::pipeline>(std::make_unique<telemetry_recorder>(recorded));
  telemetry::install(pipeline);
  auto served_run = std::string{};
  {
    auto       served = served_daemon{};
    auto const run    = served.start(waits_for_signal, principal("alice"));
    served_run        = run;
    served.wait_until(run, store::run_status::waiting_signal);
    {
      auto alice = client{served.server_->socket()};
      alice.hello("alice");
      REQUIRE(alice.call(1, "run.list").outcome_.has_value());
      auto const missing = alice.call(2, "run.get", R"({"run_id":"01a248f8-b455-7ae6-9b02-f01a5a8a1e7d"})");
      REQUIRE_FALSE(missing.outcome_.has_value());
      REQUIRE(alice.call(4, "run.get", std::format(R"({{"run_id":"{}"}})", run)).outcome_.has_value());
      // A follow's span ends with its stream.
      alice.send(wire::request{.id_ = 3, .op_ = "run.follow", .args_json_ = std::format(R"({{"run_id":"{}"}})", run)});
      while (auto message = alice.next(1s)) {
        REQUIRE(std::holds_alternative<wire::event>(*message));
      }
      alice.send(wire::cancel{.id_ = 3});
      auto ended = alice.next();
      REQUIRE(ended.has_value());
      REQUIRE(std::holds_alternative<wire::stream_end>(*ended));
    }
    REQUIRE(pipeline->flush(5s));
  }
  REQUIRE(pipeline->flush(5s));
  telemetry::install({});
  pipeline->shutdown();

  std::scoped_lock const lock{recorded->mutex_};
  auto const             request_span = [&](std::string_view op) {
    return std::ranges::find_if(recorded->spans_, [op](telemetry::span const& item) {
      return item.name_ == "daemon.request" && attribute_text(item.attributes_, "operation") == op;
    });
  };
  auto const listed = request_span("run.list");
  REQUIRE(listed != recorded->spans_.end());
  CHECK(listed->kind_ == telemetry::span_kind::server);
  CHECK(attribute_text(listed->attributes_, "error_code") == "ok");
  auto const got = request_span("run.get");
  REQUIRE(got != recorded->spans_.end());
  CHECK(attribute_text(got->attributes_, "error_code") == "not_found");
  CHECK(got->status_ == telemetry::span_status::error);
  CHECK(request_span("run.follow") != recorded->spans_.end());

  // A request that names a run is in the run's trace, under the run's span; one that names none, or a run that
  // does not exist, has a trace of its own and no parent.
  auto const named_run = std::ranges::find_if(recorded->spans_, [&](telemetry::span const& item) {
    return item.name_ == "daemon.request" && attribute_text(item.attributes_, "operation") == "run.get" &&
           attribute_text(item.attributes_, "error_code") == "ok";
  });
  REQUIRE(named_run != recorded->spans_.end());
  CHECK(named_run->trace_id_ == telemetry::trace_id_of(served_run));
  CHECK(named_run->parent_span_id_ == telemetry::span_id_of(served_run, 0));
  CHECK_FALSE(listed->parent_span_id_.has_value());
  CHECK(listed->trace_id_ != named_run->trace_id_);
  CHECK_FALSE(got->parent_span_id_.has_value());
  auto const followed = request_span("run.follow");
  CHECK(followed->trace_id_ == telemetry::trace_id_of(served_run));
  CHECK(followed->parent_span_id_ == telemetry::span_id_of(served_run, 0));

  auto const metric = [&](std::string_view name) {
    return std::ranges::count_if(recorded->metrics_,
                                 [name](telemetry::metric_point const& point) { return point.name_ == name; });
  };
  CHECK(metric("engine.daemon.request.duration") >= 3);
  CHECK(metric("engine.follow.lag") >= 1);
  // The connection opened and closed.
  auto net = 0.0;
  for (auto const& point : recorded->metrics_) {
    if (point.name_ == "engine.daemon.connections") {
      net += point.value_;
    }
  }
  CHECK(metric("engine.daemon.connections") >= 2);
  CHECK(net == 0.0);
}

TEST_CASE("the question of a held start takes no answer over the socket", "[transport][mutations][held]") {
  auto        served = served_daemon{};
  auto const& root   = served.space_.path_;
  auto const  dir    = root / "bundles" / "asks";
  std::filesystem::create_directories(dir);
  std::ofstream(dir / "bundle.json") << centurion::engine::testing::manifest_text(
      {.name_ = "asks", .principals_ = R"(["alice"])"});
  std::ofstream(dir / "main.lua") << R"lua(return workflow.complete("{}"))lua";

  auto options         = rt::runtime_options{};
  options.database_    = {.path_ = served.space_.database()};
  options.start_check_ = [](rt::start_subject const&) -> std::expected<std::optional<rt::start_question>, std::string> {
    return rt::start_question{.prompt_ = "May this run start?"};
  };
  auto checking = rt::runtime::open(std::move(options));
  REQUIRE(checking.has_value());
  REQUIRE(rt::install_bundles(
              checking->bundles(), root / "bundles", [&checking] { return checking->new_identifier(); }, rt::utc_now())
              .has_value());
  auto run = rt::start_bundle_run(*checking, rt::bundle_start{.name_ = "asks", .principal_ = "alice", .request_key_ = "start"});
  INFO((run ? std::string_view{} : run.error().message()));
  REQUIRE(run.has_value());

  auto alice = client{served.server_->socket()};
  alice.hello("alice");
  auto listed = alice.call(1, "interaction.list");
  REQUIRE(listed.outcome_.has_value());
  CHECK(field(*listed.outcome_, "/interactions/0/held_start") == "true");
  auto const id = field(*listed.outcome_, "/interactions/0/id");
  auto       answered =
      alice.call(2, "interaction.answer", std::format(R"({{"interaction_id":{},"answer":"approve","request_key":"a"}})", id));
  REQUIRE_FALSE(answered.outcome_.has_value());
  CHECK(answered.outcome_.error().code_ == wire::status::conflict);
  CHECK(answered.outcome_.error().details_json_ == R"({"reason":"held_start"})");
  CHECK(answered.outcome_.error().message_ ==
        "this question is about a run's start: the host that asked settles it, or cancel the run");
  auto got = alice.call(3, "run.get", std::format(R"({{"run_id":"{}"}})", run->id_));
  REQUIRE(got.outcome_.has_value());
  CHECK(field(*got.outcome_, "/run/status") == R"("waiting_user")");
}
