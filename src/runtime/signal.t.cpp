// Verifies signals end to end (ADR-0022): a `lua-5.5-v9` run waits in `waiting_signal` with no worker, takes a signal
// sent through `runtime::signal`, times out a receive, and replays to the same result.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.runtime;
import centurion.engine.scheduler;
import centurion.engine.store;
import centurion.engine.workflow;
import std;

namespace {

namespace rt = centurion::engine::runtime;
namespace st = centurion::engine::store;
namespace wf = centurion::engine::workflow;

auto open() -> rt::runtime {
  auto host = rt::runtime::open(rt::runtime_options{.database_ = {.path_ = ":memory:"}});
  REQUIRE(host.has_value());
  return std::move(*host);
}

auto start(rt::runtime& host, std::string source) -> std::string {
  auto const started = rt::start_script_run(host, rt::script_start{.source_         = std::move(source),
                                                                   .name_           = "receiver",
                                                                   .engine_version_ = "lua-5.5-v9",
                                                                   .input_json_     = "{}",
                                                                   .principal_      = "local"});
  REQUIRE(started.has_value());
  return started->id_;
}

auto status(rt::runtime& host, std::string_view run_id) -> st::workflow_run {
  auto run = host.workflows().run(run_id);
  REQUIRE(run.has_value());
  REQUIRE(run->has_value());
  return **run;
}

auto send(rt::runtime& host, std::string run_id, std::string name, std::string payload, std::string key = {})
    -> std::expected<st::signal_send_result, rt::error> {
  return host.signal(rt::signal_send{.run_id_       = std::move(run_id),
                                     .name_         = std::move(name),
                                     .payload_json_ = std::move(payload),
                                     .principal_    = "local",
                                     .request_key_  = std::move(key)});
}

} // namespace

TEST_CASE("a run waits for a signal, takes what was sent in order, and replays the same (ADR-0022)", "[runtime][signal]") {
  auto       host   = open();
  auto const run_id = start(host, R"lua(
local first = json.decode(workflow.receive("first", "photos.added"))
local second = json.decode(workflow.receive("second", "photos.added"))
workflow.complete(json.encode({ total = first.n + second.n }))
)lua");

  // Nothing sent yet: the run blocks waiting for its signal.
  auto const blocked = host.run_until_settled(run_id, std::chrono::seconds{20});
  REQUIRE(blocked.has_value());
  CHECK(blocked->outcome_ == centurion::engine::scheduler::wait_outcome::blocked);
  CHECK(status(host, run_id).status_ == st::run_status::waiting_signal);

  // The first send is delivered to the waiting receive; the second queues until the next one takes it.
  auto const first = send(host, run_id, "photos.added", R"({"n":2})", "webhook-1");
  REQUIRE(first.has_value());
  CHECK(first->delivered_);
  auto const second = send(host, run_id, "photos.added", R"({"n":3})");
  REQUIRE(second.has_value());
  CHECK_FALSE(second->delivered_);
  // A retried send with the same key replays the first outcome instead of sending again.
  auto const again = send(host, run_id, "photos.added", R"({"n":2})", "webhook-1");
  REQUIRE(again.has_value());
  CHECK(again->replayed_);

  auto const settled = host.run_until_settled(run_id, std::chrono::seconds{20});
  REQUIRE(settled.has_value());
  REQUIRE(settled->run_.has_value());
  INFO(settled->run_->error_json_.value_or(""));
  REQUIRE(settled->run_->status_ == st::run_status::completed);
  CHECK(settled->run_->result_json_ == std::optional<std::string>{R"({"total":5})"});

  auto const replayed = host.replay(run_id);
  REQUIRE(replayed.has_value());
  CHECK(replayed->verdict_ == wf::replay_verdict::consistent);
  auto const changed = host.replay(run_id, R"lua(
workflow.receive("first", "photos.removed")
workflow.complete("{}")
)lua");
  REQUIRE(changed.has_value());
  CHECK(changed->verdict_ == wf::replay_verdict::diverged);
}

TEST_CASE("a receive times out, a poll returns nil at once, and an ended run takes no signals (ADR-0022)", "[runtime][signal]") {
  auto       host    = open();
  auto const run_id  = start(host, R"lua(
local polled = workflow.receive("poll", "nudge", { timeout_ms = 0 })
local waited = workflow.receive("wait", "nudge", { timeout_ms = 30 })
workflow.complete(json.encode({ polled = polled == nil, waited = waited == nil }))
)lua");
  auto const settled = host.run_until_settled(run_id, std::chrono::seconds{20});
  REQUIRE(settled.has_value());
  REQUIRE(settled->run_.has_value());
  INFO(settled->run_->error_json_.value_or(""));
  REQUIRE(settled->run_->status_ == st::run_status::completed);
  CHECK(settled->run_->result_json_ == std::optional<std::string>{R"({"polled":true,"waited":true})"});

  auto const ended = send(host, run_id, "nudge", "{}");
  REQUIRE_FALSE(ended.has_value());
  CHECK(ended.error().code() == rt::error_code::refused);
  auto const stranger = host.signal(rt::signal_send{.run_id_ = run_id, .name_ = "nudge", .principal_ = "someone-else"});
  REQUIRE_FALSE(stranger.has_value());
  CHECK(stranger.error().code() == rt::error_code::not_found);
  auto const bad = send(host, run_id, "no spaces", "{}");
  REQUIRE_FALSE(bad.has_value());
  CHECK(bad.error().code() == rt::error_code::invalid);
}
