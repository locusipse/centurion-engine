/// @file
/// @brief Implements the command-line run.
module centurion.engine.cmd.centurion_workflow.application;

import std;
import etcli;
import etcli.run;
import centurion.engine.commands;
import centurion.engine.runtime;

namespace centurion::engine::cmd::centurion_workflow {

auto run(std::span<char const* const> argv, runtime::runtime_options const& base, std::ostream& out, std::ostream& err,
         commands::daemon_defaults daemon) -> int {
  auto       host  = commands::session{base, out, err, std::move(daemon)};
  auto const table = commands::handlers_of<tree>(etcli::on<"">(commands::group(host)), commands::engine_entries(host),
                                                 commands::pool_entries(host));
  return etcli::run(tree, table, etcli::borrowed_arguments::from_process(static_cast<int>(argv.size()), argv.data()),
                    host.run_options());
}

} // namespace centurion::engine::cmd::centurion_workflow
