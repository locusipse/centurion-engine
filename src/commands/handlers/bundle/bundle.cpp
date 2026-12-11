/// @file
/// @brief Implements the `bundle` command family.
module centurion.engine.commands.handlers.bundle;

import std;
import centurion.engine.commands.context;
import centurion.engine.commands.handlers.shared;
import centurion.engine.json;
import centurion.engine.store;

namespace centurion::engine::commands::handlers {

namespace {

auto bundle_install(cli::arguments const& args, context& invocation) -> exit_code {
  auto host = open_runtime(invocation);
  if (!host) {
    return fail(invocation, host.error());
  }
  auto installed = runtime::install_bundles(
      host->bundles(), *args.value("path"), [&host] { return host->new_identifier(); }, runtime::utc_now(), host->lua_modules());
  if (!installed) {
    return fail(invocation, installed.error());
  }
  json::writer out;
  out.begin_array();
  for (auto const& report : *installed) {
    if (invocation.json_) {
      out.begin_object()
          .key("bundle")
          .value(report.qualified_name_)
          .key("source_sha256")
          .value(report.source_sha256_)
          .key("reinstalled")
          .value(report.reinstalled_)
          .end_object();
    } else {
      invocation.out_ << std::format("{} {} ({})\n", report.reinstalled_ ? "unchanged" : "installed", report.qualified_name_,
                                     report.source_sha256_.substr(0, 12));
    }
  }
  out.end_array();
  if (invocation.json_) {
    invocation.out_ << out.finish().value_or("[]") << '\n';
  }
  return exit_code::ok;
}

auto bundle_list(cli::arguments const&, context& invocation) -> exit_code {
  auto host = open_runtime(invocation);
  if (!host) {
    return fail(invocation, host.error());
  }
  json::writer               out;
  std::optional<std::string> cursor;
  out.begin_array();
  while (true) {
    auto page = host->bundles().authorized_bundles(invocation.principal_,
                                                   cursor ? std::optional<std::string_view>{*cursor} : std::nullopt, 100);
    if (!page) {
      return fail(invocation, page.error().message());
    }
    for (auto const& entry : *page) {
      if (invocation.json_) {
        out.begin_object()
            .key("bundle")
            .value(entry.bundle_.qualified_name_)
            .key("published")
            .value(entry.state_ == store::bundle_admission_state::published)
            .end_object();
      } else {
        invocation.out_ << entry.bundle_.qualified_name_
                        << (entry.state_ == store::bundle_admission_state::published ? "  (published)" : "") << '\n';
      }
    }
    if (page->size() < 100) {
      break;
    }
    cursor = page->back().bundle_.id_;
  }
  out.end_array();
  if (invocation.json_) {
    invocation.out_ << out.finish().value_or("[]") << '\n';
  }
  return exit_code::ok;
}

auto bundle_lifecycle(cli::arguments const& args, context& invocation, bool publish) -> exit_code {
  auto selector = parse_selector(*args.value("bundle"));
  if (!selector || !selector->second) {
    invocation.err_ << "error: name the bundle as name@version\n";
    return exit_code::usage;
  }
  auto host = open_runtime(invocation);
  if (!host) {
    return fail(invocation, host.error());
  }
  auto changed = publish ? host->bundles().publish(selector->first, *selector->second, runtime::utc_now())
                         : host->bundles().retire(selector->first, *selector->second, runtime::utc_now());
  if (!changed) {
    return fail(invocation, changed.error().message());
  }
  invocation.out_ << std::format("{} {}\n", publish ? "published" : "retired", changed->qualified_name_);
  return exit_code::ok;
}

} // namespace

auto add_bundle_commands(cli::application& application, runtime::runtime_options const& base, global_defaults const& defaults)
    -> std::expected<void, std::string> {
  application.describe({"bundle"}, "install and manage workflow bundles");
  auto const                selector = cli::positional_spec{.name_ = "bundle", .help_ = "name@version"};
  std::vector<cli::command> commands{
      {.path_        = {"bundle", "install"},
       .help_        = "install and publish a bundle directory, or a directory of them",
       .positionals_ = {{.name_ = "path", .help_ = "bundle directory"}},
       .handler_     = bind(base, defaults, bundle_install)},
      {.path_    = {"bundle", "list"},
       .help_    = "list the bundles the principal may start",
       .handler_ = bind(base, defaults, bundle_list)},
      {.path_        = {"bundle", "publish"},
       .help_        = "make a version the one new starts select",
       .positionals_ = {selector},
       .handler_ =
           bind(base, defaults,
                [](cli::arguments const& args, context& invocation) { return bundle_lifecycle(args, invocation, true); })},
      {.path_        = {"bundle", "retire"},
       .help_        = "stop admitting runs of a version",
       .positionals_ = {selector},
       .handler_ =
           bind(base, defaults,
                [](cli::arguments const& args, context& invocation) { return bundle_lifecycle(args, invocation, false); })},
  };
  for (auto& added : commands) {
    if (auto registered = application.add(std::move(added)); !registered) {
      return registered;
    }
  }
  return {};
}

} // namespace centurion::engine::commands::handlers
