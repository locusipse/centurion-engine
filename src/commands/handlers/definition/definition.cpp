/// @file
/// @brief Implements the `definition` command family.
module centurion.engine.commands.handlers.definition;

import std;
import centurion.engine.commands.context;
import centurion.engine.commands.handlers.shared;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;

namespace centurion::engine::commands::handlers {

// `definition modules <id>` (ADR-0029): the module map a definition froze, or one module's stored source.
auto definition_modules(context& invocation, definition_modules_arguments const& arguments) -> exit_code {
  auto host = open_runtime(invocation);
  if (!host) {
    return fail(invocation, host.error());
  }
  auto const id         = arguments.definition_;
  auto       definition = host->workflows().definition(id);
  if (!definition) {
    return fail(invocation, definition.error().message());
  }
  if (!*definition) {
    return refuse(invocation, exit_code::failure, std::format("error: no definition {}", id));
  }
  auto const& modules = (**definition).modules_;
  if (auto const wanted = arguments.source_) {
    auto const found = std::ranges::find(modules, *wanted, &store::definition_module::name_);
    if (found == modules.end()) {
      return refuse(invocation, exit_code::failure, std::format("error: definition {} has no module {}", id, *wanted));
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

} // namespace centurion::engine::commands::handlers
