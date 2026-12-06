/// @file
/// @brief Implements the invocation context.
module centurion.engine.commands.context;

import std;

namespace centurion::engine::commands {

auto add_globals(cli::application& application, global_defaults const& defaults) -> std::expected<void, std::string> {
  auto const* environment = defaults.database_variable_.empty() ? nullptr : std::getenv(defaults.database_variable_.c_str());
  auto        database    = environment != nullptr && *environment != '\0' ? std::string{environment} : defaults.database_file_;
  for (auto option : {
           cli::option_spec{.name_ = "database", .help_ = "SQLite database file", .default_ = std::move(database)},
           cli::option_spec{.name_ = "principal", .help_ = "acting principal", .default_ = defaults.principal_},
           cli::option_spec{.name_ = "json", .help_ = "machine-readable output", .flag_ = true},
       }) {
    if (auto added = application.add_global(std::move(option)); !added) {
      return added;
    }
  }
  return {};
}

auto bind(runtime::runtime_options base, handler implementation) -> cli::handler {
  return
      [base = std::move(base), implementation = std::move(implementation)](cli::arguments const& args, cli::streams& io) -> int {
        context invocation{.options_   = base,
                           .principal_ = args.value("principal").value_or("local"),
                           .json_      = args.flag("json"),
                           .out_       = io.out_,
                           .err_       = io.err_};
        if (auto database = args.value("database")) {
          invocation.options_.database_.path_ = std::move(*database);
        }
        return static_cast<int>(implementation(args, invocation));
      };
}

} // namespace centurion::engine::commands
