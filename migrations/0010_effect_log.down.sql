-- Reverts 0010_effect_log: capability calls are no longer recorded, and runs
-- lose their effect settings.
DROP TRIGGER capability_calls_not_deleted;
DROP TRIGGER capability_calls_settle_once;
DROP INDEX capability_calls_by_activity;
DROP INDEX capability_calls_by_run;
DROP TABLE capability_calls;
DROP TRIGGER run_effect_settings_not_deleted;
DROP TRIGGER run_effect_settings_fixed;
DROP TABLE run_effect_settings;
