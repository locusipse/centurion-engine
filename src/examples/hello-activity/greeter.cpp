/// @file
/// @brief The `example.greet@1` activity and the run that calls it.
module;

module centurion.engine.example.hello_activity.greeter;

import std;
import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.crypto;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.scheduler;
import centurion.engine.store;

namespace centurion::engine::example::hello_activity {
namespace {

// The schemas the activity's contract is frozen against. The engine stores their digests with every
// activity that pins the contract, so a changed schema needs a new contract version.
constexpr std::string_view input_schema  = R"({"type":"object","required":["name"],"properties":{"name":{"type":"string"}}})";
constexpr std::string_view result_schema = R"({"type":"object","required":["text"],"properties":{"text":{"type":"string"}}})";

// A failed attempt. `error_json_` is what the workflow sees: an activity failure the script doesn't handle
// becomes the run's error, so the code and message reach whoever started the run.
auto failure(std::string error_class, std::string message) -> activity::execution_result {
  auto error_json = json::writer{}
                        .begin_object()
                        .key("code")
                        .value(error_class)
                        .key("message")
                        .value(message)
                        .key("retryable")
                        .value(false)
                        .end_object()
                        .finish();
  return activity::execution_result{.status_        = activity::execution_status::failed,
                                    .result_json_   = std::nullopt,
                                    .error_class_   = std::move(error_class),
                                    .error_message_ = std::move(message),
                                    .error_json_ = error_json ? std::optional<std::string>{std::move(*error_json)} : std::nullopt,
                                    .retry_after_ = std::nullopt};
}

// Builds the greeting from the activity's input, or the reason it can't.
auto greeting_for(std::string_view input_json) -> activity::execution_result {
  auto const input = json::document::parse(input_json);
  if (!input) {
    return failure("invalid_input", "the input is not JSON");
  }
  auto const name = input->at_key("name").and_then([](json::value found) { return found.get<std::string>(); });
  if (!name || name->empty()) {
    return failure("invalid_input", "the input needs a non-empty string \"name\"");
  }
  auto text = json::writer{}.begin_object().key("text").value(std::format("Hello, {}!", *name)).end_object().finish();
  if (!text) {
    return failure("internal", std::string(text.error().message()));
  }
  return activity::execution_result{.status_        = activity::execution_status::succeeded,
                                    .result_json_   = std::move(*text),
                                    .error_class_   = {},
                                    .error_message_ = {},
                                    .error_json_    = std::nullopt,
                                    .retry_after_   = std::nullopt};
}

// One instance runs one attempt. The input is the JSON the workflow passed to `workflow.activity`.
class greet_handler final : public extension::activity_handler {
public:
  auto execute(async::task_scope& /*owned_work*/, activity::activity_context context)
      -> async::task<activity::execution_result> override {
    co_return greeting_for(context.claim_.activity_.input_json_);
  }
};

} // namespace

auto make_extensions(async::executor& on) -> std::expected<std::shared_ptr<extension::registry>, extension::error> {
  auto registry = std::make_shared<extension::registry>();
  // `pure`: running it twice is harmless, so the engine may retry it. An activity with an outside effect
  // (sending a message, writing a file) declares a stricter class and publishes its effect evidence.
  auto const descriptor = extension::activity_descriptor{.namespace_               = "example",
                                                         .name_                    = "greet",
                                                         .contract_version_        = 1,
                                                         .input_schema_digest_     = crypto::sha256_hex(input_schema),
                                                         .result_schema_digest_    = crypto::sha256_hex(result_schema),
                                                         .result_nullable_         = false,
                                                         .effect_                  = store::activity_effect::pure,
                                                         .required_capabilities_   = {},
                                                         .max_concurrent_attempts_ = 4};
  if (auto registered = registry->register_extension(
          descriptor, [] { return std::make_unique<greet_handler>(); }, on);
      !registered) {
    return std::unexpected(registered.error());
  }
  // A contract is callable only once the host grants exactly the capabilities it requires: none here.
  if (auto authorized = registry->authorize(descriptor.qualified_name(), {}); !authorized) {
    return std::unexpected(authorized.error());
  }
  return registry;
}

auto greet(greeting_request const& request) -> std::expected<store::workflow_run, runtime::error> {
  // The executor runs the activity's attempts. Declared first, so it outlives the runtime.
  auto executor   = async::thread_executor{};
  auto extensions = make_extensions(executor);
  if (!extensions) {
    return std::unexpected(runtime::error{runtime::error_code::registration, std::string(extensions.error().message())});
  }

  auto host = runtime::runtime::open(runtime::runtime_options{
      .database_ = {.path_ = request.database_.string()}, .extensions_ = std::move(*extensions), .worker_id_ = "hello-activity"});
  if (!host) {
    return std::unexpected(host.error());
  }
  // A process that owns the database recovers it before running anything: runs a crash interrupted
  // continue from their recorded history.
  if (auto recovered = host->recover(); !recovered) {
    return std::unexpected(recovered.error());
  }
  if (auto installed = runtime::install_bundles(
          host->bundles(), request.bundles_, [&host] { return host->new_identifier(); }, runtime::utc_now());
      !installed) {
    return std::unexpected(installed.error());
  }

  // The request key makes the start idempotent for this principal: the same key returns the same run.
  auto input = json::writer{}.begin_object().key("name").value(request.name_).end_object().finish();
  if (!input) {
    return std::unexpected(runtime::error{runtime::error_code::invalid, std::string(input.error().message())});
  }
  auto run = runtime::start_bundle_run(*host, runtime::bundle_start{.name_        = "greet",
                                                                    .input_json_  = std::move(*input),
                                                                    .principal_   = "local",
                                                                    .request_key_ = host->new_identifier()});
  if (!run) {
    return std::unexpected(run.error());
  }

  // The `command` policy: start the scheduler, run until this run settles, stop it again.
  auto waited = host->run_until_settled(run->id_, request.timeout_);
  if (!waited) {
    return std::unexpected(waited.error());
  }
  if (waited->outcome_ != scheduler::wait_outcome::settled || !waited->run_) {
    return std::unexpected(
        runtime::error{runtime::error_code::timeout, std::format("run {} did not settle: {}", run->id_, waited->reason_)});
  }
  return std::move(*waited->run_);
}

} // namespace centurion::engine::example::hello_activity
