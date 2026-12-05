-- Reverses 0007. The column's check names only itself, so SQLite drops it cleanly. Settled usage is
-- kept; only the marker that it exceeded its reservation is lost.
ALTER TABLE activity_attempt_resource_reservations
DROP COLUMN overran;
