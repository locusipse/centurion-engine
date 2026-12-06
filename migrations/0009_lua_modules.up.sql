-- Lua modules frozen with the definition (ADR-0029).
--
-- A module's source is stored once per SHA-256, however many definitions use it.
-- A definition's module map names each module it may `require` and the digest of
-- the source frozen for it. Both are immutable: a changed module is a new
-- definition version, never an edit of a map.
CREATE TABLE lua_module_sources (
  source_sha256 text primary key not null check (
    length(source_sha256) = 64
    and source_sha256 = lower(source_sha256)
    and source_sha256 not glob '*[^0-9a-f]*'
  ),
  source text not null check (length(source) > 0),
  created_at integer not null
);

CREATE TABLE workflow_definition_modules (
  definition_id text not null references workflow_definitions (id) on delete restrict,
  name text not null check (
    length(name) between 1 and 128
    and name not glob '*[^a-z0-9_.]*'
  ),
  source_sha256 text not null references lua_module_sources (source_sha256) on delete restrict,
  primary key (definition_id, name)
);

CREATE TRIGGER workflow_definition_modules_immutable
BEFORE UPDATE ON workflow_definition_modules
BEGIN
  SELECT RAISE(ABORT, 'a definition''s module map is immutable');
END;

CREATE TRIGGER lua_module_sources_immutable
BEFORE UPDATE ON lua_module_sources
BEGIN
  SELECT RAISE(ABORT, 'a stored module source is immutable');
END;
