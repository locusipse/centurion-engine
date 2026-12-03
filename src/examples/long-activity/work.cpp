/// @file
/// @brief The long-running activity, as a coroutine handler.
module;

module centurion.engine.example.long_activity.work;

import std;
import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.crypto;
import centurion.engine.example.support;
import centurion.engine.extension;
import centurion.engine.runtime;
import centurion.engine.store;

namespace centurion::engine::example::long_activity {
namespace {

// A coroutine, not a plain function: `co_await sleep_for` gives the executor thread back while it waits, so
// the engine's heartbeat for this attempt (and every other attempt) keeps running. A blocking sleep here
// would hold the thread.
class work_handler final : public extension::activity_handler {
  std::shared_ptr<std::atomic<int>> _attempts;

public:
  explicit work_handler(std::shared_ptr<std::atomic<int>> attempts) : _attempts(std::move(attempts)) {
  }

  auto execute(async::task_scope& /*owned_work*/, activity::activity_context context)
      -> async::task<activity::execution_result> override {
    _attempts->fetch_add(1);
    auto const millis = support::member<std::int64_t>(context.claim_.activity_.input_json_, "millis").value_or(0);
    if (co_await async::sleep_for(std::chrono::milliseconds{millis}, context.cancellation_) == async::wait_status::cancelled) {
      co_return support::failed("cancelled", "the run was cancelled while the activity worked");
    }
    co_return support::succeeded(std::format(R"({{"attempt":{}}})", context.claim_.attempt_.ordinal_));
  }
};

} // namespace

auto open_runtime(lease_settings const& leases, async::executor& on, std::shared_ptr<std::atomic<int>> attempts)
    -> std::expected<runtime::runtime, runtime::error> {
  auto       registry   = std::make_shared<extension::registry>();
  auto const digest     = crypto::sha256_hex("example.work");
  auto const descriptor = extension::activity_descriptor{.namespace_               = "example",
                                                         .name_                    = "work",
                                                         .contract_version_        = 1,
                                                         .input_schema_digest_     = digest,
                                                         .result_schema_digest_    = digest,
                                                         .result_nullable_         = false,
                                                         .effect_                  = store::activity_effect::pure,
                                                         .required_capabilities_   = {},
                                                         .max_concurrent_attempts_ = 1};
  if (auto registered = registry->register_extension(
          descriptor, [attempts] { return std::make_unique<work_handler>(attempts); }, on);
      !registered) {
    return std::unexpected(runtime::error{runtime::error_code::registration, std::string(registered.error().message())});
  }
  if (auto authorized = registry->authorize(descriptor.qualified_name(), {}); !authorized) {
    return std::unexpected(runtime::error{runtime::error_code::registration, std::string(authorized.error().message())});
  }
  return runtime::runtime::open({.database_           = {.path_ = ":memory:"},
                                 .extensions_         = registry,
                                 .lease_duration_     = leases.lease_,
                                 .heartbeat_interval_ = leases.heartbeat_});
}

auto work(runtime::runtime& host, std::chrono::milliseconds millis) -> std::expected<store::workflow_run, runtime::error> {
  return support::run_script(host, {.file_       = std::filesystem::path{EXAMPLE_DIR} / "wait.lua",
                                    .input_json_ = std::format(R"({{"millis":{}}})", millis.count()),
                                    .timeout_    = std::chrono::seconds{30}});
}

} // namespace centurion::engine::example::long_activity
