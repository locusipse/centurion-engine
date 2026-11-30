/// @file
/// @brief Adapts CLI11 to the command-tree contract; CLI11 stays inside this unit.
module;

#include <CLI/CLI.hpp>

module centurion.engine.cli;

import std;

namespace centurion::engine::cli {

auto arguments::set(std::string name, std::string value) -> void {
  _values.insert_or_assign(std::move(name), std::move(value));
}

auto arguments::set_flag(std::string name) -> void {
  _flags.insert(std::move(name));
}

auto arguments::value(std::string_view name) const -> std::optional<std::string> {
  auto const found = _values.find(name);
  return found == _values.end() ? std::nullopt : std::optional{found->second};
}

auto arguments::flag(std::string_view name) const -> bool {
  return _flags.contains(name);
}

application::application(std::string name, std::string description)
    : _name(std::move(name)), _description(std::move(description)) {
}

auto application::add_global(option_spec added) -> std::expected<void, std::string> {
  if (added.name_.empty()) {
    return std::unexpected("a global option needs a name");
  }
  if (std::ranges::contains(_globals, added.name_, &option_spec::name_)) {
    return std::unexpected(std::format("global option --{} is already registered", added.name_));
  }
  _globals.push_back(std::move(added));
  return {};
}

auto application::add(command added) -> std::expected<void, std::string> {
  if (added.path_.empty() || !added.handler_) {
    return std::unexpected("a command needs a path and a handler");
  }
  if (std::ranges::contains(_commands, added.path_, &command::path_)) {
    std::string joined;
    for (auto const& word : added.path_) {
      joined += joined.empty() ? word : " " + word;
    }
    return std::unexpected(std::format("command '{}' is already registered", joined));
  }
  _commands.push_back(std::move(added));
  return {};
}

auto application::describe(std::vector<std::string> path, std::string help) -> void {
  _groups.insert_or_assign(std::move(path), std::move(help));
}

namespace {

// Storage CLI11 parses into, one slot per declared option and positional.
struct bound_options {
  std::vector<std::pair<std::string, std::string>> values;
  std::vector<std::pair<std::string, bool>>        flags;
};

// Declares @p options on @p target, binding each to a slot in @p storage.
auto bind_options(CLI::App& target, std::vector<option_spec> const& options, bound_options& storage) -> void {
  storage.values.reserve(storage.values.size() + options.size());
  storage.flags.reserve(storage.flags.size() + options.size());
  for (auto const& option : options) {
    if (option.flag_) {
      auto& slot = storage.flags.emplace_back(option.name_, false);
      target.add_flag("--" + option.name_, slot.second, option.help_);
    } else {
      auto& slot  = storage.values.emplace_back(option.name_, option.default_.value_or(""));
      auto* added = target.add_option("--" + option.name_, slot.second, option.help_);
      if (option.default_) {
        added->capture_default_str();
      }
    }
  }
}

// Copies the options CLI11 saw (or that have defaults) into @p parsed.
auto collect_options(CLI::App const& source, std::vector<option_spec> const& options, bound_options const& storage,
                     arguments& parsed) -> void {
  for (auto const& option : options) {
    if (option.flag_) {
      auto const found = std::ranges::find(storage.flags, option.name_, &std::pair<std::string, bool>::first);
      if (found->second) {
        parsed.set_flag(option.name_);
      }
    } else {
      auto const found = std::ranges::find(storage.values, option.name_, &std::pair<std::string, std::string>::first);
      if (source.count("--" + option.name_) > 0 || option.default_) {
        parsed.set(option.name_, found->second);
      }
    }
  }
}

struct bound_command {
  command const* spec{};
  CLI::App*      app{};
  bound_options  storage;
};

} // namespace

auto application::run(std::span<char const* const> argv, std::ostream& out, std::ostream& err) const -> int {
  CLI::App app{_description, _name};
  app.require_subcommand(1);
  // Globals are accepted after the command words too.
  app.fallthrough();
  bound_options globals;
  bind_options(app, _globals, globals);

  // One subcommand per path word; groups require a further subcommand.
  std::map<std::vector<std::string>, CLI::App*> groups;
  std::vector<std::unique_ptr<bound_command>>   bound;
  for (auto const& spec : _commands) {
    CLI::App*                parent = &app;
    std::vector<std::string> prefix;
    for (std::size_t index = 0; index + 1 < spec.path_.size(); ++index) {
      prefix.push_back(spec.path_[index]);
      auto found = groups.find(prefix);
      if (found == groups.end()) {
        auto const described = _groups.find(prefix);
        // CLI11 leaves a subcommand without a description out of help, so every group has one.
        auto* group = parent->add_subcommand(
            spec.path_[index], described == _groups.end() ? std::format("{} commands", spec.path_[index]) : described->second);
        group->require_subcommand(1);
        found = groups.emplace(prefix, group).first;
      }
      parent = found->second;
    }
    auto entry  = std::make_unique<bound_command>();
    entry->spec = &spec;
    entry->app  = parent->add_subcommand(spec.path_.back(), spec.help_);
    entry->storage.values.reserve(spec.positionals_.size() + spec.options_.size());
    for (auto const& positional : spec.positionals_) {
      auto& slot  = entry->storage.values.emplace_back(positional.name_, std::string{});
      auto* added = entry->app->add_option(positional.name_, slot.second, positional.help_);
      if (positional.required_) {
        added->required();
      }
    }
    bind_options(*entry->app, spec.options_, entry->storage);
    bound.push_back(std::move(entry));
  }

  try {
    app.parse(static_cast<int>(argv.size()), argv.data());
  } catch (CLI::CallForHelp const&) {
    out << app.help();
    return exit_help;
  } catch (CLI::CallForAllHelp const&) {
    out << app.help("", CLI::AppFormatMode::All);
    return exit_help;
  } catch (CLI::ParseError const& failure) {
    err << failure.what() << '\n';
    return exit_usage;
  }

  for (auto const& entry : bound) {
    if (!entry->app->parsed()) {
      continue;
    }
    arguments parsed;
    collect_options(app, _globals, globals, parsed);
    for (auto const& positional : entry->spec->positionals_) {
      auto const found = std::ranges::find(entry->storage.values, positional.name_, &std::pair<std::string, std::string>::first);
      if (entry->app->count(positional.name_) > 0) {
        parsed.set(positional.name_, found->second);
      }
    }
    collect_options(*entry->app, entry->spec->options_, entry->storage, parsed);
    streams io{.out_ = out, .err_ = err};
    try {
      return entry->spec->handler_(parsed, io);
    } catch (std::exception const& failure) {
      err << "error: " << failure.what() << '\n';
      return 1;
    }
  }
  err << "no command selected\n";
  return exit_usage;
}

} // namespace centurion::engine::cli
