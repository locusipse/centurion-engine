# Install and export rules.
#
# etcli exists to be consumed, so the installed package is part of the deliverable, not an afterthought.
# Installing a C++ module library means installing its module interface
# units as a FILE_SET, which the consuming project recompiles into its own
# BMIs. BMIs themselves are NOT portable across compiler versions or flags
# and are never installed.
#
# Two supported consumption paths, both of which must keep working:
#
#   1. CPM / add_subdirectory — the consumer builds etcli from source in
#      its own build tree.
#   2. `cmake --install` + `find_package(etcli)` — a real installed
#      package with a config file.
#
# Path 2 is the one that silently rots, because nothing in a normal build
# exercises it — so it has a standing gate: ctest's `consumer_check`
# (tests/CMakeLists.txt, scripts/test-consumer.cmake) installs into a
# throwaway prefix, configures tests/consumer/ against it via
# find_package(etcli), builds, and runs it on every test run.
#
# The package is relocatable on CMake 4.5: the module property file records
# each interface unit under ${_IMPORT_PREFIX}. CMake 4.4 recorded absolute
# source-tree paths instead (docs/toolchain-parity.md), and consumer_check
# fails if that comes back.
#
# BMIs are deliberately NOT installed: they are not portable across compiler
# versions or flags, so shipping them would only invite a consumer to pick up
# a stale or mismatched one.

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

get_property(_etcli_target GLOBAL PROPERTY ETCLI_LIBRARY_TARGET)

get_property(_etcli_run_target GLOBAL PROPERTY ETCLI_RUN_LIBRARY_TARGET)
get_property(_etcli_generate_target GLOBAL PROPERTY ETCLI_GENERATE_LIBRARY_TARGET)

# The three modules ship in one package and one export set, so `find_package(etcli)`
# gives `etcli::etcli`, `etcli::run` and `etcli::generate`.
install(TARGETS ${_etcli_target} ${_etcli_run_target} ${_etcli_generate_target}
  EXPORT etcliTargets
  ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
  FILE_SET CXX_MODULES DESTINATION "${CMAKE_INSTALL_LIBDIR}/etcli/modules")

install(EXPORT etcliTargets
  FILE etcliTargets.cmake
  NAMESPACE etcli::
  DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/etcli"
  CXX_MODULES_DIRECTORY "modules")

write_basic_package_version_file(
  "${CMAKE_CURRENT_BINARY_DIR}/etcliConfigVersion.cmake"
  VERSION "${PROJECT_VERSION}"
  COMPATIBILITY SameMajorVersion)

configure_package_config_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/cmake/etcliConfig.cmake.in"
  "${CMAKE_CURRENT_BINARY_DIR}/etcliConfig.cmake"
  INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/etcli")

install(FILES
  "${CMAKE_CURRENT_BINARY_DIR}/etcliConfig.cmake"
  "${CMAKE_CURRENT_BINARY_DIR}/etcliConfigVersion.cmake"
  DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/etcli")
