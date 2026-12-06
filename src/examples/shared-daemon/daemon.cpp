/// @file
/// @brief The daemon's render activity and startup.
module;

#include <unistd.h>

module centurion.engine.example.shared_daemon.daemon;

import std;
import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.crypto;
import centurion.engine.example.support;
import centurion.engine.extension;
import centurion.engine.runtime;
import centurion.engine.store;

namespace centurion::engine::example::shared_daemon {
namespace {

class render_handler final : public extension::activity_handler {
  std::chrono::milliseconds _render_time;

public:
  explicit render_handler(std::chrono::milliseconds render_time) : _render_time(render_time) {
  }

  auto execute(async::task_scope& /*owned_work*/, activity::activity_context context)
      -> async::task<activity::execution_result> override {
    auto const image = support::member<std::string>(context.claim_.activity_.input_json_, "image").value_or("");
    if (co_await async::sleep_for(_render_time, context.cancellation_) == async::wait_status::cancelled) {
      co_return support::failed("cancelled", "the run was cancelled during the render");
    }
    co_return support::succeeded(std::format(R"({{"image":"{}","rendered_by":{}}})", image, ::getpid()));
  }
};

} // namespace

auto open_daemon(std::filesystem::path const& database, std::chrono::milliseconds render_time, async::executor& on)
    -> std::expected<runtime::runtime, runtime::error> {
  auto       registry   = std::make_shared<extension::registry>();
  auto const digest     = crypto::sha256_hex("example.render");
  auto const descriptor = extension::activity_descriptor{.namespace_               = "example",
                                                         .name_                    = "render",
                                                         .contract_version_        = 1,
                                                         .input_schema_digest_     = digest,
                                                         .result_schema_digest_    = digest,
                                                         .result_nullable_         = false,
                                                         .effect_                  = store::activity_effect::pure,
                                                         .required_capabilities_   = {},
                                                         .max_concurrent_attempts_ = 4};
  if (auto registered = registry->register_extension(
          descriptor, [render_time] { return std::make_unique<render_handler>(render_time); }, on);
      !registered) {
    return std::unexpected(runtime::error{runtime::error_code::registration, std::string(registered.error().message())});
  }
  if (auto authorized = registry->authorize(descriptor.qualified_name(), {}); !authorized) {
    return std::unexpected(runtime::error{runtime::error_code::registration, std::string(authorized.error().message())});
  }
  return runtime::runtime::open({.database_ = {.path_ = database}, .extensions_ = registry});
}

auto serve(runtime::runtime& daemon, transport::daemon_lock const& lock) -> std::expected<transport::server, std::string> {
  if (auto recovered = daemon.recover(); !recovered) {
    return std::unexpected(std::string{recovered.error().message()});
  }
  if (auto installed = runtime::install_bundles(
          daemon.bundles(), std::filesystem::path{EXAMPLE_DIR} / "bundles", [&daemon] { return daemon.new_identifier(); },
          runtime::utc_now());
      !installed) {
    return std::unexpected(std::string{installed.error().message()});
  }
  if (auto started = daemon.start(); !started) {
    return std::unexpected(std::string{started.error().message()});
  }
  auto listening = transport::server::start(daemon, lock, {});
  if (!listening) {
    static_cast<void>(daemon.stop());
    return std::unexpected(std::string{listening.error().message()});
  }
  std::ofstream(ready_file(daemon.database().path())) << ::getpid() << '\n';
  return std::move(*listening);
}

auto ready_file(std::filesystem::path const& database) -> std::filesystem::path {
  return std::filesystem::path{database.string() + ".ready"};
}

} // namespace centurion::engine::example::shared_daemon
