/// @file
/// @brief Implements the `custom-cli` example's run and its own command.
module centurion.engine.example.custom_cli.cli;

import std;
import etcli;
import etcli.run;
import centurion.engine.commands;
import centurion.engine.runtime;
import centurion.engine.store;

namespace centurion::engine::example::custom_cli {

namespace {

namespace cmd = centurion::engine::commands;

// What `tally` reads from its invocation.
struct tally_arguments {
  bool live_{}; // `--live`
};

// `tally`: the context carries the database and principal the global options named, as it does for the families.
auto tally(cmd::context& invocation, tally_arguments const& arguments) -> cmd::exit_code {
  auto host = runtime::runtime::open(invocation.options_);
  if (!host) {
    invocation.failure_ = std::format("error: {}", host.error().message());
    return cmd::exit_code::failure;
  }
  auto runs = host->workflows().owned_runs_page(
      invocation.principal_, store::run_filter{.live_only_ = arguments.live_, .status_ = std::nullopt}, std::nullopt, 1000);
  if (!runs) {
    invocation.failure_ = std::format("error: {}", runs.error().message());
    return cmd::exit_code::failure;
  }
  if (invocation.json_) {
    invocation.out_ << std::format(R"({{"runs":{}}})", runs->size()) << '\n';
  } else {
    invocation.out_ << std::format("{} run(s)\n", runs->size()) << std::flush;
  }
  return cmd::exit_code::ok;
}

// `run latest`: a command of this binary's in the engine's `run` group. It reads no values of its own, so the handler is
// plain; it opens the same context as the engine's `run` commands.
auto run_latest(cmd::context& invocation) -> cmd::exit_code {
  auto host = runtime::runtime::open(invocation.options_);
  if (!host) {
    invocation.failure_ = std::format("error: {}", host.error().message());
    return cmd::exit_code::failure;
  }
  auto runs = host->workflows().owned_runs_page(invocation.principal_,
                                                store::run_filter{.live_only_ = false, .status_ = std::nullopt}, std::nullopt, 1);
  if (!runs) {
    invocation.failure_ = std::format("error: {}", runs.error().message());
    return cmd::exit_code::failure;
  }
  if (runs->empty()) {
    invocation.failure_ = "error: the principal owns no run";
    return cmd::exit_code::failure;
  }
  invocation.out_ << runs->front().id_ << '\n' << std::flush;
  return cmd::exit_code::ok;
}

} // namespace

auto run(std::span<char const* const> argv, std::ostream& out, std::ostream& err) -> int {
  auto       host  = cmd::session{runtime::runtime_options{}, out, err};
  auto const table = cmd::handlers_of<tree>(etcli::on<"">(cmd::group(host)), cmd::db_entries(host), cmd::bundle_entries(host),
                                            cmd::run_entries(host), etcli::on<"run latest">(cmd::handle(host, &run_latest)),
                                            etcli::on<"tally">(cmd::handle(host, &tally, [](auto const& call) {
                                              return tally_arguments{cmd::field<"--live">(call)};
                                            })));
  return etcli::run(tree, table, etcli::borrowed_arguments::from_process(static_cast<int>(argv.size()), argv.data()),
                    host.run_options());
}

} // namespace centurion::engine::example::custom_cli
