/// @file
/// @brief The slow step activity and the caller's wait.
module;

module centurion.engine.example.run_control.control;

import std;
import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.crypto;
import centurion.engine.example.support;
import centurion.engine.extension;
import centurion.engine.runtime;
import centurion.engine.store;

namespace centurion::engine::example::run_control {
namespace {

// A coroutine, so a step waits without holding its thread and wakes as soon as the run is cancelled.
class step_handler final : public extension::activity_handler {
  std::chrono::milliseconds _step_time;
  std::shared_ptr<journal>  _journal;

public:
  step_handler(std::chrono::milliseconds step_time, std::shared_ptr<journal> into)
      : _step_time(step_time), _journal(std::move(into)) {
  }

  auto execute(async::task_scope& /*owned_work*/, activity::activity_context context)
      -> async::task<activity::execution_result> override {
    auto const step = support::member<std::int64_t>(context.claim_.activity_.input_json_, "step").value_or(0);
    _journal->start();
    if (co_await async::sleep_for(_step_time, context.cancellation_) == async::wait_status::cancelled) {
      _journal->add(std::format("step {} cancelled", step));
      co_return support::failed("cancelled", "the run was cancelled during the step");
    }
    _journal->add(std::format("step {} done", step));
    co_return support::succeeded(std::format(R"({{"step":{}}})", step));
  }
};

} // namespace

auto journal::add(std::string line) -> void {
  auto const lock = std::scoped_lock{_mutex};
  _lines.push_back(std::move(line));
}

auto journal::lines() const -> std::vector<std::string> {
  auto const lock = std::scoped_lock{_mutex};
  return _lines;
}

auto journal::done() const -> std::size_t {
  auto const lock = std::scoped_lock{_mutex};
  return static_cast<std::size_t>(std::ranges::count_if(_lines, [](auto const& line) { return line.ends_with(" done"); }));
}

auto journal::start() -> void {
  auto const lock = std::scoped_lock{_mutex};
  ++_started;
}

auto journal::started() const -> std::size_t {
  auto const lock = std::scoped_lock{_mutex};
  return _started;
}

auto open_host(std::filesystem::path const& database, std::chrono::milliseconds step_time, std::shared_ptr<journal> into,
               async::executor& on) -> std::expected<runtime::runtime, runtime::error> {
  auto       registry   = std::make_shared<extension::registry>();
  auto const digest     = crypto::sha256_hex("example.step");
  auto const descriptor = extension::activity_descriptor{.namespace_               = "example",
                                                         .name_                    = "step",
                                                         .contract_version_        = 1,
                                                         .input_schema_digest_     = digest,
                                                         .result_schema_digest_    = digest,
                                                         .result_nullable_         = false,
                                                         .effect_                  = store::activity_effect::pure,
                                                         .required_capabilities_   = {},
                                                         .max_concurrent_attempts_ = 4};
  if (auto registered = registry->register_extension(
          descriptor, [step_time, into] { return std::make_unique<step_handler>(step_time, into); }, on);
      !registered) {
    return std::unexpected(runtime::error{runtime::error_code::registration, std::string(registered.error().message())});
  }
  if (auto authorized = registry->authorize(descriptor.qualified_name(), {}); !authorized) {
    return std::unexpected(runtime::error{runtime::error_code::registration, std::string(authorized.error().message())});
  }
  return runtime::runtime::open({.database_ = {.path_ = database}, .extensions_ = registry});
}

auto start_steps(runtime::runtime& host, int steps) -> std::expected<store::workflow_run, runtime::error> {
  auto source = support::read_text(std::filesystem::path{EXAMPLE_DIR} / "steps.lua");
  if (!source) {
    return std::unexpected(source.error());
  }
  return runtime::start_script_run(host, {.source_         = std::move(*source),
                                          .name_           = "steps",
                                          .engine_version_ = "lua-5.5-v5",
                                          .input_json_     = std::format(R"({{"steps":{}}})", steps),
                                          .principal_      = "local"});
}

auto wait_for(runtime::runtime& caller, std::string_view run_id, store::run_status status, std::chrono::milliseconds timeout)
    -> std::expected<store::workflow_run, runtime::error> {
  auto const deadline = std::chrono::steady_clock::now() + timeout;
  auto       last     = std::optional<store::run_status>{};
  while (std::chrono::steady_clock::now() < deadline) {
    auto run = caller.workflows().run(run_id);
    if (!run) {
      return std::unexpected(runtime::error{runtime::error_code::store, std::string(run.error().message())});
    }
    if (*run) {
      if ((**run).status_ == status) {
        return **run;
      }
      last = (**run).status_;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
  }
  return std::unexpected(
      runtime::error{runtime::error_code::timeout, std::format("run {} did not reach status {} (last {})", run_id,
                                                               static_cast<int>(status), last ? static_cast<int>(*last) : -1)});
}

} // namespace centurion::engine::example::run_control
