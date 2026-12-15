/// @file
/// @brief Implements the invocation context, the session and failure reporting.
module centurion.engine.commands.context;

import std;

namespace centurion::engine::commands {

namespace {

constexpr auto named_codes = std::array{exit_code::ok,         exit_code::failure,     exit_code::usage,
                                        exit_code::run_failed, exit_code::run_waiting, exit_code::diverged};

} // namespace

auto exit_code_name(exit_code code) -> std::string_view {
  switch (code) {
  case exit_code::ok:
    return "ok";
  case exit_code::failure:
    return "failure";
  case exit_code::usage:
    return "usage";
  case exit_code::run_failed:
    return "run_failed";
  case exit_code::run_waiting:
    return "run_waiting";
  case exit_code::diverged:
    return "diverged";
  }
  return "failure";
}

auto exit_code_named(std::string_view name) -> std::optional<exit_code> {
  for (auto const code : named_codes) {
    if (exit_code_name(code) == name) {
      return code;
    }
  }
  return std::nullopt;
}

ostream_writer::ostream_writer(std::ostream& stream) noexcept : _stream(&stream) {
}

auto ostream_writer::operator()(std::string_view text) const -> bool {
  _stream->write(text.data(), static_cast<std::streamsize>(text.size()));
  return !_stream->fail();
}

auto ostream_writer::flush() const -> bool {
  _stream->flush();
  return !_stream->fail();
}

auto process_environment::operator()(std::string_view name) const -> std::optional<std::string_view> {
  auto const* value = std::getenv(std::string{name}.c_str());
  if (value == nullptr || *value == '\0') {
    return std::nullopt;
  }
  return std::string_view{value};
}

auto failure_reporter::operator()(etcli::handler_failure const& failure, etcli::writer const& err) const -> std::optional<int> {
  auto const code = exit_code_named(failure.name_);
  if (!code) {
    auto line = std::format("error: {}{}{}\n", failure.name_, failure.message_ ? ": " : "", failure.message_.value_or(""));
    static_cast<void>(err(line));
    return std::nullopt;
  }
  if (failure.message_) {
    auto line = std::string{*failure.message_};
    line += '\n';
    static_cast<void>(err(line));
  }
  return static_cast<int>(*code);
}

session::session(runtime::runtime_options base, std::ostream& out, std::ostream& err, daemon_defaults daemon)
    : _base(std::move(base)), _out(&out), _err(&err), _daemon(std::move(daemon)), _out_writer(out), _err_writer(err) {
}

auto session::open(globals const& given) const -> context {
  auto invocation                     = context{.options_   = _base,
                                                .principal_ = std::string{given.principal_},
                                                .json_      = given.json_,
                                                .out_       = *_out,
                                                .err_       = *_err,
                                                .daemon_    = daemon_settings{.mode_      = given.daemon_,
                                                                              .wait_      = given.wait_,
                                                                              .command_   = _daemon.command_,
                                                                              .idle_exit_ = _daemon.idle_exit_,
                                                                              .server_    = _daemon.server_}};
  invocation.options_.database_.path_ = std::filesystem::path{given.database_};
  return invocation;
}

auto session::finish(context& invocation, exit_code code) -> etcli::handler_result {
  if (code == exit_code::ok) {
    return {};
  }
  // The failure's text outlives this call, in the session, until the runner has reported it.
  _failure = std::move(invocation.failure_);
  return std::unexpected(etcli::handler_failure{
      .name_ = exit_code_name(code), .message_ = _failure.empty() ? std::nullopt : std::optional<std::string_view>{_failure}});
}

auto session::usage(std::string line) -> etcli::handler_result {
  _failure = std::move(line);
  return std::unexpected(
      etcli::handler_failure{.name_ = exit_code_name(exit_code::usage), .message_ = std::string_view{_failure}});
}

auto session::run_options(std::string_view version) -> etcli::run_options {
  return etcli::run_options{.stdout_             = _out_writer,
                            .stderr_             = _err_writer,
                            .version_            = version,
                            .on_handler_failure_ = _reporter,
                            .environment_        = _environment};
}

} // namespace centurion::engine::commands
