/// @file
/// @brief The build and deploy activities, and the approver.
module;

module centurion.engine.example.human_approval.approval;

import std;
import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.example.support;
import centurion.engine.runtime;
import centurion.engine.store;

namespace centurion::engine::example::human_approval {
namespace {

auto build(activity::activity_context const& context) -> activity::execution_result {
  auto const version = support::member<std::string>(context.claim_.activity_.input_json_, "version").value_or("0");
  return support::succeeded(std::format(R"({{"artifact":"app-{}.tar"}})", version));
}

auto deploy(activity::activity_context const& context) -> activity::execution_result {
  auto const artifact = support::member<std::string>(context.claim_.activity_.input_json_, "artifact").value_or("");
  return support::succeeded(std::format(R"({{"at":"staging","artifact":"{}"}})", artifact));
}

} // namespace

auto open_host(std::filesystem::path const& database, async::executor& on) -> std::expected<runtime::runtime, runtime::error> {
  auto registry = support::make_registry(
      {{.namespace_ = "example", .name_ = "build", .effect_ = store::activity_effect::pure, .run_ = build},
       {.namespace_ = "example", .name_ = "deploy", .effect_ = store::activity_effect::idempotent, .run_ = deploy}},
      on);
  if (!registry) {
    return std::unexpected(runtime::error{runtime::error_code::registration, std::string(registry.error().message())});
  }
  return runtime::runtime::open({.database_ = {.path_ = database}, .extensions_ = *registry});
}

auto start_deploy(runtime::runtime& host, std::string_view version) -> std::expected<store::workflow_run, runtime::error> {
  auto source = support::read_text(std::filesystem::path{EXAMPLE_DIR} / "deploy.lua");
  if (!source) {
    return std::unexpected(source.error());
  }
  return runtime::start_script_run(host, {.source_         = std::move(*source),
                                          .name_           = "deploy",
                                          .engine_version_ = "lua-5.5-v5",
                                          .input_json_     = std::format(R"({{"version":"{}"}})", version),
                                          .principal_      = "local"});
}

auto answer_question(std::filesystem::path const& database, std::string_view run_id, std::string_view answer,
                     std::chrono::milliseconds timeout) -> std::expected<std::string, runtime::error> {
  // The approver's own runtime: no activities, no scheduler, just a connection to the same file.
  auto approver = runtime::runtime::open({.database_ = {.path_ = database}});
  if (!approver) {
    return std::unexpected(approver.error());
  }
  auto const deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    auto pending = support::pending_interactions(*approver, "local");
    if (!pending) {
      return std::unexpected(runtime::error{runtime::error_code::store, std::string(pending.error().message())});
    }
    for (auto const& question : *pending) {
      if (question.run_id_ != run_id) {
        continue;
      }
      if (auto answered = support::answer_interaction(*approver, "local", question.id_, answer); !answered) {
        return std::unexpected(runtime::error{runtime::error_code::store, std::string(answered.error().message())});
      }
      return question.prompt_;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
  }
  return std::unexpected(runtime::error{runtime::error_code::timeout, std::format("run {} asked nothing", run_id)});
}

} // namespace centurion::engine::example::human_approval
