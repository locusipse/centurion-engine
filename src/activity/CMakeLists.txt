# The activity supervisor: claims scheduled activities, runs their handlers
# under leases, and records results, failures and retries.
centurion_engine_add_module(activity
  LAYER domain
  DOMAIN activity
  INTERFACES activity.cppm
  SOURCES activity.cpp
  DEPS centurion_engine::async centurion_engine::error centurion_engine::store
  PRIVATE_DEPS centurion_engine::crypto
  TEST_DEPS SQLite::SQLite3)
