/// @file
/// @brief Implements the invocation context.
module centurion.engine.cmd.centurion_workflow.context;

import std;

namespace centurion::engine::cmd::centurion_workflow {

auto add_globals(cli::application& application) -> std::expected<void, std::string> {
  auto const* environment = std::getenv("CENTURION_WORKFLOW_DATABASE");
  auto        database    = environment != nullptr && *environment != '\0' ? std::string{environment} : "centurion-workflow.db";
  for (auto option : {
           cli::option_spec{.name_ = "database", .help_ = "SQLite database file", .default_ = std::move(database)},
           cli::option_spec{.name_ = "principal", .help_ = "acting principal", .default_ = "local"},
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
        invocation.options_.database_.path_ = args.value("database").value_or("centurion-workflow.db");
        return static_cast<int>(implementation(args, invocation));
      };
}

} // namespace centurion::engine::cmd::centurion_workflow
