// The daemon client against a real server (ADR-0014's conformance test): connect, call, follow, serve as a remote
// worker, and refusals.
#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

import std;
import centurion.engine.async;
import centurion.engine.client;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.engine.transport;
import centurion.engine.wire;

namespace {

namespace async     = centurion::engine::async;
namespace client    = centurion::engine::client;
namespace extension = centurion::engine::extension;
namespace json      = centurion::engine::json;
namespace rt        = centurion::engine::runtime;
namespace store     = centurion::engine::store;
namespace transport = centurion::engine::transport;
namespace wire      = centurion::engine::wire;

using namespace std::chrono_literals;

// A daemon over a file in a short directory, and a second runtime that acts as another process would.
struct served_daemon {
  std::filesystem::path                 directory_;
  std::optional<transport::daemon_lock> lock_{};
  std::optional<rt::runtime>            host_{};
  std::optional<transport::server>      server_{};
  std::optional<rt::runtime>            caller_{};

  explicit served_daemon(transport::serve_options options = {}, std::shared_ptr<extension::registry> extensions = {}) {
    auto pattern = std::string{"/tmp/cec-XXXXXX"};
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    directory_    = pattern;
    auto database = directory_ / "engine.db";
    auto locked   = transport::daemon_lock::acquire(database);
    REQUIRE(locked.has_value());
    lock_.emplace(std::move(*locked));
    auto opened = rt::runtime::open(rt::runtime_options{.database_ = {.path_ = database}, .extensions_ = extensions});
    REQUIRE(opened.has_value());
    host_.emplace(std::move(*opened));
    REQUIRE(host_->recover().has_value());
    REQUIRE(host_->start().has_value());
    auto started = transport::server::start(*host_, *lock_, std::move(options));
    REQUIRE(started.has_value());
    server_.emplace(std::move(*started));
    auto other = rt::runtime::open(rt::runtime_options{.database_ = {.path_ = database}, .extensions_ = extensions});
    REQUIRE(other.has_value());
    caller_.emplace(std::move(*other));
  }
  served_daemon(served_daemon const&)                    = delete;
  auto operator=(served_daemon const&) -> served_daemon& = delete;
  ~served_daemon() {
    caller_.reset();
    server_.reset();
    if (host_) {
      static_cast<void>(host_->stop());
    }
    host_.reset();
    lock_.reset();
    auto ignored = std::error_code{};
    std::filesystem::remove_all(directory_, ignored);
  }

  [[nodiscard]] auto socket() const -> std::filesystem::path {
    return server_->socket();
  }

  auto start(std::string_view scope) -> std::string {
    auto run = rt::start_script_run(*caller_,
                                    rt::script_start{.source_ = R"lua(return workflow.complete(workflow.receive("go", "go")))lua",
                                                     .name_   = "waiter",
                                                     .engine_version_ = "lua-5.5-v9",
                                                     .input_json_     = "{}",
                                                     .principal_      = std::string{scope},
                                                     .auto_resume_    = true,
                                                     .budget_         = {}});
    REQUIRE(run.has_value());
    return run->id_;
  }

  auto signal(std::string const& run_id, std::string_view scope) -> void {
    auto sent = caller_->signal(rt::signal_send{.run_id_       = run_id,
                                                .name_         = "go",
                                                .payload_json_ = R"({"done":true})",
                                                .principal_    = std::string{scope},
                                                .lineage_ref_  = std::nullopt,
                                                .request_key_  = {}});
    REQUIRE(sent.has_value());
  }
};

auto sequence_of(std::string_view event_json) -> std::uint64_t {
  auto document = json::document::parse(event_json);
  REQUIRE(document.has_value());
  auto value = document->at_key("sequence").and_then([](json::value found) { return found.get<std::uint64_t>(); });
  REQUIRE(value.has_value());
  return *value;
}

} // namespace

TEST_CASE("the client connects, handshakes and calls operations", "[client]") {
  auto served = served_daemon{};
  auto opened = client::connection::open(served.socket(), {.scope_ = "app", .client_ = "client-test", .timeout_ = 5s});
  REQUIRE(opened.has_value());
  CHECK(opened->welcome().protocol_ == wire::protocol_version);
  CHECK(opened->welcome().principal_ == "app");

  auto listed = opened->call("run.list");
  REQUIRE(listed.has_value());
  CHECK(*listed == R"({"runs":[],"next":null})");

  auto unknown = opened->call("run.teleport");
  REQUIRE_FALSE(unknown.has_value());
  CHECK(unknown.error().code() == client::error_code::invalid);
  CHECK(unknown.error().message() == R"(unknown op "run.teleport")");

  // The connection stays usable after a refusal.
  CHECK(opened->call("activity.pending").has_value());
}

TEST_CASE("the client reports no daemon, and refuses a bad scope before connecting", "[client]") {
  auto missing = client::connection::open("/tmp/no-such-daemon.sock");
  REQUIRE_FALSE(missing.has_value());
  CHECK(missing.error().code() == client::error_code::connect);

  auto served = served_daemon{};
  auto bad    = client::connection::open(served.socket(), {.scope_ = "Not A Scope", .client_ = "client-test", .timeout_ = 5s});
  REQUIRE_FALSE(bad.has_value());
  CHECK(bad.error().code() == client::error_code::invalid);
}

TEST_CASE("the client follows a run to its end, in order, through a signal", "[client][follow]") {
  auto       served = served_daemon{};
  auto const run    = served.start("owner");
  auto       opened = client::connection::open(served.socket(), {.scope_ = "owner", .client_ = "client-test", .timeout_ = 5s});
  REQUIRE(opened.has_value());

  auto received  = std::vector<std::uint64_t>{};
  auto signalled = false;
  auto ended     = opened->follow(run, 0, true, [&](std::string_view event) {
    received.push_back(sequence_of(event));
    // Once the run waits on its receive, send the signal from the other connection; the rest is pushed.
    if (!signalled && event.contains(R"("type":"signal.requested")")) {
      signalled = true;
      served.signal(run, "owner");
    }
    return true;
  });
  REQUIRE(ended.has_value());
  CHECK(ended->reason_ == wire::end_reason::terminal);
  REQUIRE_FALSE(received.empty());
  CHECK(ended->cursor_ == received.back());
  for (std::size_t index = 0; index < received.size(); ++index) {
    CHECK(received[index] == index + 1);
  }
  auto got = opened->call("run.get", std::format(R"({{"run_id":"{}"}})", run));
  REQUIRE(got.has_value());
  CHECK(got->contains(R"("status":"completed")"));
  CHECK(got->contains(R"("result":{"done":true})"));
}

TEST_CASE("a follow is refused for another principal's run, and the caller can cancel its own", "[client][follow]") {
  auto       served = served_daemon{};
  auto const run    = served.start("owner");

  auto stranger = client::connection::open(served.socket(), {.scope_ = "stranger", .client_ = "client-test", .timeout_ = 5s});
  REQUIRE(stranger.has_value());
  auto refused = stranger->follow(run, 0, true, [](std::string_view) { return true; });
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code() == client::error_code::not_found);

  auto owner = client::connection::open(served.socket(), {.scope_ = "owner", .client_ = "client-test", .timeout_ = 5s});
  REQUIRE(owner.has_value());
  auto cancelled = owner->follow(run, 0, false, [](std::string_view) { return false; });
  REQUIRE(cancelled.has_value());
  CHECK(cancelled->reason_ == wire::end_reason::cancelled);
  CHECK(cancelled->cursor_ >= 1);
  // The stream is over, and the connection still answers.
  CHECK(owner->call("run.list").has_value());
}

TEST_CASE("a worker registers, claims, publishes, heartbeats and completes an attempt (ADR-0028)", "[client][worker]") {
  auto proxies  = std::make_unique<async::thread_executor>();
  auto registry = std::make_shared<extension::registry>();
  auto hub      = transport::worker_hub::create({extension::activity_descriptor{.namespace_            = "test",
                                                                                .name_                 = "remote",
                                                                                .contract_version_     = 1,
                                                                                .input_schema_digest_  = std::string(64, '0'),
                                                                                .result_schema_digest_ = std::string(64, '0'),
                                                                                .result_nullable_      = false,
                                                                                .effect_ = store::activity_effect::idempotent,
                                                                                .required_capabilities_   = {},
                                                                                .max_concurrent_attempts_ = 1}},
                                                *registry, *proxies, 30s);
  REQUIRE(hub.has_value());
  auto options     = transport::serve_options{};
  options.workers_ = std::move(*hub);
  auto served      = served_daemon{std::move(options), registry};
  auto run         = rt::start_script_run(
      *served.caller_,
      rt::script_start{.source_         = R"lua(return workflow.complete(workflow.activity("a", "test.remote@1", '{"n":2}')))lua",
                       .name_           = "remote",
                       .engine_version_ = "lua-5.5-v9",
                       .input_json_     = "{}",
                       .principal_      = "app",
                       .auto_resume_    = true,
                       .budget_         = {}});
  REQUIRE(run.has_value());

  auto refused = client::worker::open(served.socket(), "w", {"test.other@1"});
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code() == client::error_code::invalid);

  auto worker = client::worker::open(served.socket(), "w", {"test.remote@1"});
  REQUIRE(worker.has_value());
  CHECK(worker->lease() == 30s);
  auto       claimed  = std::vector<client::attempt>{};
  auto const deadline = std::chrono::steady_clock::now() + 10s;
  while (claimed.empty() && std::chrono::steady_clock::now() < deadline) {
    auto some = worker->claim(1, 1s);
    REQUIRE(some.has_value());
    claimed = std::move(*some);
  }
  REQUIRE(claimed.size() == 1);
  auto const& attempt = claimed.front();
  CHECK(attempt.contract_ == "test.remote@1");
  CHECK(attempt.run_id_ == run->id_);
  CHECK(attempt.number_ == 1);
  CHECK(attempt.input_json_ == R"({"n":2})");
  CHECK(attempt.evidence_.empty());

  CHECK(worker->publish(attempt.fence_, "intent", "op", R"({"n":2})") == false);
  CHECK(worker->publish(attempt.fence_, "intent", "op", R"({"n":2})") == true);
  auto bad = worker->publish(attempt.fence_, "checkpoint", "op.1", "not json");
  REQUIRE_FALSE(bad.has_value());
  CHECK(bad.error().code() == client::error_code::invalid);
  CHECK(worker->heartbeat(attempt.fence_) == false);
  CHECK(worker->complete(attempt.fence_, R"({"doubled":4})") == false);
  CHECK(worker->complete(attempt.fence_, R"({"doubled":4})") == true);
  auto late = worker->fail(
      attempt.fence_,
      client::failure{.error_class_ = "late", .message_ = "too late", .retryable_ = false, .error_json_ = std::nullopt});
  REQUIRE_FALSE(late.has_value());
  CHECK(late.error().code() == client::error_code::fenced);

  auto const settled = served.host_->run_until_settled(run->id_, 10s);
  REQUIRE(settled.has_value());
  REQUIRE(settled->run_.has_value());
  CHECK(settled->run_->result_json_ == R"({"doubled":4})");
}

TEST_CASE("a worker is refused by a daemon that accepts no remote contracts", "[client][worker]") {
  auto served  = served_daemon{};
  auto refused = client::worker::open(served.socket(), "w", {"test.remote@1"});
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code() == client::error_code::unsupported);
}
