# The swift-caller example (README.md): H5 in docs/use-cases.md, a Swift caller and a Swift activity worker over the
# daemon's socket. It is a SwiftPM package, not a CMake target: its test builds it with the Swift toolchain, and is
# registered only where one is installed. `make test` runs it (label `swift`).
find_program(CENTURION_ENGINE_SWIFT swift)
if(NOT CENTURION_ENGINE_SWIFT OR NOT APPLE)
  message(STATUS "swift-caller: no Swift toolchain, so its test isn't registered")
  return()
endif()
add_test(NAME example_swift_caller
         COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/test.sh" "$<TARGET_FILE:centurion_workflow>" "${CMAKE_CURRENT_BINARY_DIR}/swift")
set_tests_properties(example_swift_caller PROPERTIES LABELS swift TIMEOUT 900)
