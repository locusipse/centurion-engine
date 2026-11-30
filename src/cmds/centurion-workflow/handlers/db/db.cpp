/// @file
/// @brief Implements the `db` command family.
module centurion.engine.cmd.centurion_workflow.handlers.db;

import std;
import centurion.engine.cmd.centurion_workflow.context;
import centurion.engine.cmd.centurion_workflow.handlers.shared;
import centurion.engine.json;
import centurion.engine.store;

namespace centurion::engine::cmd::centurion_workflow::handlers {

namespace {

auto db_migrate(cli::arguments const&, context& invocation) -> exit_code {
  auto database = store::database::open(invocation.options_.database_);
  if (!database) {
    return fail(invocation, database.error().message());
  }
  auto applied = store::migrate(*database);
  if (!applied) {
    return fail(invocation, applied.error().message());
  }
  invocation.out_ << (invocation.json_ ? std::format(R"({{"applied":{}}})", *applied)
                                       : std::format("applied {} migration(s)", *applied))
                  << '\n';
  return exit_code::ok;
}

auto db_status(cli::arguments const&, context& invocation) -> exit_code {
  auto database = store::database::open(invocation.options_.database_);
  if (!database) {
    return fail(invocation, database.error().message());
  }
  auto migrations = store::engine_migrations();
  auto status     = migrations ? migrations->status(*database) : std::unexpected(migrations.error());
  if (!status) {
    return fail(invocation, status.error().message());
  }
  json::writer out;
  out.begin_array();
  for (auto const& migration : *status) {
    if (invocation.json_) {
      out.begin_object()
          .key("version")
          .value(migration.version_)
          .key("description")
          .value(migration.description_)
          .key("applied")
          .value(migration.applied_)
          .end_object();
    } else {
      invocation.out_ << std::format("{:04}  {:<10}  {}\n", migration.version_, migration.applied_ ? "applied" : "pending",
                                     migration.description_);
    }
  }
  out.end_array();
  if (invocation.json_) {
    invocation.out_ << out.finish().value_or("[]") << '\n';
  }
  return exit_code::ok;
}

} // namespace

auto add_db_commands(cli::application& application, runtime::runtime_options const& base) -> std::expected<void, std::string> {
  application.describe({"db"}, "create and inspect the engine schema");
  std::vector<cli::command> commands{
      {.path_ = {"db", "migrate"}, .help_ = "apply pending engine migrations", .handler_ = bind(base, db_migrate)},
      {.path_    = {"db", "status"},
       .help_    = "list engine migrations and whether each is applied",
       .handler_ = bind(base, db_status)},
  };
  for (auto& added : commands) {
    if (auto registered = application.add(std::move(added)); !registered) {
      return registered;
    }
  }
  return {};
}

} // namespace centurion::engine::cmd::centurion_workflow::handlers
