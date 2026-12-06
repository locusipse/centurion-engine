-- Reverses 0009_lua_modules. Definitions keep their entry source; their module maps
-- and the stored module sources are dropped, so a `lua-5.5-v10` run that requires a
-- module no longer replays.
DROP TRIGGER IF EXISTS lua_module_sources_immutable;
DROP TRIGGER IF EXISTS workflow_definition_modules_immutable;
DROP TABLE IF EXISTS workflow_definition_modules;
DROP TABLE IF EXISTS lua_module_sources;
