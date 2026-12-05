/// @file
/// @brief The step activity.
module;

module centurion.engine.example.paced_steps.steps;

import std;
import centurion.engine.activity;
import centurion.engine.example.support;
import centurion.engine.store;

namespace centurion::engine::example::paced_steps {

auto activities(std::shared_ptr<step_log> log) -> std::vector<support::function_activity> {
  auto step = [log](activity::activity_context const& context) {
    auto const name = support::member<std::string>(context.claim_.activity_.input_json_, "step").value_or("");
    {
      std::scoped_lock lock(log->mutex_);
      log->entries_.emplace_back(name, std::chrono::steady_clock::now());
    }
    return support::succeeded(std::format(R"({{"step":"{}"}})", name));
  };
  return {{.namespace_ = "example", .name_ = "step", .effect_ = store::activity_effect::idempotent, .run_ = step}};
}

auto workflow_file() -> std::filesystem::path {
  return std::filesystem::path{EXAMPLE_DIR} / "startup.lua";
}

} // namespace centurion::engine::example::paced_steps
