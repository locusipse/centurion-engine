/// @file
/// @brief Implements the `definition` command family.
module centurion.engine.commands.handlers.definition;

import std;
import centurion.engine.commands.context;
import centurion.engine.commands.handlers.shared;
import centurion.engine.json;
import centurion.engine.store;

namespace centurion::engine::commands::handlers {

namespace {

// `definition modules <id>` (ADR-0029): the module map a definition froze, or one module's stored source.
auto definition_modules(cli::arguments const& args, context& invocation) -> exit_code {
  auto host = open_runtime(invocation);
  if (!host) {
    return fail(invocation, host.error());
  }
  auto const id         = *args.value("definition");
  auto       definition = host->workflows().definition(id);
  if (!definition) {
    return fail(invocation, definition.error().message());
  }
  if (!*definition) {
    invocation.err_ << std::format("error: no definition {}\n", id);
    return exit_code::failure;
  }
  auto const& modules = (**definition).modules_;
  if (auto const wanted = args.value("source")) {
    auto const found = std::ranges::find(modules, *wanted, &store::definition_module::name_);
    if (found == modules.end()) {
      invocation.err_ << std::format("error: definition {} has no module {}\n", id, *wanted);
      return exit_code::failure;
    }
    invocation.out_ << found->source_;
    return exit_code::ok;
  }
  if (invocation.json_) {
    json::writer out;
    out.begin_array();
    for (auto const& module : modules) {
      out.begin_object().key("name").value(module.name_).key("source_sha256").value(module.source_sha256_).end_object();
    }
    out.end_array();
    invocation.out_ << out.finish().value_or("[]") << '\n';
    return exit_code::ok;
  }
  for (auto const& module : modules) {
    invocation.out_ << std::format("{}  {}\n", module.source_sha256_, module.name_);
  }
  return exit_code::ok;
}

} // namespace

auto add_definition_commands(cli::application& application, runtime::runtime_options const& base, global_defaults const& defaults)
    -> std::expected<void, std::string> {
  application.describe({"definition"}, "inspect installed workflow definitions");
  std::vector<cli::command> commands{
      {.path_        = {"definition", "modules"},
       .help_        = "list the Lua modules a definition froze (lua-5.5-v10 and later), or print one's source",
       .positionals_ = {{.name_ = "definition", .help_ = "definition id"}},
       .options_     = {{.name_ = "source", .help_ = "print this module's stored source"}},
       .handler_     = bind(base, defaults, definition_modules)},
  };
  for (auto& added : commands) {
    if (auto registered = application.add(std::move(added)); !registered) {
      return registered;
    }
  }
  return {};
}

} // namespace centurion::engine::commands::handlers
