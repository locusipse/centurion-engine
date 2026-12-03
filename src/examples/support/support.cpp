/// @file
/// @brief The examples' shared helpers.
module;

#include <stdlib.h>
#include <sys/wait.h>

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
                                                           .max_concurrent_attempts_ = activity.max_concurrent_attempts_};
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
                                                                       .engine_version_ = "lua-5.5-v5",
                                                                       .input_json_     = request.input_json_,
                                                                       .principal_      = request.principal_});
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

} // namespace centurion::engine::example::support
