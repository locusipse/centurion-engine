# `import std;` was behind an experimental gate up to CMake 4.4, with an
# activation value that changed every release. CMake 4.5 made it stable for
# all C++20+ code (Help/release/4.5.rst, "Languages"), so 4.5+ needs no gate.
# Older releases are rejected rather than guessed at. Include before project().

if(CMAKE_VERSION VERSION_LESS 4.5)
  message(FATAL_ERROR
    "CMake ${CMAKE_VERSION} is older than the supported 4.5, where `import std` needs an experimental gate. "
    "Upgrade CMake to 4.5 or newer.")
endif()
