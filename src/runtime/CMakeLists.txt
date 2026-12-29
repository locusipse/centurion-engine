# The minimal runtime composition (extraction plan, section 3.4): one process
# that owns a database, recovers it and runs its supervisors; plus bundle
# loading and run starts, the host-side steps a CLI needs.
centurion_engine_add_module(runtime
  LAYER domain
  DOMAIN runtime
  INTERFACES runtime.cppm
  SOURCES runtime.cpp bundles.cpp manifest.cpp
  DEPS centurion_engine::async centurion_engine::error centurion_engine::extension centurion_engine::store centurion_engine::workflow
       centurion_engine::capability
       centurion_engine::activity centurion_engine::scheduler centurion_engine::notify
  PRIVATE_DEPS centurion_engine::crypto centurion_engine::json centurion_engine::log
               centurion_engine::lua centurion_engine::telemetry
  TEST_DEPS SQLite::SQLite3 centurion_engine::async centurion_engine::capability centurion_engine::crypto centurion_engine::json centurion_engine::log
            centurion_engine::telemetry)
