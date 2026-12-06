/// @file
/// @brief The examples' shared helpers.
module;

#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>

/// The process environment, passed on to spawned processes (POSIX declares it nowhere).
extern char** environ;

module centurion.engine.example.support;

import std;
import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.crypto;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.scheduler;
import centurion.engine.store;

namespace centurion::engine::example::support {
namespace {

// Adapts a function to the registry's per-attempt handler.
class function_handler final : public extension::activity_handler {
  std::function<activity::execution_result(activity::activity_context const&)> _run;

public:
  explicit function_handler(std::function<activity::execution_result(activity::activity_context const&)> run)
      : _run(std::move(run)) {
  }

  auto execute(async::task_scope& /*owned_work*/, activity::activity_context context)
      -> async::task<activity::execution_result> override {
    co_return _run(context);
  }
};

} // namespace

auto succeeded(std::string result_json) -> activity::execution_result {
  return activity::execution_result{.status_        = activity::execution_status::succeeded,
                                    .result_json_   = std::move(result_json),
                                    .error_class_   = {},
                                    .error_message_ = {},
                                    .error_json_    = std::nullopt,
                                    .retry_after_   = std::nullopt};
}

auto failed(std::string code, std::string message) -> activity::execution_result {
  auto error_json = json::writer{}
                        .begin_object()
                        .key("code")
                        .value(code)
                        .key("message")
                        .value(message)
                        .key("retryable")
                        .value(false)
                        .end_object()
                        .finish();
  return activity::execution_result{.status_        = activity::execution_status::failed,
                                    .result_json_   = std::nullopt,
                                    .error_class_   = std::move(code),
                                    .error_message_ = std::move(message),
                                    .error_json_ = error_json ? std::optional<std::string>{std::move(*error_json)} : std::nullopt,
                                    .retry_after_ = std::nullopt};
}

auto make_registry(std::vector<function_activity> activities, async::executor& on)
    -> std::expected<std::shared_ptr<extension::registry>, extension::error> {
  auto registry = std::make_shared<extension::registry>();
  for (auto& activity : activities) {
    // The examples publish no schemas, so the digests stand for the contract's name.
    auto const digest     = crypto::sha256_hex(std::format("{}.{}", activity.namespace_, activity.name_));
    auto const descriptor = extension::activity_descriptor{.namespace_               = activity.namespace_,
                                                           .name_                    = activity.name_,
                                                           .contract_version_        = 1,
                                                           .input_schema_digest_     = digest,
                                                           .result_schema_digest_    = digest,
                                                           .result_nullable_         = false,
                                                           .effect_                  = activity.effect_,
                                                           .required_capabilities_   = {},
                                                           .max_concurrent_attempts_ = activity.max_concurrent_attempts_,
                                                           .intent_before_effect_    = activity.intent_before_effect_};
    auto       run        = std::move(activity.run_);
    if (auto registered = registry->register_extension(
            descriptor, [run] { return std::make_unique<function_handler>(run); }, on);
        !registered) {
      return std::unexpected(registered.error());
    }
    if (auto authorized = registry->authorize(descriptor.qualified_name(), {}); !authorized) {
      return std::unexpected(authorized.error());
    }
  }
  return registry;
}

auto read_text(std::filesystem::path const& path) -> std::expected<std::string, runtime::error> {
  auto file = std::ifstream(path, std::ios::binary);
  if (!file) {
    return std::unexpected(runtime::error{runtime::error_code::not_found, std::format("cannot read {}", path.string())});
  }
  return std::string{std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
}

auto settle(runtime::runtime& host, std::string_view run_id, std::chrono::milliseconds timeout)
    -> std::expected<store::workflow_run, runtime::error> {
  auto waited = host.run_until_settled(run_id, timeout);
  if (!waited) {
    return std::unexpected(waited.error());
  }
  if (waited->outcome_ != scheduler::wait_outcome::settled || !waited->run_) {
    return std::unexpected(
        runtime::error{runtime::error_code::timeout, std::format("run {} did not settle: {}", run_id, waited->reason_)});
  }
  return std::move(*waited->run_);
}

auto run_script(runtime::runtime& host, script_request const& request) -> std::expected<store::workflow_run, runtime::error> {
  auto source = read_text(request.file_);
  if (!source) {
    return std::unexpected(source.error());
  }
  auto started = runtime::start_script_run(host, runtime::script_start{.source_         = std::move(*source),
                                                                       .name_           = request.file_.stem().string(),
                                                                       .engine_version_ = request.engine_version_,
                                                                       .input_json_     = request.input_json_,
                                                                       .principal_      = request.principal_,
                                                                       .grants_         = request.grants_});
  if (!started) {
    return std::unexpected(started.error());
  }
  return settle(host, started->id_, request.timeout_);
}

scratch_directory::scratch_directory(std::string_view prefix)
    : _path(std::filesystem::temp_directory_path() /
            std::format("{}-{}", prefix, std::chrono::steady_clock::now().time_since_epoch().count())) {
  std::filesystem::create_directories(_path);
}

scratch_directory::~scratch_directory() {
  auto ignored = std::error_code{};
  std::filesystem::remove_all(_path, ignored);
}

auto scratch_directory::path() const noexcept -> std::filesystem::path const& {
  return _path;
}

auto crash_point(std::string_view point) -> void {
  if (auto const* configured = ::getenv("EXAMPLE_CRASH_AT"); configured != nullptr && point == configured) {
    std::_Exit(crash_status);
  }
}

evidence_connection::evidence_connection(store::database database) : _database(std::move(database)), _activities(_database) {
}

auto evidence_connection::open(std::filesystem::path const& path)
    -> std::expected<std::unique_ptr<evidence_connection>, store::error> {
  auto database = store::database::open(store::options{.path_ = path});
  if (!database) {
    return std::unexpected(database.error());
  }
  return std::unique_ptr<evidence_connection>(new evidence_connection(std::move(*database)));
}

auto evidence_connection::activities() noexcept -> store::activity_repository& {
  return _activities;
}

auto new_identifier() -> std::string {
  static auto source = crypto::uuid_v7_source{};
  static auto mutex  = std::mutex{};
  auto const  lock   = std::scoped_lock{mutex};
  return source();
}

namespace {

// One control request, carrying the run's last event sequence as its optimistic cursor.
auto control_once(runtime::runtime& caller, std::string_view principal, std::string_view run_id,
                  store::run_control_operation operation) -> std::expected<store::workflow_run, store::error> {
  auto run = caller.workflows().run(run_id);
  if (!run) {
    return std::unexpected(run.error());
  }
  if (!*run) {
    return std::unexpected(store::error(store::error_code::not_found, std::format("workflow run {} does not exist", run_id)));
  }
  auto const name    = operation == store::run_control_operation::pause    ? "pause"
                       : operation == store::run_control_operation::resume ? "resume"
                                                                           : "cancel";
  auto       control = caller.controls().control(store::run_control_request{
      .operation_               = operation,
      .lineage_ref_             = std::nullopt,
      .run_id_                  = std::string(run_id),
      .expected_event_sequence_ = (**run).last_event_sequence_,
      .correlation_id_          = std::string(run_id),
      .reason_                  = std::format("{} requested by {}", name, principal),
      .requested_at_            = runtime::utc_now(),
      .request_       = store::request_identity{.scope_            = std::string(principal),
                                                .key_              = caller.new_identifier(),
                                                .operation_digest_ = crypto::sha256_hex(std::format("{}\n{}\n", name, run_id))},
      .event_factory_ = [&caller](std::string_view, std::string_view event_type, std::optional<std::string_view>,
                                  std::uint64_t generation,
                                  std::uint64_t) -> std::expected<store::run_control_event_values, store::error> {
        return store::run_control_event_values{
            .id_           = caller.new_identifier(),
            .payload_json_ = std::format(R"json({{"schema_version":1,"control_generation":{},"event_type":"{}"}})json",
                                         generation, event_type)};
      },
  });
  if (!control) {
    return std::unexpected(control.error());
  }
  return control->run_;
}

} // namespace

auto control_run(runtime::runtime& caller, std::string_view principal, std::string_view run_id,
                 store::run_control_operation operation) -> std::expected<store::workflow_run, store::error> {
  // While the run moves, the scheduler can commit an event between our read of its sequence and our
  // control: the store then refuses with `conflict`, and the caller reads again and retries.
  auto controlled = control_once(caller, principal, run_id, operation);
  for (auto retry = 0; retry < 20 && !controlled && controlled.error().code() == store::error_code::conflict; ++retry) {
    std::this_thread::sleep_for(std::chrono::milliseconds{10});
    controlled = control_once(caller, principal, run_id, operation);
  }
  return controlled;
}

auto pending_interactions(runtime::runtime& caller, std::string_view principal)
    -> std::expected<std::vector<store::interaction_summary>, store::error> {
  return caller.interactions().page(store::interaction_page_request{.principal_   = std::string(principal),
                                                                    .lineage_ref_ = std::nullopt,
                                                                    .status_      = store::interaction_status::pending,
                                                                    .after_       = std::nullopt,
                                                                    .limit_       = 100});
}

auto answer_interaction(runtime::runtime& caller, std::string_view principal, std::string_view interaction_id,
                        std::string_view answer) -> std::expected<void, store::error> {
  auto response = json::writer{}.value(answer).finish();
  if (!response) {
    return std::unexpected(store::error(store::error_code::invalid_data, std::string(response.error().message())));
  }
  auto const digest   = crypto::sha256_hex(*response);
  auto       answered = caller.interactions().answer(store::interaction_answer_request{
      .lineage_ref_           = std::nullopt,
      .interaction_id_        = std::string(interaction_id),
      .response_json_         = *response,
      .response_sha256_       = digest,
      .expected_run_sequence_ = std::nullopt,
      .event_id_              = caller.new_identifier(),
      .correlation_id_        = std::string(interaction_id),
      .answered_at_           = runtime::utc_now(),
      .request_ =
          store::request_identity{.scope_            = std::string(principal),
                                  .key_              = caller.new_identifier(),
                                  .operation_digest_ = crypto::sha256_hex(std::format("answer\n{}\n{}", interaction_id, digest))},
  });
  if (!answered) {
    return std::unexpected(answered.error());
  }
  return {};
}

auto run_process(std::filesystem::path const& binary, std::vector<std::string> const& arguments,
                 std::optional<std::string_view> crash_at) -> int {
  auto const quote = [](std::string_view text) {
    auto quoted = std::string{"'"};
    for (auto const character : text) {
      quoted += character == '\'' ? std::string{"'\\''"} : std::string(1, character);
    }
    return quoted + "'";
  };
  auto command = crash_at ? std::format("EXAMPLE_CRASH_AT={} ", quote(*crash_at)) : std::string{};
  command += quote(binary.string());
  for (auto const& argument : arguments) {
    command += ' ' + quote(argument);
  }
  command += " >/dev/null 2>&1";
  auto const status = std::system(command.c_str());
  return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

namespace {

auto shell_quote(std::string_view text) -> std::string {
  auto quoted = std::string{"'"};
  for (auto const character : text) {
    quoted += character == '\'' ? std::string{"'\\''"} : std::string(1, character);
  }
  return quoted + "'";
}

} // namespace

auto capture_process(std::filesystem::path const& binary, std::vector<std::string> const& arguments) -> process_output {
  auto command = shell_quote(binary.string());
  for (auto const& argument : arguments) {
    command += ' ' + shell_quote(argument);
  }
  command += " 2>/dev/null";
  auto* pipe = ::popen(command.c_str(), "r");
  if (pipe == nullptr) {
    return {};
  }
  auto output = process_output{};
  auto buffer = std::array<char, 4096>{};
  while (auto const read = std::fread(buffer.data(), 1, buffer.size(), pipe)) {
    output.out_.append(buffer.data(), read);
  }
  auto const status = ::pclose(pipe);
  output.status_    = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  return output;
}

background_process::background_process(std::filesystem::path const& binary, std::vector<std::string> const& arguments) {
  auto argv = std::vector<std::string>{binary.string()};
  argv.insert(argv.end(), arguments.begin(), arguments.end());
  auto pointers = std::vector<char*>{};
  for (auto& argument : argv) {
    pointers.push_back(argument.data());
  }
  pointers.push_back(nullptr);
  posix_spawn_file_actions_t actions;
  ::posix_spawn_file_actions_init(&actions);
  ::posix_spawn_file_actions_addopen(&actions, 1, "/dev/null", O_WRONLY, 0);
  ::posix_spawn_file_actions_addopen(&actions, 2, "/dev/null", O_WRONLY, 0);
  auto pid = ::pid_t{};
  if (::posix_spawn(&pid, argv.front().c_str(), &actions, nullptr, pointers.data(), environ) == 0) {
    _pid = pid;
  }
  ::posix_spawn_file_actions_destroy(&actions);
}

background_process::~background_process() {
  (void)stop();
}

auto background_process::started() const noexcept -> bool {
  return _pid > 0;
}

auto background_process::stop() -> int {
  if (_pid <= 0) {
    return -1;
  }
  ::kill(_pid, SIGTERM);
  auto status = 0;
  ::waitpid(_pid, &status, 0);
  _pid = -1;
  return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

} // namespace centurion::engine::example::support
