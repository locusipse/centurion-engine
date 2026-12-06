-- Reverts 0011_lua_activities: drops the pinned Lua activity sources and the
-- park deadlines. Stored module sources stay; 0009 owns them.
DROP TRIGGER activity_park_deadlines_not_deleted;
DROP TRIGGER activity_park_deadlines_immutable;
DROP INDEX activity_park_deadlines_by_time;
DROP TABLE activity_park_deadlines;
DROP TRIGGER activity_lua_modules_not_deleted;
DROP TRIGGER activity_lua_modules_immutable;
DROP TRIGGER activity_lua_sources_not_deleted;
DROP TRIGGER activity_lua_sources_immutable;
DROP TABLE activity_lua_modules;
DROP TABLE activity_lua_sources;
