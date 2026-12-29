// The daemon client against a real server (the protocol's conformance test): connect, call, follow, serve as a remote
// worker, and refusals.
#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

import std;
import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.client;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.engine.transport;
import centurion.engine.wire;

namespace {

namespace activity  = centurion::engine::activity;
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

  explicit served_daemon(transport::serve_options options = {}, std::shared_ptr<extension::registry> extensions = {},
                         std::chrono::milliseconds lease = 30s) {
    auto pattern = std::string{"/tmp/cec-XXXXXX"};
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    directory_    = pattern;
    auto database = directory_ / "engine.db";
    auto locked   = transport::daemon_lock::acquire(database);
    REQUIRE(locked.has_value());
    lock_.emplace(std::move(*locked));
    auto options_of_host                = rt::runtime_options{.database_ = {.path_ = database}, .extensions_ = extensions};
    options_of_host.lease_duration_     = lease;
    options_of_host.heartbeat_interval_ = lease / 3;
    auto opened                         = rt::runtime::open(std::move(options_of_host));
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

TEST_CASE("a worker registers, claims, publishes, heartbeats and completes an attempt", "[client][worker]") {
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

TEST_CASE("the client's daemon paths and defaults are the transport's", "[client][on-demand]") {
  auto const database = std::filesystem::path{"/tmp/some/engine.db"};
  CHECK(client::daemon_socket(database) == transport::socket_path(database));
  CHECK(client::daemon_log(database) == std::filesystem::path{"/tmp/some/engine.db.serve.log"});
  CHECK(client::default_idle_exit == transport::default_idle_exit);
  CHECK(client::default_daemon_wait == 10s);
}

TEST_CASE("start_or_join joins a daemon that serves, starting nothing, and checks it is compatible", "[client][on-demand]") {
  auto served   = served_daemon{transport::serve_options{.server_ = "libraryapp 3.2.0"}};
  auto database = served.directory_ / "engine.db";
  // A command that can't run proves nothing was started.
  auto options            = client::start_options{.database_ = database, .command_ = {"/no/such/daemon", "serve"}};
  options.connect_.scope_ = "app";

  auto joined = client::start_or_join(options);
  REQUIRE(joined.has_value());
  CHECK(joined->welcome().server_ == "libraryapp 3.2.0");
  CHECK(joined->welcome().principal_ == "app");
  CHECK_FALSE(std::filesystem::exists(client::daemon_log(database)));

  options.server_    = "libraryapp 3.2.0";
  options.contracts_ = joined->welcome().contracts_;
  CHECK(client::start_or_join(options).has_value());

  options.server_   = "libraryapp 3.3.0";
  auto other_server = client::start_or_join(options);
  REQUIRE_FALSE(other_server.has_value());
  CHECK(other_server.error().code() == client::error_code::conflict);
  CHECK(other_server.error().message().find(R"(is "libraryapp 3.2.0", not "libraryapp 3.3.0")") != std::string::npos);
  CHECK(other_server.error().message().find("serve stop --database") != std::string::npos);

  options.server_      = "libraryapp 3.2.0";
  options.contracts_   = std::string(64, '0');
  auto other_contracts = client::start_or_join(options);
  REQUIRE_FALSE(other_contracts.has_value());
  CHECK(other_contracts.error().code() == client::error_code::conflict);
  CHECK(other_contracts.error().message().find("serves contracts") != std::string::npos);

  // A required schema: the daemon sends its own, and the same check guards a connection made with `open`.
  options.contracts_.reset();
  options.schema_ = joined->welcome().schema_;
  CHECK(joined->welcome().schema_ > 0);
  CHECK(client::check_compatible(*joined, options).has_value());
  options.schema_   = joined->welcome().schema_ + 1;
  auto other_schema = client::check_compatible(*joined, options);
  REQUIRE_FALSE(other_schema.has_value());
  CHECK(other_schema.error().code() == client::error_code::conflict);
  CHECK(other_schema.error().message().find("serves schema") != std::string::npos);
  CHECK(other_schema.error().message().find("serve stop --database") != std::string::npos);

  // The daemon is still the same one: a mismatch never replaces it.
  CHECK(client::connection::open(served.socket()).has_value());
}

TEST_CASE("start_or_join reports a daemon command that can't run, and one that never answers", "[client][on-demand]") {
  auto pattern = std::string{"/tmp/cec-XXXXXX"};
  REQUIRE(::mkdtemp(pattern.data()) != nullptr);
  auto const directory = std::filesystem::path{pattern};
  auto const database  = directory / "engine.db";

  auto refused = client::start_or_join({.database_ = database, .command_ = {}});
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code() == client::error_code::invalid);

  auto missing = client::start_or_join({.database_ = database, .command_ = {"/no/such/daemon", "serve"}});
  REQUIRE_FALSE(missing.has_value());
  CHECK(missing.error().code() == client::error_code::unavailable);
  CHECK(missing.error().message().starts_with("cannot run the daemon command /no/such/daemon:"));

  // `true` runs and exits at once: no daemon ever answers, so the wait ends and the error names the log.
  auto const begun  = std::chrono::steady_clock::now();
  auto       silent = client::start_or_join({.database_ = database, .command_ = {"true"}, .wait_ = 300ms});
  REQUIRE_FALSE(silent.has_value());
  CHECK(std::chrono::steady_clock::now() - begun >= 300ms);
  CHECK(silent.error().code() == client::error_code::unavailable);
  CHECK(silent.error().message().find("within 300ms") != std::string::npos);
  CHECK(silent.error().message().ends_with(client::daemon_log(database).string()));
  CHECK(std::filesystem::exists(client::daemon_log(database)));

  auto ignored = std::error_code{};
  std::filesystem::remove_all(directory, ignored);
}

TEST_CASE("a hold keeps the daemon held while it lives, and releases on destruction", "[client][on-demand]") {
  auto served  = served_daemon{};
  auto watcher = client::connection::open(served.socket());
  REQUIRE(watcher.has_value());
  auto holds = [&watcher] {
    auto status = watcher->call("daemon.status");
    REQUIRE(status.has_value());
    auto document = json::document::parse(*status);
    REQUIRE(document.has_value());
    auto listed = document->at_key("holds").and_then([](json::value found) { return found.get_array(); });
    REQUIRE(listed.has_value());
    return listed->size();
  };
  {
    auto opened = client::connection::open(served.socket());
    REQUIRE(opened.has_value());
    auto held = client::hold::take(std::move(*opened), "client test: a person is looking");
    REQUIRE(held.has_value());
    CHECK(held->id().starts_with("hold-"));
    CHECK(holds() == 1);

    auto moved = std::move(*held);
    CHECK(held->id().empty());
    CHECK(holds() == 1);
    REQUIRE(moved.release().has_value());
    CHECK(holds() == 0);
    CHECK(moved.release().has_value()); // a second release does nothing

    auto again = client::connection::open(served.socket());
    REQUIRE(again.has_value());
    auto second = client::hold::take(std::move(*again), "second");
    REQUIRE(second.has_value());
    CHECK(holds() == 1);
  }
  CHECK(holds() == 0);
}

// A follow that times out ends its stream on the daemon before it returns. A long wait follows in slices, each one a
// follow that may time out; a slice left open on the daemon would count against the connection's open requests until
// the daemon refused every further request with resource_exhausted.
TEST_CASE("a follow that times out cancels its stream, so slices never exhaust the open requests", "[client][follow]") {
  auto       served = served_daemon{transport::serve_options{.max_in_flight_ = 4}};
  auto const run    = served.start("owner");
  auto       opened = client::connection::open(served.socket(), {.scope_ = "owner", .client_ = "client-test", .timeout_ = 5s});
  REQUIRE(opened.has_value());

  // Twice the connection's limit of slices, each over a run that waits on a signal and so never ends in the slice.
  auto cursor = std::uint64_t{0};
  for (auto slice = 0; slice < 8; ++slice) {
    CAPTURE(slice);
    auto ended = opened->follow(
        run, cursor, true,
        [&](std::string_view event) {
          cursor = sequence_of(event);
          return true;
        },
        50ms);
    REQUIRE_FALSE(ended.has_value());
    CHECK(ended.error().code() == client::error_code::timeout);
  }
  // The connection still answers, and a last follow sees the run to its end.
  auto listed = opened->call("run.list");
  REQUIRE(listed.has_value());
  served.signal(run, "owner");
  auto ended = opened->follow(run, cursor, true, [](std::string_view) { return true; });
  REQUIRE(ended.has_value());
  CHECK(ended->reason_ == wire::end_reason::terminal);
}

namespace {

auto pooled_daemon(std::chrono::milliseconds lease = 30s) -> std::unique_ptr<served_daemon> {
  auto       served = std::make_unique<served_daemon>(transport::serve_options{}, std::shared_ptr<extension::registry>{}, lease);
  auto const set    = std::vector<store::pool_definition>{{.name_ = "build", .capacity_ = 1}};
  REQUIRE(served->caller_->pools().configure(set, rt::utc_now()).has_value());
  return served;
}

auto pool_counts(client::connection& watcher) -> std::pair<std::size_t, std::size_t> {
  auto listed = watcher.call("pool.list");
  REQUIRE(listed.has_value());
  auto document = json::document::parse(*listed);
  REQUIRE(document.has_value());
  auto const sizes = [&](std::string_view key) {
    auto const found =
        document->at_pointer(std::format("/pools/0/{}", key)).and_then([](json::value value) { return value.get_array(); });
    REQUIRE(found.has_value());
    return found->size();
  };
  return {sizes("holders"), sizes("waiters")};
}

// Waits, at most ten seconds, for the daemon to hold and queue as many as named.
auto reaches(client::connection& watcher, std::size_t holders, std::size_t waiters) -> bool {
  auto const until = std::chrono::steady_clock::now() + 10s;
  while (std::chrono::steady_clock::now() < until) {
    if (pool_counts(watcher) == std::pair{holders, waiters}) {
      return true;
    }
    std::this_thread::sleep_for(10ms);
  }
  return false;
}

auto connect(served_daemon const& served) -> client::connection {
  auto opened = client::connection::open(served.socket());
  REQUIRE(opened.has_value());
  return std::move(*opened);
}

// `test.gate@1`: works until the test opens the gate.
class gate_handler final : public extension::activity_handler {
  std::shared_ptr<std::atomic<bool>> _open;

public:
  explicit gate_handler(std::shared_ptr<std::atomic<bool>> gate) : _open(std::move(gate)) {
  }

  auto execute(async::task_scope& /*owned_work*/, activity::activity_context context)
      -> async::task<activity::execution_result> override {
    while (!_open->load() && !context.cancellation_.stop_requested()) {
      co_await async::sleep_for(5ms, context.cancellation_);
    }
    co_return activity::execution_result{.status_        = activity::execution_status::succeeded,
                                         .result_json_   = R"({"ok":true})",
                                         .error_class_   = {},
                                         .error_message_ = {},
                                         .error_json_    = std::nullopt,
                                         .retry_after_   = std::nullopt};
  }
};

} // namespace

TEST_CASE("a run's step and a caller outside a run wait for each other's slot", "[client][pool]") {
  auto       gate       = std::make_shared<std::atomic<bool>>(false);
  auto       executor   = async::thread_executor{};
  auto       registry   = std::make_shared<extension::registry>();
  auto const descriptor = extension::activity_descriptor{.namespace_               = "test",
                                                         .name_                    = "gate",
                                                         .contract_version_        = 1,
                                                         .input_schema_digest_     = std::string(64, '0'),
                                                         .result_schema_digest_    = std::string(64, '0'),
                                                         .result_nullable_         = false,
                                                         .effect_                  = store::activity_effect::pure,
                                                         .required_capabilities_   = {},
                                                         .max_concurrent_attempts_ = 4};
  REQUIRE(
      registry->register_extension(descriptor, [gate] { return std::make_unique<gate_handler>(gate); }, executor).has_value());
  REQUIRE(registry->authorize(descriptor.qualified_name(), {}).has_value());
  auto const served = std::make_unique<served_daemon>(transport::serve_options{}, registry);
  auto const set    = std::vector<store::pool_definition>{{.name_ = "build", .capacity_ = 1}};
  REQUIRE(served->caller_->pools().configure(set, rt::utc_now()).has_value());
  auto       watcher = connect(*served);
  auto const step    = [&served] {
    auto run = rt::start_script_run(
        *served->caller_,
        rt::script_start{.source_ = "return workflow.complete(workflow.activity('a', 'test.gate@1', '{}', {uses = {build = 1}}))",
                         .name_   = "step",
                         .engine_version_ = "lua-5.5-v12",
                         .principal_      = "local",
                         .auto_resume_    = true});
    REQUIRE(run.has_value());
    return run->id_;
  };
  auto const completes = [&served](std::string const& id) {
    auto const until = std::chrono::steady_clock::now() + 10s;
    while (std::chrono::steady_clock::now() < until) {
      auto run = served->caller_->workflows().run(id);
      if (run && *run && (*run)->status_ == store::run_status::completed) {
        return true;
      }
      std::this_thread::sleep_for(10ms);
    }
    return false;
  };

  // The step holds the slot: the caller waits for it.
  auto const first = step();
  CHECK(reaches(watcher, 1, 0));
  auto outside = std::optional<std::expected<client::pool_slot, client::error>>{};
  {
    auto waiting = std::jthread{[&, held_on = connect(*served)]() mutable {
      outside = client::pool_slot::take(std::move(held_on), {{.pool_ = "build", .slots_ = 1}}, "a command", {}, 10ms);
    }};
    CHECK(reaches(watcher, 1, 1));
    gate->store(true);
  }
  REQUIRE((outside && outside->has_value()));
  CHECK(completes(first));

  // The caller holds it: the next step waits for the caller.
  auto const second = step();
  CHECK(reaches(watcher, 1, 1));
  std::this_thread::sleep_for(100ms);
  CHECK(pool_counts(watcher) == std::pair<std::size_t, std::size_t>{1, 1});
  REQUIRE((*outside)->release().has_value());
  CHECK(completes(second));
  CHECK(reaches(watcher, 0, 0));
}

TEST_CASE("slots taken through the daemon are held in turn and freed with their connection", "[client][pool]") {
  auto const served  = pooled_daemon();
  auto       watcher = connect(*served);
  auto       first   = client::pool_slot::take(connect(*served), {{.pool_ = "build", .slots_ = 1}}, "first", {}, 10ms);
  REQUIRE(first.has_value());
  CHECK(first->check().has_value());
  CHECK(reaches(watcher, 1, 0));
  auto status = watcher.call("daemon.status");
  REQUIRE(status.has_value());
  CHECK(status->find(first->id()) != std::string::npos); // it keeps the daemon up

  auto second = std::optional<std::expected<client::pool_slot, client::error>>{};
  {
    auto waiting = std::jthread{[&, held_on = connect(*served)]() mutable {
      second = client::pool_slot::take(std::move(held_on), {{.pool_ = "build", .slots_ = 1}}, "second", {}, 10ms);
    }};
    CHECK(reaches(watcher, 1, 1));
    {
      auto const gone = std::move(*first); // destroying it gives the slot to the next in line
    }
  }
  REQUIRE((second && second->has_value()));
  CHECK(reaches(watcher, 1, 0));

  // A wait that is given up leaves the line.
  auto stopped = std::stop_source{};
  auto third   = std::optional<std::expected<client::pool_slot, client::error>>{};
  {
    auto waiting = std::jthread{[&, held_on = connect(*served)]() mutable {
      third = client::pool_slot::take(std::move(held_on), {{.pool_ = "build", .slots_ = 1}}, "third", stopped.get_token(), 10ms);
    }};
    CHECK(reaches(watcher, 1, 1));
    stopped.request_stop();
  }
  REQUIRE(third.has_value());
  REQUIRE_FALSE(third->has_value());
  CHECK(third->error().code() == client::error_code::timeout);
  CHECK(reaches(watcher, 1, 0));
  REQUIRE((*second)->release().has_value());
  CHECK(reaches(watcher, 0, 0));
}

TEST_CASE("a connected caller keeps its slot and its place over a stall of the daemon longer than the lease", "[client][pool]") {
  auto const served  = pooled_daemon(300ms);
  auto       watcher = connect(*served);
  auto       first   = client::pool_slot::take(connect(*served), {{.pool_ = "build", .slots_ = 1}}, "first", {}, 10ms);
  REQUIRE(first.has_value());
  auto second  = std::optional<std::expected<client::pool_slot, client::error>>{};
  auto waiting = std::jthread{[&, held_on = connect(*served)]() mutable {
    second = client::pool_slot::take(std::move(held_on), {{.pool_ = "build", .slots_ = 1}}, "second", {}, 10ms);
  }};
  CHECK(reaches(watcher, 1, 1));

  // The scheduler's thread, which writes the renewals and expires the leases, does nothing for three leases.
  served->host_->post([] { std::this_thread::sleep_for(900ms); });
  std::this_thread::sleep_for(1'100ms);
  CHECK(first->check().has_value());
  CHECK(reaches(watcher, 1, 1));
  REQUIRE(first->release().has_value());
  waiting.join();
  REQUIRE(second.has_value());
  REQUIRE(second->has_value());
  CHECK((*second)->check().has_value());
}

TEST_CASE("an orderly stop of the daemon drops the waiting callers and leaves held slots to their leases", "[client][pool]") {
  auto const served = pooled_daemon();
  auto       first  = client::pool_slot::take(connect(*served), {{.pool_ = "build", .slots_ = 1}}, "first", {}, 10ms);
  REQUIRE(first.has_value());
  auto watcher = connect(*served);
  auto second  = std::optional<std::expected<client::pool_slot, client::error>>{};
  auto waiting = std::jthread{[&, held_on = connect(*served)]() mutable {
    second = client::pool_slot::take(std::move(held_on), {{.pool_ = "build", .slots_ = 1}}, "second", {}, 10ms);
  }};
  CHECK(reaches(watcher, 1, 1));
  served->server_.reset();
  waiting.join();
  REQUIRE(second.has_value());
  CHECK_FALSE(second->has_value());
  auto const listed = served->caller_->pools().list(rt::utc_now());
  REQUIRE(listed.has_value());
  CHECK(listed->front().held_ == 1);
  CHECK(listed->front().waiters_.empty());
}

TEST_CASE("a request for slots that can't be met is refused, and another connection's is not found", "[client][pool]") {
  auto const served  = pooled_daemon();
  auto       unknown = client::pool_slot::take(connect(*served), {{.pool_ = "disk", .slots_ = 1}}, "a");
  REQUIRE_FALSE(unknown.has_value());
  CHECK(unknown.error().code() == client::error_code::not_found);
  auto too_many = client::pool_slot::take(connect(*served), {{.pool_ = "build", .slots_ = 2}}, "a");
  REQUIRE_FALSE(too_many.has_value());
  CHECK(too_many.error().code() == client::error_code::invalid);

  auto held = client::pool_slot::take(connect(*served), {{.pool_ = "build", .slots_ = 1}}, "a");
  REQUIRE(held.has_value());
  auto other = connect(*served);
  auto args  = std::format(R"({{"request_id":"{}"}})", held->id());
  auto seen  = other.call("pool.release", args);
  REQUIRE_FALSE(seen.has_value());
  CHECK(seen.error().code() == client::error_code::not_found);
}

TEST_CASE("the daemon keeps a connected caller's slots past their lease", "[client][pool]") {
  auto const served = pooled_daemon(600ms);
  auto       held   = client::pool_slot::take(connect(*served), {{.pool_ = "build", .slots_ = 1}}, "long", {}, 10ms);
  REQUIRE(held.has_value());
  std::this_thread::sleep_for(1'500ms); // the daemon's clock, which no test can lend
  CHECK(held->check().has_value());
}
