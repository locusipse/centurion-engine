# Command-line parsing over CLI11, which stays private to cli.cpp. No workflow
# concepts: binaries bring their own handlers and exit codes.
centurion_engine_add_module(cli
  LAYER lib
  INTERFACES cli.cppm
  SOURCES cli.cpp
  PRIVATE_DEPS CLI11::CLI11)
