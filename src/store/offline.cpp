/// @file
/// @brief Reads the runs of a database file, without a runtime and without writing beside it.
module centurion.engine.store;

import std;

namespace centurion::engine::store {

auto runs_in_file(std::filesystem::path const& /*database*/, run_filter const& /*filter*/)
    -> std::expected<std::vector<file_run>, error> {
  return std::unexpected(error(error_code::invalid_state, "not built yet"));
}

} // namespace centurion::engine::store
