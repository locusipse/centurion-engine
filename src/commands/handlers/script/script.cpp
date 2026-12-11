/// @file
/// @brief Implements the `script` command family.
module centurion.engine.commands.handlers.script;

import std;
import centurion.engine.commands.context;
import centurion.engine.commands.handlers.shared;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.store;
import centurion.engine.workflow;

namespace centurion::engine::commands::handlers {

namespace {

// `--modules DIR` (ADR-0029): every `.lua` file under it, other than the script itself, is one of its modules.
auto script_modules(cli::arguments const& args, std::filesystem::path const& script)
    -> std::expected<std::vector<store::definition_module>, runtime::error> {
  auto const directory = args.value("modules");
  if (!directory) {
    return std::vector<store::definition_module>{};
  }
  return runtime::read_lua_modules(*directory, script);
}

auto script_check(cli::arguments const& args, context& invocation) -> exit_code {
  auto const path   = std::filesystem::path{*args.value("file")};
  auto       source = read_text(path);
  if (!source) {
    return fail(invocation, source.error());
  }
  auto modules = script_modules(args, path);
  if (!modules) {
    return fail(invocation, modules.error());
  }
  auto host = open_runtime(invocation);
  if (!host) {
    return fail(invocation, host.error());
  }
  auto result = runtime::check_script(*host, *source, args.value("engine-version").value_or(""),
                                      args.value("input").value_or("{}"), std::move(*modules));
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
  auto modules = script_modules(args, path);
  if (!modules) {
    return fail(invocation, modules.error());
  }
  // ADR-0030: the run's grants, as a JSON array of {"capability": NAME, "limits": {…}}.
  auto grants = runtime::parse_grants_json(args.value("grants").value_or("[]"));
  if (!grants) {
    invocation.err_ << "error: --grants: " << grants.error().message() << '\n';
    return exit_code::usage;
  }
  // ADR-0032: what the run records of its capability calls.
  auto const effects_text = args.value("effects").value_or("{}");
  auto       effects      = runtime::parse_effects_json(effects_text);
  if (!effects) {
    invocation.err_ << "error: --effects: " << effects.error().message() << '\n';
    return exit_code::usage;
  }
  if (auto refused = refuse_local(invocation, args.flag("local"))) {
    return *refused;
  }
  if (through_daemon(invocation, args.flag("local"))) {
    // Client mode (ADR-0014, ADR-0026): the daemon starts the run, and evaluates it.
    auto input = json::document::parse(args.value("input").value_or("{}"));
    if (!input) {
      invocation.err_ << "error: --input is not JSON\n";
      return exit_code::usage;
    }
    auto request = json::writer{};
    request.begin_object().key("name").value(path.stem().string()).key("source").value(std::string_view{*source});
    if (auto const version = args.value("engine-version")) {
      request.key("engine_version").value(*version);
    }
    if (!modules->empty()) {
      request.key("modules").begin_object();
      for (auto const& module : *modules) {
        request.key(module.name_).value(std::string_view{module.source_});
      }
      request.end_object();
    }
    if (!grants->empty()) {
      request.key("grants").begin_array();
      for (auto const& grant : *grants) {
        auto limits = json::document::parse(grant.limits_json_);
        request.begin_object().key("capability").value(grant.capability_).key("limits").value(limits->root()).end_object();
      }
      request.end_array();
    }
    if (args.value("effects")) {
      auto const parsed = json::document::parse(effects_text);
      request.key("effects").value(parsed->root());
    }
    request.key("input").value(input->root()).key("request_key").value(crypto::random_hex_token());
    request.end_object();
    if (auto through = start_through_daemon(invocation, "run.start_script", request.finish().value_or("{}"), args.flag("wait"),
                                            wait_timeout(args))) {
      return *through;
    }
  }
  auto host = open_runtime(invocation);
  if (!host) {
    return fail(invocation, host.error());
  }
  auto run = runtime::start_script_run(*host, runtime::script_start{.source_         = std::move(*source),
                                                                    .name_           = path.stem().string(),
                                                                    .engine_version_ = args.value("engine-version").value_or(""),
                                                                    .input_json_     = args.value("input").value_or("{}"),
                                                                    .principal_      = invocation.principal_,
                                                                    .modules_        = std::move(*modules),
                                                                    .grants_         = std::move(*grants),
                                                                    .effects_        = *effects});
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

auto add_script_commands(cli::application& application, runtime::runtime_options const& base, global_defaults const& defaults)
    -> std::expected<void, std::string> {
  application.describe({"script"}, "check or run a Lua script directly");
  auto const file  = cli::positional_spec{.name_ = "file", .help_ = "Lua script"};
  auto const input = cli::option_spec{.name_ = "input", .help_ = "input JSON", .default_ = "{}"};
  auto const version =
      cli::option_spec{.name_ = "engine-version",
                       .help_ = "Lua host surface, such as lua-5.5-v5 (default: lua-5.5-v4 with extensions, else lua-5.5-v2)"};
  auto const modules = cli::option_spec{.name_ = "modules",
                                        .help_ = "directory of the script's Lua modules, for lua-5.5-v10 and later (`require`)"};
  std::vector<cli::command> commands{
      {.path_        = {"script", "check"},
       .help_        = "evaluate a script once against an empty history, storing nothing",
       .positionals_ = {file},
       .options_     = {input, version, modules},
       .handler_     = bind(base, defaults, script_check)},
      {.path_        = {"script", "run"},
       .help_        = "install a script as a generated definition and start a run of it",
       .positionals_ = {file},
       .options_     = {input,
                        version,
                        modules,
                        {.name_ = "grants",
                         .help_ = R"(the run's capability grants, as JSON: [{"capability":"NAME","limits":{...}}])"},
                        effects_option,
                        {.name_ = "wait",
                         .help_ = "wait until the run settles (through the daemon when one serves the database)",
                         .flag_ = true},
                        {.name_ = "timeout", .help_ = "seconds to wait with --wait", .default_ = "600"},
                        {.name_ = "local",
                         .help_ = "start and evaluate in this process; refused while a daemon serves the database",
                         .flag_ = true}},
       .handler_     = bind(base, defaults, script_run)},
  };
  for (auto& added : commands) {
    if (auto registered = application.add(std::move(added)); !registered) {
      return registered;
    }
  }
  return {};
}

} // namespace centurion::engine::commands::handlers
