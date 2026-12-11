/// @file
/// @brief Implements the invocation context.
module centurion.engine.commands.context;

import std;

namespace centurion::engine::commands {

auto daemon_mode_name(daemon_mode mode) -> std::string_view {
  switch (mode) {
  case daemon_mode::never:
    return "never";
  case daemon_mode::join:
    return "join";
  case daemon_mode::automatic:
    return "auto";
  }
  return "join";
}

auto parse_daemon_mode(std::string_view text) -> std::optional<daemon_mode> {
  for (auto const mode : {daemon_mode::never, daemon_mode::join, daemon_mode::automatic}) {
    if (text == daemon_mode_name(mode)) {
      return mode;
    }
  }
  return std::nullopt;
}

auto parse_duration(std::string_view text) -> std::optional<std::chrono::milliseconds> {
  auto count               = std::int64_t{};
  auto const [end, status] = std::from_chars(text.data(), text.data() + text.size(), count);
  if (status != std::errc{} || count < 0) {
    return std::nullopt;
  }
  auto const unit = text.substr(static_cast<std::size_t>(end - text.data()));
  auto const in   = [count](std::int64_t scale) -> std::optional<std::chrono::milliseconds> {
    if (count > std::numeric_limits<std::int64_t>::max() / scale) {
      return std::nullopt;
    }
    return std::chrono::milliseconds{count * scale};
  };
  if (unit == "ms") {
    return in(1);
  }
  if (unit == "s") {
    return in(1'000);
  }
  if (unit == "m") {
    return in(60'000);
  }
  if (unit == "h") {
    return in(3'600'000);
  }
  if (unit.empty() && count == 0) {
    return std::chrono::milliseconds::zero();
  }
  return std::nullopt;
}

auto add_globals(cli::application& application, global_defaults const& defaults) -> std::expected<void, std::string> {
  auto const* environment = defaults.database_variable_.empty() ? nullptr : std::getenv(defaults.database_variable_.c_str());
  auto        database    = environment != nullptr && *environment != '\0' ? std::string{environment} : defaults.database_file_;
  for (auto option : {
           cli::option_spec{.name_ = "database", .help_ = "SQLite database file", .default_ = std::move(database)},
           cli::option_spec{.name_ = "principal", .help_ = "acting principal", .default_ = defaults.principal_},
           cli::option_spec{.name_ = "json", .help_ = "machine-readable output", .flag_ = true},
           cli::option_spec{.name_    = "daemon",
                            .help_    = "never (in-process), join (the daemon serving the database, else in-process) or "
                                        "auto (that daemon, else one started on demand)",
                            .default_ = std::string{daemon_mode_name(defaults.daemon_mode_)}},
           cli::option_spec{
               .name_ = "daemon-wait", .help_ = "how long to wait for a daemon to answer, such as 10s", .default_ = "10s"},
       }) {
    if (auto added = application.add_global(std::move(option)); !added) {
      return added;
    }
  }
  return {};
}

auto bind(runtime::runtime_options base, global_defaults const& defaults, handler implementation) -> cli::handler {
  auto daemon = daemon_settings{.mode_      = defaults.daemon_mode_,
                                .wait_      = std::chrono::seconds{10},
                                .command_   = defaults.daemon_command_,
                                .idle_exit_ = defaults.daemon_idle_exit_,
                                .server_    = defaults.server_};
  return [base = std::move(base), daemon = std::move(daemon),
          implementation = std::move(implementation)](cli::arguments const& args, cli::streams& io) -> int {
    context invocation{.options_   = base,
                       .principal_ = args.value("principal").value_or("local"),
                       .json_      = args.flag("json"),
                       .out_       = io.out_,
                       .err_       = io.err_,
                       .daemon_    = daemon};
    if (auto database = args.value("database")) {
      invocation.options_.database_.path_ = std::move(*database);
    }
    if (auto mode = args.value("daemon")) {
      auto parsed = parse_daemon_mode(*mode);
      if (!parsed) {
        io.err_ << std::format("error: --daemon is never, join or auto, not {}\n", *mode);
        return static_cast<int>(exit_code::usage);
      }
      invocation.daemon_.mode_ = *parsed;
    }
    if (auto wait = args.value("daemon-wait")) {
      auto parsed = parse_duration(*wait);
      if (!parsed) {
        io.err_ << std::format("error: --daemon-wait is not a duration such as 500ms, 10s or 1m: {}\n", *wait);
        return static_cast<int>(exit_code::usage);
      }
      invocation.daemon_.wait_ = *parsed;
    }
    return static_cast<int>(implementation(args, invocation));
  };
}

auto bind(runtime::runtime_options base, handler implementation) -> cli::handler {
  return commands::bind(std::move(base), global_defaults{}, std::move(implementation));
}

} // namespace centurion::engine::commands
