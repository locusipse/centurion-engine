/// @file
/// @brief Builds the engine's migrator from the embedded scripts.
module centurion.engine.store;

import std;

namespace centurion::engine::store {

auto engine_migrations() -> std::expected<migrator, error> {
  auto const files = embedded_migration_files();
  return migrator::from_files(files, "centurion-engine:migrations", std::string{migrations_table});
}

auto migrate(database& target) -> std::expected<std::size_t, error> {
  return engine_migrations().and_then([&target](migrator const& migrations) { return migrations.run(target); });
}

} // namespace centurion::engine::store
