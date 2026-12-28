# Embedding the engine in your program

How a C++ program uses the engine: a first look at a workflow and its host,
then how to build the engine into your own CMake project. What the engine
does is in the [README](../../README.md); the full, tested version of the code
below is the [hello-activity example](../../src/examples/hello-activity/README.md).

## A first look

```lua
-- A workflow: deterministic Lua, no I/O.
local input = json.decode(workflow.input())
local reply = json.decode(workflow.activity("greeting", "example.greet@1", json.encode({ name = input.name })))
workflow.complete(json.encode({ greeting = reply.text }))
```

```cpp
// Your program: serve the activity, open the runtime, run the workflow.
auto executor   = async::thread_executor{};
auto extensions = make_extensions(executor); // registers example.greet@1
auto host       = runtime::runtime::open({.database_ = {.path_ = "app.db"}, .extensions_ = *extensions});
host->recover();
runtime::install_bundles(host->bundles(), "bundles", [&] { return host->new_identifier(); }, runtime::utc_now());
auto run = runtime::start_bundle_run(*host, {.name_ = "greet", .input_json_ = R"({"name":"Ada"})", .principal_ = "local"});
host->run_until_settled(run->id_, std::chrono::seconds{30});
```

## Using it from your project

There are no packages or releases yet. Build the engine as a CMake
subproject, for example from a git submodule:

```cmake
cmake_minimum_required(VERSION 4.5)
project(my_app LANGUAGES C CXX)

add_subdirectory(extern/centurion-engine EXCLUDE_FROM_ALL SYSTEM)

add_executable(my_app main.cpp)
target_sources(my_app PRIVATE FILE_SET CXX_MODULES FILES activities.cppm)
target_compile_features(my_app PRIVATE cxx_std_26)
set_target_properties(my_app PROPERTIES CXX_MODULE_STD ON)
target_link_libraries(my_app PRIVATE centurion_engine::runtime centurion_engine::extension
                                     centurion_engine::activity centurion_engine::async)
```

Your build must use the same toolchain: clang 23+ with libc++ and
`import std`. The simplest way is the engine's own toolchain file:

```sh
cmake -S . -B build -G Ninja -DCMAKE_TOOLCHAIN_FILE=extern/centurion-engine/cmake/llvm-toolchain.cmake
```

Link the `centurion_engine::<module>` target for each module you import.
The examples aren't built in a subproject. Then:

1. Write your activities as `extension::activity_handler`s and register them
   in an `extension::registry` ([the example](../../src/examples/hello-activity/README.md)).
2. Open a `runtime::runtime` with the registry in `runtime_options::extensions_`.
3. Install your Lua bundles and start runs. Drive them with
   `run_until_settled` (run one, then stop), `start()` (keep scheduling until
   `stop()`), or `drain()` (step by hand, for tests).
4. For a command line, build your own binary from the engine's command
   families and etcli-cpp
   ([building another binary](../cli.md#building-another-binary)).

To limit how many activities run at once across all runs, name your
[pools](../cli.md#pools) in `runtime_options::pools_`, and have a call say
what it uses with `{ uses = { build = 1 } }`.

What a consumer may and may not do with the engine's tables is in
[schema](../schema.md).
