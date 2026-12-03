/// @file
/// @brief The drafter and the reviewer.
module;

module centurion.engine.example.branch_and_loop.review;

import std;
import centurion.engine.activity;
import centurion.engine.example.support;
import centurion.engine.json;
import centurion.engine.store;

namespace centurion::engine::example::branch_and_loop {
namespace {

auto input_of(activity::activity_context const& context) -> std::string_view {
  return context.claim_.activity_.input_json_;
}

auto draft(activity::activity_context const& context) -> activity::execution_result {
  auto const topic = support::member<std::string>(input_of(context), "topic").value_or("untitled");
  auto const round = support::member<std::int64_t>(input_of(context), "round").value_or(1);
  auto const notes = support::member<std::string>(input_of(context), "notes");
  auto const text  = notes ? std::format("{}, draft {} ({})", topic, round, *notes) : std::format("{}, draft {}", topic, round);
  auto       out   = json::writer{}.begin_object().key("text").value(text).end_object().finish();
  return out ? support::succeeded(std::move(*out)) : support::failed("internal", std::string(out.error().message()));
}

auto review(activity::activity_context const& context) -> activity::execution_result {
  auto const round      = support::member<std::int64_t>(input_of(context), "round").value_or(1);
  auto const approve_at = support::member<std::int64_t>(input_of(context), "approve_at").value_or(1);
  auto       writer     = json::writer{};
  writer.begin_object().key("approved").value(round >= approve_at);
  if (round < approve_at) {
    writer.key("notes").value(std::format("tighten round {}", round));
  }
  auto out = writer.end_object().finish();
  return out ? support::succeeded(std::move(*out)) : support::failed("internal", std::string(out.error().message()));
}

} // namespace

auto activities() -> std::vector<support::function_activity> {
  return {
      {.namespace_ = "example", .name_ = "draft", .effect_ = store::activity_effect::pure, .run_ = draft},
      {.namespace_ = "example", .name_ = "review", .effect_ = store::activity_effect::pure, .run_ = review},
  };
}

auto workflow_file() -> std::filesystem::path {
  return std::filesystem::path{EXAMPLE_DIR} / "review.lua";
}

} // namespace centurion::engine::example::branch_and_loop
