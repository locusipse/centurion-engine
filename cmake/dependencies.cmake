# Central third-party package declarations. Vendored packages are pinned by
# archive URL and SHA256 and committed under vendor/.
#
# Each extraction phase adds only the packages its modules use (see
# docs/extraction-plan.md section 6). Updating a package: change VERSION, URL
# and URL_HASH together, `git rm` the old vendor/<name>/<hash>/ tree and its
# .hash file, reconfigure from a fresh build directory, run the tests, and
# commit the new tree with `git add -f`. See docs/dependencies.md.

include_guard(GLOBAL)

set(CPM_SOURCE_CACHE "${PROJECT_SOURCE_DIR}/vendor" CACHE PATH "Committed third-party source cache")
# Never substitute an ambient installation for a pinned package.
set(CPM_USE_LOCAL_PACKAGES OFF CACHE BOOL "" FORCE)
set(CPM_LOCAL_PACKAGES_ONLY OFF CACHE BOOL "" FORCE)

# CPM.cmake v0.43.2, from
# https://github.com/cpm-cmake/CPM.cmake/releases/download/v0.43.2/CPM.cmake
# SHA256 49a3bef91ceb65bb66d57255e12d1ffd22abc2f6408fa9fe4534c544a2f232aa
include("${CMAKE_CURRENT_LIST_DIR}/CPM.cmake")

if(BUILD_TESTING AND PROJECT_IS_TOP_LEVEL)
  CPMAddPackage(
    NAME Catch2
    VERSION 3.16.1
    URL "https://codeload.github.com/catchorg/Catch2/tar.gz/refs/tags/v3.16.1"
    URL_HASH "SHA256=d16bd1b8b2364918bd472cb216394acb93bde6784890df0d91bccfb3f28d777d"
    SYSTEM YES
    OPTIONS
      "CATCH_INSTALL_DOCS OFF"
      "CATCH_INSTALL_EXTRAS OFF"
      "CATCH_DEVELOPMENT_BUILD OFF")
  if(NOT TARGET Catch2::Catch2WithMain)
    message(FATAL_ERROR "BUILD_TESTING is ON but Catch2::Catch2WithMain was not provided by vendor/.")
  endif()
  list(APPEND CMAKE_MODULE_PATH "${Catch2_SOURCE_DIR}/extras")
  include(Catch)
endif()
