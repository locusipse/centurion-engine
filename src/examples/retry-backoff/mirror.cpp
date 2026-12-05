/// @file
/// @brief The fetch and mirror activities.
module;

module centurion.engine.example.retry_backoff.mirror;

import std;
import centurion.engine.activity;
import centurion.engine.example.support;
import centurion.engine.store;

namespace centurion::engine::example::retry_backoff {
namespace {

// A failure the handler marks transient: the call's retry policy decides whether and when to try again.
auto transient(std::string_view code, std::string_view message) -> activity::execution_result {
  auto result        = support::failed(std::string{code}, std::string{message});
  result.error_json_ = std::format(R"({{"code":"{}","message":"{}","retryable":true}})", code, message);
  return result;
}

} // namespace

auto activities(std::shared_ptr<std::atomic<int>> fetches) -> std::vector<support::function_activity> {
  auto fetch = [fetches](activity::activity_context const& context) {
    fetches->fetch_add(1);
    auto const& claimed = context.claim_.activity_;
    auto const  source  = support::member<std::string>(claimed.input_json_, "source").value_or("");
    auto const  flaky   = support::member<std::int64_t>(claimed.input_json_, "flaky").value_or(0);
    if (source == "missing") {
      return transient("not_found", "no such source");
    }
    if (std::cmp_less_equal(claimed.attempt_count_, flaky)) {
      return transient("unavailable", "the source did not answer");
    }
    return support::succeeded(std::format(R"({{"attempt":{},"bytes":{}}})", claimed.attempt_count_, source.size() * 100U));
  };
  auto mirror = [](activity::activity_context const& context) {
    if (support::member<bool>(context.claim_.activity_.input_json_, "slow").value_or(false)) {
      auto const until = std::chrono::steady_clock::now() + std::chrono::seconds{10};
      while (!context.cancellation_.stop_requested() && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
      }
    }
    return support::succeeded(R"({"mirrored":true})");
  };
  return {
      {.namespace_ = "example", .name_ = "fetch", .effect_ = store::activity_effect::idempotent, .run_ = fetch},
      {.namespace_ = "example", .name_ = "mirror", .effect_ = store::activity_effect::idempotent, .run_ = mirror},
  };
}

auto workflow_file() -> std::filesystem::path {
  return std::filesystem::path{EXAMPLE_DIR} / "sync.lua";
}

} // namespace centurion::engine::example::retry_backoff
