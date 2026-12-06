/// @file
/// @brief Entry point of the `lua-activity` example: `lua-activity [photo] [albums] [steady]`.
import std;
import centurion.engine.example.lua_activity.toys;
import centurion.engine.example.support;
import centurion.engine.extension;
import centurion.engine.runtime;
import centurion.engine.store;

/// Labels one photo with the Lua activity, then prints the result and the effect log.
/// @param argc Argument count.
/// @param argv The program name, then optionally the photo (default `p1`), its albums as a comma-separated list
///             (default `42,7`), and `steady` to keep `kv.get` from failing once.
/// @return 0 when the run completed, 1 otherwise.
auto main(int argc, char** argv) -> int {
  namespace example = centurion::engine::example;
  namespace rt      = centurion::engine::runtime;
  namespace st      = centurion::engine::store;
  auto const args   = std::span<char* const>(argv, static_cast<std::size_t>(argc));
  auto const photo  = std::string{args.size() > 1 ? args[1] : "p1"};
  auto const albums = std::string{args.size() > 2 ? args[2] : "42,7"};
  auto const steady = args.size() > 3 && std::string_view{args[3]} == "steady";

  auto registry = std::make_shared<centurion::engine::extension::registry>();
  if (auto registered = example::lua_activity::register_label(*registry); !registered) {
    std::cerr << "error: " << registered.error().message() << '\n';
    return 1;
  }
  auto seen = std::make_shared<example::lua_activity::counters>();
  auto host = rt::runtime::open({.database_     = {.path_ = ":memory:"},
                                 .extensions_   = registry,
                                 .capabilities_ = example::lua_activity::capabilities(seen, !steady)});
  if (!host) {
    std::cerr << "error: " << host.error().message() << '\n';
    return 1;
  }
  auto list = std::string{};
  for (auto const album : std::views::split(albums, ',')) {
    list += std::format("{}{}", list.empty() ? "" : ",", std::string_view{album});
  }
  auto run = example::support::run_script(*host, {.file_           = example::lua_activity::workflow_file(),
                                                  .input_json_     = std::format(R"({{"id":"{}","albums":[{}]}})", photo, list),
                                                  .engine_version_ = "lua-5.5-v7",
                                                  .grants_         = example::lua_activity::grants()});
  if (!run) {
    std::cerr << "error: " << run.error().message() << '\n';
    return 1;
  }
  if (auto calls = host->effects().calls(run->id_); calls) {
    std::cout << "effect log:\n";
    for (auto const& call : *calls) {
      std::cout << std::format("  #{} {} {}\n", call.position_, call.capability_, st::to_string(call.state_));
    }
  }
  if (run->result_json_) {
    std::cout << "result: " << *run->result_json_ << '\n';
    return 0;
  }
  std::cout << "error: " << run->error_json_.value_or("(none)") << '\n';
  return 1;
}
