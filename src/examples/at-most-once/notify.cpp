/// @file
/// @brief The at-most-once send and the run around it.
module;

module centurion.engine.example.at_most_once.notify;

import std;
import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.example.support;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;

namespace centurion::engine::example::at_most_once {
namespace {

auto send(settings const& with, activity::activity_context const& context) -> activity::execution_result {
  auto const& claimed = context.claim_;
  auto const  to      = support::member<std::string>(claimed.activity_.input_json_, "to").value_or("");
  auto const  text    = support::member<std::string>(claimed.activity_.input_json_, "text").value_or("");
  support::crash_point("before-intent");

  auto connection = support::evidence_connection::open(with.database_);
  if (!connection) {
    return support::failed("store", std::string(connection.error().message()));
  }
  auto publisher = extension::evidence_publisher((*connection)->activities(), context, support::new_identifier);

  // 1. Declare the send before making it. Until this commits, recovery knows nothing was sent and retries it
  //    (ADR-0019: the registration declares this order, so the attempt counts as dispatched only from here).
  auto intent = json::writer{}.begin_object().key("to").value(to).end_object().finish();
  if (!intent) {
    return support::failed("internal", std::string(intent.error().message()));
  }
  if (auto declared = publisher.publish_intent("send", std::move(*intent), runtime::utc_now()); !declared) {
    return support::failed("fenced", std::string(declared.error().message()));
  }

  // 2. The effect. From here until step 3 commits, a crash leaves the outcome unknown.
  std::ofstream(with.outbox_, std::ios::app) << std::format("to {}: {}\n", to, text) << std::flush;
  support::crash_point("after-send");

  // 3. Record the outcome as terminal evidence. Its content is the activity's result, so recovery can accept
  //    it in place of the attempt that crashed.
  auto result = json::writer{}.begin_object().key("sent_to").value(to).end_object().finish();
  if (!result) {
    return support::failed("internal", std::string(result.error().message()));
  }
  if (auto recorded = publisher.publish_evidence("send/outcome", *result, true, std::nullopt, runtime::utc_now()); !recorded) {
    return support::failed("fenced", std::string(recorded.error().message()));
  }
  support::crash_point("after-evidence");
  return support::succeeded(std::move(*result));
}

// The activity of this run that recovery parked, if any.
auto parked_activity(settings const& with, std::string_view run_id) -> std::expected<std::optional<std::string>, runtime::error> {
  auto connection = support::evidence_connection::open(with.database_);
  if (!connection) {
    return std::unexpected(runtime::error{runtime::error_code::store, std::string(connection.error().message())});
  }
  auto parked = (*connection)->activities().activities_requiring_reconciliation(16);
  if (!parked) {
    return std::unexpected(runtime::error{runtime::error_code::store, std::string(parked.error().message())});
  }
  for (auto const& activity : *parked) {
    if (activity.run_id_ == run_id) {
      return activity.id_;
    }
  }
  return std::nullopt;
}

} // namespace

auto open_runtime(settings const& with, async::executor& on) -> std::expected<runtime::runtime, runtime::error> {
  auto registry =
      support::make_registry({{.namespace_ = "example",
                               .name_      = "send",
                               .effect_    = store::activity_effect::at_most_once,
                               // `send` declares its intent before it sends (step 1), and sends nothing if it can't.
                               .intent_before_effect_ = true,
                               .run_ = [with](activity::activity_context const& context) { return send(with, context); }}},
                             on);
  if (!registry) {
    return std::unexpected(runtime::error{runtime::error_code::registration, std::string(registry.error().message())});
  }
  return runtime::runtime::open({.database_           = {.path_ = with.database_},
                                 .extensions_         = *registry,
                                 .lease_duration_     = std::chrono::seconds{1},
                                 .heartbeat_interval_ = std::chrono::milliseconds{250}});
}

auto notify(runtime::runtime& host, settings const& with) -> std::expected<report, runtime::error> {
  if (auto recovered = host.recover(); !recovered) {
    return std::unexpected(recovered.error());
  }
  if (auto installed = runtime::install_bundles(
          host.bundles(), std::filesystem::path{EXAMPLE_DIR} / "bundles", [&host] { return host.new_identifier(); },
          runtime::utc_now());
      !installed) {
    return std::unexpected(installed.error());
  }
  auto run = runtime::start_bundle_run(host, {.name_        = "notify",
                                              .input_json_  = R"({"to":"ada","text":"build finished"})",
                                              .principal_   = "local",
                                              .request_key_ = "at-most-once"});
  if (!run) {
    return std::unexpected(run.error());
  }
  auto settled = support::settle(host, run->id_, with.wait_);
  if (settled) {
    return report{.outcome_ = outcome::completed, .detail_ = settled->result_json_.value_or("")};
  }
  if (settled.error().code() != runtime::error_code::timeout) {
    return std::unexpected(settled.error());
  }
  // Not settled: the send's outcome is unknown and the engine parked it rather than send again.
  auto parked = parked_activity(with, run->id_);
  if (!parked) {
    return std::unexpected(parked.error());
  }
  if (!*parked) {
    return std::unexpected(settled.error());
  }
  return report{.outcome_ = outcome::parked, .detail_ = **parked};
}

} // namespace centurion::engine::example::at_most_once
