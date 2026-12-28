/// @file
/// @brief Implements the `pool` command family.
module centurion.engine.commands.handlers.pool;

import std;
import centurion.engine.commands.context;
import centurion.engine.commands.handlers.shared;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;

namespace centurion::engine::commands::handlers {

namespace {

auto entry_json(json::writer& out, store::pool_entry const& entry) -> void {
  out.begin_object();
  for (auto const& [name, value] :
       {std::pair{"run_id", &entry.run_id_}, std::pair{"activity_id", &entry.activity_id_}, std::pair{"label", &entry.label_}}) {
    if (*value) {
      out.key(name).value(**value);
    }
  }
  out.key("slots").value(std::uint64_t{entry.slots_}).key("since").value(timestamp_text(entry.since_));
  out.key("waited_ms").value(static_cast<std::uint64_t>(entry.waited_.count()));
  out.key("waits_for_slot").value(entry.waits_for_slot_).end_object();
}

auto entry_line(store::pool_entry const& entry, bool held) -> std::string {
  auto const who = entry.activity_id_ ? std::format("activity {} of run {}", *entry.activity_id_, entry.run_id_.value_or("?"))
                                      : std::format("outside \"{}\"", entry.label_.value_or(""));
  return std::format("  {}  {}  {}  since {}{}", held ? "holds" : "waits", entry.slots_, who, timestamp_text(entry.since_),
                     held || entry.waits_for_slot_ ? "" : "  (not ready for other reasons)");
}

} // namespace

auto pool_list(context& invocation) -> exit_code {
  auto host = open_runtime(invocation);
  if (!host) {
    return fail(invocation, host.error());
  }
  auto pools = host->pools().list(runtime::utc_now());
  if (!pools) {
    return fail(invocation, pools.error().message());
  }
  if (invocation.json_) {
    json::writer out;
    out.begin_object().key("pools").begin_array();
    for (auto const& pool : *pools) {
      out.begin_object().key("name").value(pool.name_);
      out.key("capacity").value(std::uint64_t{pool.capacity_}).key("held").value(std::uint64_t{pool.held_});
      out.key("holders").begin_array();
      for (auto const& entry : pool.holders_) {
        entry_json(out, entry);
      }
      out.end_array().key("waiters").begin_array();
      for (auto const& entry : pool.waiters_) {
        entry_json(out, entry);
      }
      out.end_array().end_object();
    }
    out.end_array().end_object();
    invocation.out_ << out.finish().value_or(R"({"pools":[]})") << '\n';
    return exit_code::ok;
  }
  for (auto const& pool : *pools) {
    invocation.out_ << std::format("{}  {} of {} held\n", pool.name_, pool.held_, pool.capacity_);
    for (auto const& entry : pool.holders_) {
      invocation.out_ << entry_line(entry, true) << '\n';
    }
    for (auto const& entry : pool.waiters_) {
      invocation.out_ << entry_line(entry, false) << '\n';
    }
  }
  return exit_code::ok;
}

} // namespace centurion::engine::commands::handlers
