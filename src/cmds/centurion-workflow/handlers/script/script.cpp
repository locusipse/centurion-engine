/// @file
/// @brief Implements the `script` command family.
module centurion.engine.cmd.centurion_workflow.handlers.script;

import std;
import centurion.engine.cmd.centurion_workflow.context;
import centurion.engine.cmd.centurion_workflow.handlers.shared;
import centurion.engine.json;
import centurion.engine.workflow;

namespace centurion::engine::cmd::centurion_workflow::handlers {

namespace {

auto script_check(cli::arguments const& args, context& invocation) -> exit_code {
  auto source = read_text(*args.value("file"));
  if (!source) {
    return fail(invocation, source.error());
  }
  auto host = open_runtime(invocation);
  if (!host) {
    return fail(invocation, host.error());
  }
  auto result =
      runtime::check_script(*host, *source, args.value("engine-version").value_or(""), args.value("input").value_or("{}"));
  if (!result) {
    return fail(invocation, result.error());
  }
  if (invocation.json_) {
    json::writer out;
    out.begin_object().key("status").value(evaluation_name(result->status_));
    out.key("result");
    embed(out, result->result_json_);
    out.key("error");
    embed(out, result->error_json_);
    out.key("activity_type");
    if (result->activity_) {
      out.value(result->activity_->activity_type_);
    } else {
      out.null();
    }
    out.end_object();
    invocation.out_ << out.finish().value_or("{}") << '\n';
  } else {
    invocation.out_ << "first evaluation: " << evaluation_name(result->status_) << '\n';
    if (result->activity_) {
      invocation.out_ << std::format("  activity {} ({})\n", result->activity_->command_key_, result->activity_->activity_type_);
    }
    if (result->result_json_) {
      invocation.out_ << "  result: " << *result->result_json_ << '\n';
    }
    if (result->error_json_) {
      invocation.out_ << "  error:  " << *result->error_json_ << '\n';
    }
  }
  return result->status_ == workflow::evaluation_status::failed ? exit_code::failure : exit_code::ok;
}

auto script_run(cli::arguments const& args, context& invocation) -> exit_code {
  auto const path   = std::filesystem::path{*args.value("file")};
  auto       source = read_text(path);
  if (!source) {
    return fail(invocation, source.error());
  }
  auto host = open_runtime(invocation);
  if (!host) {
    return fail(invocation, host.error());
  }
  auto run = runtime::start_script_run(*host, runtime::script_start{.source_         = std::move(*source),
                                                                    .name_           = path.stem().string(),
                                                                    .engine_version_ = args.value("engine-version").value_or(""),
                                                                    .input_json_     = args.value("input").value_or("{}"),
                                                                    .principal_      = invocation.principal_});
  if (!run) {
    return fail(invocation, run.error());
  }
  if (args.flag("wait")) {
    return drive(*host, invocation, run->id_, wait_timeout(args));
  }
  print_run(invocation, *run);
  return exit_code::ok;
}

} // namespace

auto add_script_commands(cli::application& application, runtime::runtime_options const& base)
    -> std::expected<void, std::string> {
  application.describe({"script"}, "check or run a Lua script directly");
  auto const file  = cli::positional_spec{.name_ = "file", .help_ = "Lua script"};
  auto const input = cli::option_spec{.name_ = "input", .help_ = "input JSON", .default_ = "{}"};
  auto const version =
      cli::option_spec{.name_ = "engine-version",
                       .help_ = "Lua host surface, such as lua-5.5-v5 (default: lua-5.5-v4 with extensions, else lua-5.5-v2)"};
  std::vector<cli::command> commands{
      {.path_        = {"script", "check"},
       .help_        = "evaluate a script once against an empty history, storing nothing",
       .positionals_ = {file},
       .options_     = {input, version},
       .handler_     = bind(base, script_check)},
      {.path_        = {"script", "run"},
       .help_        = "install a script as a generated definition and start a run of it",
       .positionals_ = {file},
       .options_     = {input,
                        version,
                        {.name_ = "wait", .help_ = "run the workflow in this process until it settles", .flag_ = true},
                        {.name_ = "timeout", .help_ = "seconds to wait with --wait", .default_ = "600"}},
       .handler_     = bind(base, script_run)},
  };
  for (auto& added : commands) {
    if (auto registered = application.add(std::move(added)); !registered) {
      return registered;
    }
  }
  return {};
}

} // namespace centurion::engine::cmd::centurion_workflow::handlers
