/// @file
/// @brief Implements the `bundle` command family.
module centurion.engine.commands.handlers.bundle;

import std;
import centurion.engine.commands.context;
import centurion.engine.commands.handlers.shared;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;

namespace centurion::engine::commands::handlers {

namespace {

// A bundle's content digest, or null when it cannot be known.
auto write_content_sha256(json::writer& out, std::string_view digest) -> void {
  out.key("content_sha256");
  if (digest.empty()) {
    out.null();
  } else {
    out.value(digest);
  }
}

} // namespace

auto bundle_install(context& invocation, bundle_install_arguments const& arguments) -> exit_code {
  auto host = open_runtime(invocation);
  if (!host) {
    return fail(invocation, host.error());
  }
  auto installed = runtime::install_bundles(
      host->bundles(), arguments.path_, [&host] { return host->new_identifier(); }, runtime::utc_now(), host->lua_modules(),
      host->convert_command());
  if (!installed) {
    return fail(invocation, installed.error());
  }
  json::writer out;
  out.begin_array();
  for (auto const& report : *installed) {
    if (invocation.json_) {
      out.begin_object().key("bundle").value(report.qualified_name_).key("source_sha256").value(report.source_sha256_);
      write_content_sha256(out, report.content_sha256_);
      out.key("reinstalled").value(report.reinstalled_).key("kept_host_modules").value(report.kept_host_modules_).end_object();
    } else {
      invocation.out_ << std::format("{} {} ({}){}\n", report.reinstalled_ ? "unchanged" : "installed", report.qualified_name_,
                                     report.source_sha256_.substr(0, 12),
                                     report.kept_host_modules_ ? ", keeps another copy of the host's modules" : "");
    }
  }
  out.end_array();
  if (invocation.json_) {
    invocation.out_ << out.finish().value_or("[]") << '\n';
  }
  return exit_code::ok;
}

auto bundle_list(context& invocation) -> exit_code {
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
        auto definition = host->workflows().definition(entry.bundle_.definition_id_);
        if (!definition || !*definition) {
          return fail(invocation, "a bundle names a missing definition");
        }
        out.begin_object()
            .key("bundle")
            .value(entry.bundle_.qualified_name_)
            .key("published")
            .value(entry.state_ == store::bundle_admission_state::published);
        write_content_sha256(out, runtime::installed_content_sha256(**definition, entry.bundle_.identity_.manifest_json_));
        out.end_object();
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

namespace {

auto bundle_lifecycle(context& invocation, bundle_selector_arguments const& arguments, bool publish) -> exit_code {
  auto selector = parse_selector(arguments.bundle_);
  if (!selector || !selector->second) {
    return refuse(invocation, exit_code::usage, "error: name the bundle as name@version");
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

auto bundle_publish(context& invocation, bundle_selector_arguments const& arguments) -> exit_code {
  return bundle_lifecycle(invocation, arguments, true);
}

auto bundle_retire(context& invocation, bundle_selector_arguments const& arguments) -> exit_code {
  return bundle_lifecycle(invocation, arguments, false);
}

} // namespace centurion::engine::commands::handlers
