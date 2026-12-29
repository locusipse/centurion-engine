/// @file
/// @brief Implements the `script` command family.
module centurion.engine.commands.handlers.script;

import std;
import centurion.engine.commands.context;
import centurion.engine.commands.handlers.shared;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.engine.workflow;

namespace centurion::engine::commands::handlers {

namespace {

// `--modules DIR`: every `.lua` file under it, other than the script itself, is one of its modules.
auto script_modules(std::optional<std::string> const& directory, std::filesystem::path const& script)
    -> std::expected<std::vector<store::definition_module>, runtime::error> {
  if (!directory) {
    return std::vector<store::definition_module>{};
  }
  return runtime::read_lua_modules(*directory, script);
}

} // namespace

auto script_check(context& invocation, script_check_arguments const& arguments) -> exit_code {
  auto const path   = std::filesystem::path{arguments.file_};
  auto       source = read_text(path);
  if (!source) {
    return fail(invocation, source.error());
  }
  auto modules = script_modules(arguments.modules_, path);
  if (!modules) {
    return fail(invocation, modules.error());
  }
  auto host = open_runtime(invocation);
  if (!host) {
    return fail(invocation, host.error());
  }
  auto result =
      runtime::check_script(*host, *source, arguments.engine_version_.value_or(""), arguments.input_, std::move(*modules));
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

auto script_run(context& invocation, script_run_arguments const& arguments) -> exit_code {
  auto const path   = std::filesystem::path{arguments.file_};
  auto       source = read_text(path);
  if (!source) {
    return fail(invocation, source.error());
  }
  auto modules = script_modules(arguments.modules_, path);
  if (!modules) {
    return fail(invocation, modules.error());
  }
  // The run's grants, as a JSON array of {"capability": NAME, "limits": {…}}.
  auto grants = runtime::parse_grants_json(arguments.grants_.value_or("[]"));
  if (!grants) {
    return refuse(invocation, exit_code::usage, std::format("error: --grants: {}", grants.error().message()));
  }
  // What the run records of its capability calls.
  auto const effects_text = arguments.effects_.value_or("{}");
  auto       effects      = runtime::parse_effects_json(effects_text);
  if (!effects) {
    return refuse(invocation, exit_code::usage, std::format("error: --effects: {}", effects.error().message()));
  }
  if (auto refused = refuse_local(invocation, arguments.local_)) {
    return *refused;
  }
  // Made once: a start the daemon took and never answered is then found again when this process makes it.
  auto const key = crypto::random_hex_token();
  if (through_daemon(invocation, arguments.local_)) {
    // Client mode: the daemon starts the run, and evaluates it.
    auto input = json::document::parse(arguments.input_);
    if (!input) {
      return refuse(invocation, exit_code::usage, "error: --input is not JSON");
    }
    auto request = json::writer{};
    request.begin_object().key("name").value(path.stem().string()).key("source").value(std::string_view{*source});
    if (auto const version = arguments.engine_version_) {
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
    if (arguments.effects_) {
      auto const parsed = json::document::parse(effects_text);
      request.key("effects").value(parsed->root());
    }
    request.key("input").value(input->root()).key("request_key").value(std::string_view{key});
    request.end_object();
    if (auto through = start_through_daemon(invocation, "run.start_script", request.finish().value_or("{}"), arguments.wait_,
                                            wait_timeout(arguments.timeout_))) {
      return *through;
    }
  }
  auto host = open_runtime(invocation);
  if (!host) {
    return fail(invocation, host.error());
  }
  auto run = runtime::start_script_run(*host, runtime::script_start{.source_         = std::move(*source),
                                                                    .name_           = path.stem().string(),
                                                                    .engine_version_ = arguments.engine_version_.value_or(""),
                                                                    .input_json_     = arguments.input_,
                                                                    .principal_      = invocation.principal_,
                                                                    .request_key_    = key,
                                                                    .modules_        = std::move(*modules),
                                                                    .grants_         = std::move(*grants),
                                                                    .effects_        = *effects});
  if (!run) {
    return fail(invocation, run.error());
  }
  if (arguments.wait_) {
    return drive(*host, invocation, run->id_, wait_timeout(arguments.timeout_));
  }
  print_run(invocation, *run);
  return exit_code::ok;
}

} // namespace centurion::engine::commands::handlers
