// Drives the centurion-workflow command tree end to end through the application's run, against a
// temporary database: install a bundle, run it, replay it (and an edited source), control a
// waiting run, export a run, and the exit codes scripts branch on.
#include <catch2/catch_test_macros.hpp>
#include <poll.h>
#include <sqlite3.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

import centurion.engine.client;
import centurion.engine.cmd.centurion_workflow.application;
import centurion.engine.commands;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.engine.transport;
import centurion.engine.version;
import centurion.engine.wire;
import etcli;
import std;

#include "../../runtime/manifest_testing.hpp"

namespace {

namespace cw     = centurion::engine::cmd::centurion_workflow;
namespace cmdlib = centurion::engine::commands;

class workspace {
  std::filesystem::path _path;

public:
  workspace()
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-cli-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }
  ~workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }
  workspace(workspace const&)                    = delete;
  auto operator=(workspace const&) -> workspace& = delete;

  [[nodiscard]] auto path(std::string_view relative = {}) const -> std::string {
    return (_path / relative).string();
  }
  auto write(std::string_view relative, std::string_view text) const -> void {
    std::filesystem::create_directories((_path / relative).parent_path());
    std::ofstream(_path / relative, std::ios::binary) << text;
  }
};

struct outcome {
  int         code_{};
  std::string out_;
  std::string err_;
};

auto invoke(workspace const& space, std::vector<std::string> words) -> outcome {
  std::vector<std::string> argv{"centurion-workflow", "--database", space.path("engine.db")};
  argv.insert(argv.end(), words.begin(), words.end());
  std::vector<char const*> pointers;
  for (auto const& word : argv) {
    pointers.push_back(word.c_str());
  }
  std::ostringstream out;
  std::ostringstream err;
  auto const         code = cw::run(pointers, centurion::engine::runtime::runtime_options{}, out, err);
  return outcome{.code_ = code, .out_ = out.str(), .err_ = err.str()};
}

auto first_run_id(workspace const& space) -> std::string {
  auto listed = invoke(space, {"run", "list", "--all"});
  REQUIRE(listed.code_ == 0);
  return listed.out_.substr(0, listed.out_.find(' '));
}

// Makes the run move once, inside the next control request's own transaction: after the request is admitted to the
// ledger and before the run's sequence is checked, one event is appended to the run (the schema's trigger advances its
// sequence). The control then sees a run that moved since the caller read it, as it would under a running scheduler.
auto move_run_once_under_next_control(workspace const& space, std::string_view run_id) -> void {
  sqlite3* raw = nullptr;
  REQUIRE(sqlite3_open(space.path("engine.db").c_str(), &raw) == SQLITE_OK);
  auto const sql     = std::format(R"sql(
CREATE TABLE test_move_armed (armed INTEGER NOT NULL);
INSERT INTO test_move_armed VALUES (1);
CREATE TRIGGER test_move_run_once AFTER INSERT ON engine_requests
WHEN (SELECT armed FROM test_move_armed) = 1
BEGIN
  UPDATE test_move_armed SET armed = 0;
  INSERT INTO workflow_events (id, run_id, sequence, event_type, correlation_id, payload_json, created_at)
  VALUES ('019d0000-0000-7000-8000-0000000000ff', '{0}',
          (SELECT last_event_sequence + 1 FROM workflow_runs WHERE id = '{0}'), 'test.moved', '{0}', '{{}}', 0);
END;
)sql",
                                   run_id);
  char*      message = nullptr;
  auto       status  = sqlite3_exec(raw, sql.c_str(), nullptr, nullptr, &message);
  INFO((message != nullptr ? message : ""));
  sqlite3_free(message);
  sqlite3_close(raw);
  REQUIRE(status == SQLITE_OK);
}

auto const manifest = centurion::engine::testing::manifest_text(
    {.name_ = "greet", .engine_version_ = "lua-5.5-v2", .required_ = R"({"who":"string"})", .additional_ = false});

} // namespace

TEST_CASE("the command set installs, runs, replays and exports a bundle", "[cli][e2e]") {
  workspace space;
  space.write("bundles/greet/bundle.json", manifest);
  space.write("bundles/greet/main.lua", "return workflow.complete(workflow.input())\n");

  CHECK(invoke(space, {"db", "migrate"}).out_.starts_with("applied 16 migration(s)"));
  CHECK(invoke(space, {"db", "status"}).out_.find("applied") != std::string::npos);
  auto installed = invoke(space, {"bundle", "install", space.path("bundles")});
  REQUIRE(installed.code_ == 0);
  CHECK(installed.out_.starts_with("installed greet@1"));
  CHECK(invoke(space, {"bundle", "install", space.path("bundles")}).out_.starts_with("unchanged greet@1"));
  CHECK(invoke(space, {"bundle", "list"}).out_.find("greet@1  (published)") != std::string::npos);
  auto const content = std::format(R"("content_sha256":"{}")",
                                   centurion::engine::runtime::read_bundle(space.path("bundles/greet")).value().content_sha256_);
  CHECK(invoke(space, {"bundle", "list", "--json"}).out_.find(content) != std::string::npos);
  CHECK(invoke(space, {"bundle", "install", space.path("bundles"), "--json"}).out_.find(content) != std::string::npos);

  auto refused = invoke(space, {"run", "start", "greet", "--input", "{}"});
  CHECK(refused.code_ == static_cast<int>(cmdlib::exit_code::failure));
  CHECK(refused.err_ == "error: invalid_argument: input is missing required field who\n");

  auto ran = invoke(space, {"run", "start", "greet", "--input", R"({"who":"x"})", "--wait", "--timeout", "20"});
  REQUIRE(ran.code_ == 0);
  CHECK(ran.out_.find("completed") != std::string::npos);
  auto const run_id = first_run_id(space);

  auto history = invoke(space, {"run", "history", run_id});
  CHECK(history.out_.find("workflow.completed") != std::string::npos);

  auto replayed = invoke(space, {"--json", "run", "replay", run_id});
  CHECK(replayed.code_ == 0);
  CHECK(replayed.out_.find(R"("verdict":"consistent")") != std::string::npos);

  space.write("edited.lua", "return workflow.complete('{\"who\":\"y\"}')\n");
  auto diverged = invoke(space, {"run", "replay", run_id, "--source", space.path("edited.lua")});
  CHECK(diverged.code_ == static_cast<int>(cmdlib::exit_code::diverged));
  CHECK(diverged.out_.starts_with("nondeterministic: "));

  auto exported = invoke(space, {"run", "export", run_id});
  REQUIRE(exported.code_ == 0);
  CHECK(exported.out_.starts_with(R"({"record":"run")"));
  CHECK(exported.out_.find(R"({"record":"definition")") != std::string::npos);
  CHECK(std::ranges::count(exported.out_, '\n') == 6);

  CHECK(invoke(space, {"bundle", "retire", "greet@1"}).out_ == "retired greet@1\n");
  CHECK(invoke(space, {"run", "start", "greet", "--input", R"({"who":"x"})"}).err_.starts_with("error: not_found"));
}

TEST_CASE("a script waiting on an answer exits as waiting and can be cancelled", "[cli][e2e]") {
  workspace space;
  space.write(
      "ask.lua",
      R"lua(return workflow.complete(workflow.interact("approve", [[{"version":1,"prompt":"Go?","type":"approval"}]])))lua");
  CHECK(invoke(space, {"script", "check", space.path("ask.lua")}).out_.starts_with("first evaluation: request_interaction"));
  auto waiting = invoke(space, {"script", "run", space.path("ask.lua"), "--wait", "--timeout", "20"});
  CHECK(waiting.code_ == static_cast<int>(cmdlib::exit_code::run_waiting));
  CHECK(waiting.out_.find("waiting_user") != std::string::npos);

  auto const run_id    = first_run_id(space);
  auto       cancelled = invoke(space, {"run", "cancel", run_id});
  CHECK(cancelled.code_ == 0);
  CHECK(invoke(space, {"run", "show", run_id}).out_.find("cancel") != std::string::npos);
}

TEST_CASE("a run waiting on an activity this binary does not serve exits blocked at once", "[cli][e2e][served]") {
  // The binary registers no activities, so it leaves the activity pending and --wait returns
  // blocked, naming the type, instead of claiming and failing it or waiting out the timeout.
  workspace space;
  space.write("act.lua", R"lua(local result = workflow.activity("a", "unserved.type", [[{"v":1}]])
return workflow.complete(result))lua");
  auto const began   = std::chrono::steady_clock::now();
  auto       blocked = invoke(space, {"script", "run", space.path("act.lua"), "--wait", "--timeout", "60"});
  CHECK(std::chrono::steady_clock::now() - began < std::chrono::seconds{30});
  INFO(blocked.out_ << blocked.err_);
  CHECK(blocked.code_ == static_cast<int>(cmdlib::exit_code::run_waiting));
  CHECK(blocked.out_.find("waiting_activity") != std::string::npos);
  CHECK(blocked.err_.find("blocked: it waits on activity type unserved.type (pure)") != std::string::npos);

  auto shown = invoke(space, {"run", "show", first_run_id(space)});
  CHECK(shown.out_.find("pending: unserved.type (pure) x1, not served by this process") != std::string::npos);
}

TEST_CASE("usage errors exit with the usage code", "[cli]") {
  workspace space;
  CHECK(invoke(space, {}).code_ == static_cast<int>(cmdlib::exit_code::usage));
  CHECK(invoke(space, {"run"}).code_ == static_cast<int>(cmdlib::exit_code::usage));
  CHECK(invoke(space, {"run", "show"}).code_ == static_cast<int>(cmdlib::exit_code::usage));
  CHECK(invoke(space, {"bundle", "publish", "greet"}).code_ == static_cast<int>(cmdlib::exit_code::usage));
  CHECK(invoke(space, {"--help"}).code_ == 0);
}

TEST_CASE("run control retries a run that moved since it was read", "[cli][e2e][control]") {
  // The control carries the sequence the CLI read; a run that moved in between is refused as a conflict. Without a
  // `--key`, the CLI owns the request's identity, so it reads the run again and retries under a new key.
  workspace space;
  space.write(
      "ask.lua",
      R"lua(return workflow.complete(workflow.interact("approve", [[{"version":1,"prompt":"Go?","type":"approval"}]])))lua");
  REQUIRE(invoke(space, {"script", "run", space.path("ask.lua"), "--wait", "--timeout", "20"}).code_ ==
          static_cast<int>(cmdlib::exit_code::run_waiting));
  auto const run_id = first_run_id(space);

  move_run_once_under_next_control(space, run_id);
  auto cancelled = invoke(space, {"run", "cancel", run_id});
  INFO(cancelled.err_);
  CHECK(cancelled.code_ == 0);
  CHECK(invoke(space, {"run", "show", run_id}).out_.find("cancel") != std::string::npos);
}

TEST_CASE("run control with a caller's key doesn't retry a conflict", "[cli][e2e][control]") {
  // Under a caller's `--key`, the ledger has recorded the conflict as that key's outcome: a retry under the same key
  // would replay it, and a new key isn't the caller's request. The CLI reports the conflict and the caller retries.
  workspace space;
  space.write(
      "ask.lua",
      R"lua(return workflow.complete(workflow.interact("approve", [[{"version":1,"prompt":"Go?","type":"approval"}]])))lua");
  REQUIRE(invoke(space, {"script", "run", space.path("ask.lua"), "--wait", "--timeout", "20"}).code_ ==
          static_cast<int>(cmdlib::exit_code::run_waiting));
  auto const run_id = first_run_id(space);

  move_run_once_under_next_control(space, run_id);
  auto refused = invoke(space, {"run", "cancel", run_id, "--key", "019d0000-0000-7000-8000-0000000000aa"});
  CHECK(refused.code_ != 0);
  CHECK(refused.err_.find("sequence changed") != std::string::npos);
}

TEST_CASE("run signal delivers to a run waiting on a receive, and refuses bad names", "[cli][e2e][signal]") {
  workspace space;
  space.write("wait.lua", R"lua(return workflow.complete(workflow.receive("go", "proceed")))lua");
  CHECK(invoke(space, {"script", "check", space.path("wait.lua"), "--engine-version", "lua-5.5-v9"})
            .out_.starts_with("first evaluation: receive_signal"));
  auto waiting =
      invoke(space, {"script", "run", space.path("wait.lua"), "--engine-version", "lua-5.5-v9", "--wait", "--timeout", "20"});
  CHECK(waiting.code_ == static_cast<int>(cmdlib::exit_code::run_waiting));
  CHECK(waiting.out_.find("waiting_signal") != std::string::npos);
  CHECK(waiting.err_.find("it waits for a signal") != std::string::npos);

  auto const run_id = first_run_id(space);
  auto       bad    = invoke(space, {"run", "signal", run_id, "no spaces"});
  CHECK(bad.code_ == static_cast<int>(cmdlib::exit_code::usage));
  auto sent = invoke(space, {"run", "signal", run_id, "proceed", "--payload", R"({"ok":true})", "--key", "s-1"});
  INFO(sent.err_);
  CHECK(sent.code_ == 0);
  CHECK(sent.out_.find("ordinal 1  delivered") != std::string::npos);
  CHECK(invoke(space, {"run", "signal", run_id, "proceed", "--payload", R"({"ok":true})", "--key", "s-1"})
            .out_.find("(replayed)") != std::string::npos);
  CHECK(invoke(space, {"run", "show", run_id}).out_.find("runnable") != std::string::npos);
  CHECK(invoke(space, {"run", "history", run_id}).out_.find("signal.received") != std::string::npos);
}

TEST_CASE("interaction list and answer release a run waiting on an approval (S9)", "[cli][e2e][interaction]") {
  workspace space;
  space.write(
      "ask.lua",
      R"lua(return workflow.complete(workflow.interact("approve", [[{"version":1,"prompt":"Ship it?","type":"approval"}]])))lua");
  auto waiting = invoke(space, {"script", "run", space.path("ask.lua"), "--wait", "--timeout", "20"});
  REQUIRE(waiting.code_ == static_cast<int>(cmdlib::exit_code::run_waiting));
  auto const run_id = first_run_id(space);

  auto listed = invoke(space, {"interaction", "list"});
  REQUIRE(listed.code_ == 0);
  CHECK(listed.out_.find("approval") != std::string::npos);
  CHECK(listed.out_.find("Ship it?") != std::string::npos);
  CHECK(listed.out_.find("answers: approve | reject") != std::string::npos);
  auto const interaction_id = listed.out_.substr(0, listed.out_.find(' '));

  // An answer the interaction doesn't take is a usage error, and leaves it pending.
  CHECK(invoke(space, {"interaction", "answer", interaction_id, "maybe"}).code_ == static_cast<int>(cmdlib::exit_code::usage));
  auto answered = invoke(space, {"interaction", "answer", interaction_id, "approve", "--key", "a-1"});
  INFO(answered.err_);
  REQUIRE(answered.code_ == 0);
  CHECK(answered.out_.find(std::format("answered  run {} is runnable", run_id)) != std::string::npos);
  CHECK(invoke(space, {"interaction", "answer", interaction_id, "approve", "--key", "a-1"}).out_.find("replayed") !=
        std::string::npos);
  CHECK(invoke(space, {"run", "show", run_id}).out_.find("runnable") != std::string::npos);

  CHECK(invoke(space, {"interaction", "list"}).out_.empty());
  auto history = invoke(space, {"interaction", "list", "--status", "answered", "--json"});
  CHECK(history.out_.find(R"("response":"approve")") != std::string::npos);
  CHECK(invoke(space, {"interaction", "list", "--status", "done"}).code_ == static_cast<int>(cmdlib::exit_code::usage));
}

TEST_CASE("run list shows only the runs the principal owns", "[cli][e2e][principal]") {
  workspace space;
  space.write("done.lua", "return workflow.complete(workflow.input())\n");
  space.write(
      "ask.lua",
      R"lua(return workflow.complete(workflow.interact("approve", [[{"version":1,"prompt":"Go?","type":"approval"}]])))lua");
  auto const waiting = static_cast<int>(cmdlib::exit_code::run_waiting);
  REQUIRE(invoke(space, {"--principal", "alice", "script", "run", space.path("done.lua"), "--wait", "--timeout", "20"}).code_ ==
          0);
  REQUIRE(invoke(space, {"--principal", "alice", "script", "run", space.path("ask.lua"), "--wait", "--timeout", "20"}).code_ ==
          waiting);
  REQUIRE(invoke(space, {"--principal", "bob", "script", "run", space.path("ask.lua"), "--wait", "--timeout", "20"}).code_ ==
          waiting);

  // Counts the runs a `run list --json` prints: one `definition_id` per run.
  auto const runs = [&](std::string const& principal, bool all) {
    auto words = std::vector<std::string>{"--principal", principal, "run", "list", "--json"};
    if (all) {
      words.emplace_back("--all");
    }
    auto const listed = invoke(space, words);
    REQUIRE(listed.code_ == 0);
    auto count = 0;
    for (auto at = listed.out_.find("\"definition_id\""); at != std::string::npos;
         at      = listed.out_.find("\"definition_id\"", at + 1)) {
      ++count;
    }
    return count;
  };
  CHECK(runs("alice", true) == 2);
  CHECK(runs("alice", false) == 1);
  CHECK(runs("bob", true) == 1);
  CHECK(runs("carol", true) == 0);
}

TEST_CASE("serve refuses a database another daemon holds", "[cli][serve]") {
  workspace space;
  auto      held = centurion::engine::transport::daemon_lock::acquire(space.path("engine.db"));
  REQUIRE(held.has_value());
  auto const refused = invoke(space, {"serve"});
  CHECK(refused.code_ == static_cast<int>(cmdlib::exit_code::failure));
  CHECK(refused.err_ == std::format("error: conflict: database is served by pid {}\n", ::getpid()));
}

TEST_CASE("serve --idle-exit retires an idle daemon, removing its socket and releasing its lock", "[cli][serve][idle]") {
  workspace  space;
  auto const begun   = std::chrono::steady_clock::now();
  auto const retired = invoke(space, {"serve", "--idle-exit", "300ms"});
  CHECK(retired.code_ == static_cast<int>(cmdlib::exit_code::ok));
  CHECK(std::chrono::steady_clock::now() - begun >= std::chrono::milliseconds{300});
  CHECK(retired.err_.find("retiring after 300ms idle, or when interrupted") != std::string::npos);
  CHECK(retired.err_.ends_with("retiring: idle\n"));
  CHECK_FALSE(std::filesystem::exists(space.path("engine.db.sock")));
  CHECK_FALSE(centurion::engine::transport::served_by(space.path("engine.db")).has_value());

  // A value of the wrong kind is a parse error from the tree: no handler runs, and the code is the usage code.
  for (auto const* bad : {"soon", "-1s", "1.5s", "10d", ""}) {
    auto const refused = invoke(space, {"serve", "--idle-exit", bad});
    INFO(bad);
    CHECK(refused.code_ == static_cast<int>(cmdlib::exit_code::usage));
    CHECK(refused.err_.starts_with("error: invalid value for '--idle-exit'"));
  }
}

TEST_CASE("serve stops when a client sends daemon.stop, releasing its lock", "[cli][serve][idle]") {
  workspace  space;
  auto       served = std::async(std::launch::async, [&space] { return invoke(space, {"serve"}); });
  auto const socket = centurion::engine::transport::socket_path(space.path("engine.db"));
  auto       caller = std::optional<centurion::engine::client::connection>{};
  auto const until  = std::chrono::steady_clock::now() + std::chrono::seconds{10};
  while (!caller && std::chrono::steady_clock::now() < until) {
    if (auto opened = centurion::engine::client::connection::open(socket)) {
      caller.emplace(std::move(*opened));
    } else {
      std::this_thread::sleep_for(std::chrono::milliseconds{20});
    }
  }
  REQUIRE(caller.has_value());
  CHECK(caller->welcome().server_.starts_with("centurion-engine "));
  auto const stopped = caller->call("daemon.stop");
  REQUIRE(stopped.has_value());
  CHECK(*stopped == R"({"retiring":true})");
  REQUIRE(served.wait_for(std::chrono::seconds{20}) == std::future_status::ready);
  auto const exited = served.get();
  CHECK(exited.code_ == static_cast<int>(cmdlib::exit_code::ok));
  CHECK(exited.err_.ends_with("stopping: daemon.stop\n"));
  CHECK_FALSE(std::filesystem::exists(socket));
  CHECK_FALSE(centurion::engine::transport::served_by(space.path("engine.db")).has_value());
}

TEST_CASE("while a daemon serves the database, starts go through it, and --local is refused", "[cli][client]") {
  namespace rt        = centurion::engine::runtime;
  namespace transport = centurion::engine::transport;
  workspace space;
  space.write("echo.lua", "return workflow.complete(workflow.input())");
  space.write("act.lua", R"lua(return workflow.complete(workflow.activity("a", "unserved.type", [[{"v":1}]])))lua");
  auto lock = transport::daemon_lock::acquire(space.path("engine.db"));
  REQUIRE(lock.has_value());
  auto host = rt::runtime::open(rt::runtime_options{.database_ = {.path_ = space.path("engine.db")}});
  REQUIRE(host.has_value());
  REQUIRE(host->recover().has_value());
  REQUIRE(host->start().has_value());
  auto server = transport::server::start(*host, *lock, {});
  REQUIRE(server.has_value());

  auto const script = [&](std::vector<std::string> extra) {
    auto words = std::vector<std::string>{"--principal",      "alice",      "script",  "run",       space.path("echo.lua"),
                                          "--engine-version", "lua-5.5-v9", "--input", R"({"n":1})"};
    words.insert(words.end(), extra.begin(), extra.end());
    return invoke(space, std::move(words));
  };
  auto waited = script({"--wait", "--timeout", "20"});
  INFO(waited.err_);
  CHECK(waited.code_ == 0);
  CHECK(waited.out_.find("completed") != std::string::npos);
  CHECK(waited.out_.find(R"(result: {"n":1})") != std::string::npos);

  // The daemon's principal is the CLI's: reading the file as alice lists the run.
  auto const listed = invoke(space, {"--principal", "alice", "run", "list", "--all"});
  CHECK(listed.out_.find(waited.out_.substr(0, waited.out_.find(' '))) != std::string::npos);

  auto started = script({});
  CHECK(started.code_ == 0);

  auto local = script({"--local"});
  CHECK(local.code_ == static_cast<int>(cmdlib::exit_code::failure));
  CHECK(local.err_.find("--local is refused while a daemon serves it") != std::string::npos);

  auto unnamed = invoke(space, {"--principal", "Alice Smith", "script", "run", space.path("echo.lua")});
  CHECK(unnamed.code_ == static_cast<int>(cmdlib::exit_code::usage));

  // On the default engine version an activity nothing serves stays pending, and --wait says so at once.
  auto const began = std::chrono::steady_clock::now();
  auto blocked     = invoke(space, {"--principal", "alice", "script", "run", space.path("act.lua"), "--wait", "--timeout", "60"});
  INFO(blocked.out_ << blocked.err_);
  CHECK(std::chrono::steady_clock::now() - began < std::chrono::seconds{30});
  CHECK(blocked.code_ == static_cast<int>(cmdlib::exit_code::run_waiting));
  CHECK(blocked.err_.find("blocked: it waits on activity type unserved.type (pure), which the daemon doesn't serve") !=
        std::string::npos);

  server->stop();
  REQUIRE(host->stop().has_value());
}

TEST_CASE("script run --modules freezes a modules directory, and definition modules lists it", "[cli][e2e][modules]") {
  workspace space;
  space.write("sum/main.lua", R"lua(workflow.complete(json.encode({ total = require("lib.batch").total(2, 3) })))lua");
  space.write("sum/lib/batch.lua", "return { total = function(a, b) return a + b end }");

  auto checked = invoke(
      space, {"script", "check", space.path("sum/main.lua"), "--engine-version", "lua-5.5-v10", "--modules", space.path("sum")});
  INFO(checked.out_ << checked.err_);
  CHECK(checked.code_ == 0);
  CHECK(checked.out_.find(R"(result: {"total":5})") != std::string::npos);

  auto ran = invoke(space, {"script", "run", space.path("sum/main.lua"), "--engine-version", "lua-5.5-v10", "--modules",
                            space.path("sum"), "--wait", "--timeout", "20"});
  INFO(ran.out_ << ran.err_);
  REQUIRE(ran.code_ == 0);
  CHECK(ran.out_.find(R"(result: {"total":5})") != std::string::npos);

  auto const shown = invoke(space, {"--json", "run", "show", first_run_id(space)});
  auto const key   = std::string{R"("definition_id":")"};
  auto const at    = shown.out_.find(key);
  REQUIRE(at != std::string::npos);
  auto const definition = shown.out_.substr(at + key.size(), 36);

  auto listed = invoke(space, {"definition", "modules", definition});
  CHECK(listed.code_ == 0);
  CHECK(listed.out_.ends_with("  lib.batch\n"));
  auto source = invoke(space, {"definition", "modules", definition, "--source", "lib.batch"});
  CHECK(source.out_ == "return { total = function(a, b) return a + b end }");
  auto missing = invoke(space, {"definition", "modules", definition, "--source", "nope"});
  CHECK(missing.code_ == static_cast<int>(cmdlib::exit_code::failure));

  auto older = invoke(
      space, {"script", "run", space.path("sum/main.lua"), "--engine-version", "lua-5.5-v9", "--modules", space.path("sum")});
  CHECK(older.code_ == static_cast<int>(cmdlib::exit_code::usage));
  CHECK(older.err_.find("modules need lua-5.5-v10 or later") != std::string::npos);
}

TEST_CASE("script run --modules goes through a daemon with its modules", "[cli][client][modules]") {
  namespace rt        = centurion::engine::runtime;
  namespace transport = centurion::engine::transport;
  workspace space;
  space.write("sum/main.lua", R"lua(workflow.complete(json.encode({ total = require("lib.batch").total(2, 3) })))lua");
  space.write("sum/lib/batch.lua", "return { total = function(a, b) return a + b end }");
  auto lock = transport::daemon_lock::acquire(space.path("engine.db"));
  REQUIRE(lock.has_value());
  auto host = rt::runtime::open(rt::runtime_options{.database_ = {.path_ = space.path("engine.db")}});
  REQUIRE(host.has_value());
  REQUIRE(host->recover().has_value());
  REQUIRE(host->start().has_value());
  auto server = transport::server::start(*host, *lock, {});
  REQUIRE(server.has_value());

  auto ran = invoke(space, {"script", "run", space.path("sum/main.lua"), "--engine-version", "lua-5.5-v10", "--modules",
                            space.path("sum"), "--wait", "--timeout", "20"});
  INFO(ran.out_ << ran.err_);
  CHECK(ran.code_ == 0);
  CHECK(ran.out_.find(R"(result: {"total":5})") != std::string::npos);

  server->stop();
  REQUIRE(host->stop().has_value());
}

TEST_CASE("script run --grants starts a run holding them, locally and through a daemon", "[cli][e2e][grant]") {
  namespace rt        = centurion::engine::runtime;
  namespace transport = centurion::engine::transport;
  workspace space;
  space.write("done.lua", "workflow.complete('{}')");
  auto const grants = std::string{R"([{"capability":"kv.lookup","limits":{"keys":["a"]}},{"capability":"clock"}])"};

  auto ran = invoke(space, {"script", "run", space.path("done.lua"), "--grants", grants, "--wait", "--timeout", "20"});
  INFO(ran.out_ << ran.err_);
  REQUIRE(ran.code_ == 0);
  auto shown = invoke(space, {"run", "show", first_run_id(space)});
  CHECK(shown.out_.find("  grant: clock\n  grant: kv.lookup {\"keys\":[\"a\"]}\n") != std::string::npos);

  auto bad = invoke(space, {"script", "run", space.path("done.lua"), "--grants", R"([{"capability":"Bad"}])"});
  CHECK(bad.code_ == static_cast<int>(cmdlib::exit_code::usage));
  CHECK(bad.err_.starts_with("error: --grants: "));

  auto lock = transport::daemon_lock::acquire(space.path("engine.db"));
  REQUIRE(lock.has_value());
  auto host = rt::runtime::open(rt::runtime_options{.database_ = {.path_ = space.path("engine.db")}});
  REQUIRE(host.has_value());
  REQUIRE(host->recover().has_value());
  REQUIRE(host->start().has_value());
  auto server = transport::server::start(*host, *lock, {});
  REQUIRE(server.has_value());
  auto through = invoke(
      space, {"script", "run", space.path("done.lua"), "--grants", R"([{"capability":"clock"}])", "--wait", "--timeout", "20"});
  INFO(through.out_ << through.err_);
  CHECK(through.code_ == 0);
  auto const run_id = through.out_.substr(0, through.out_.find(' '));
  server->stop();
  REQUIRE(host->stop().has_value());
  CHECK(host->workflows().grants(run_id).value() ==
        std::vector<centurion::engine::store::capability_grant>{{.capability_ = "clock", .limits_json_ = "{}"}});
}

TEST_CASE("run effects lists a run's capability calls, and --effects sets what it records", "[cli][e2e][effects]") {
  workspace space;
  space.write("done.lua", "workflow.complete('{}')");
  auto ran = invoke(space, {"script", "run", space.path("done.lua"), "--effects",
                            R"({"capture":"metadata","retention_ms":60000})", "--wait", "--timeout", "20"});
  INFO(ran.out_ << ran.err_);
  REQUIRE(ran.code_ == 0);
  auto const run_id = first_run_id(space);

  auto listed = invoke(space, {"run", "effects", run_id});
  CHECK(listed.code_ == 0);
  CHECK(listed.out_.empty());
  auto as_json = invoke(space, {"--json", "run", "effects", run_id, "--activity", run_id});
  CHECK(as_json.out_ == "[]\n");
  auto pruned = invoke(space, {"run", "prune-effects"});
  CHECK(pruned.code_ == 0);
  CHECK(pruned.out_ == "pruned the payloads of 0 call(s)\n");

  auto bad = invoke(space, {"script", "run", space.path("done.lua"), "--effects", R"({"capture":"some"})"});
  CHECK(bad.code_ == static_cast<int>(cmdlib::exit_code::usage));
  CHECK(bad.err_.starts_with("error: --effects: "));
}

TEST_CASE("the daemon mode and wait options refuse what they don't take", "[cli][daemon-mode]") {
  workspace space;
  auto      mode = invoke(space, {"--daemon", "sometimes", "run", "list"});
  CHECK(mode.code_ == static_cast<int>(cmdlib::exit_code::usage));
  CHECK(mode.err_ == "error: unrecognized choice value 'sometimes'\n");
  auto wait = invoke(space, {"--daemon-wait", "soon", "run", "list"});
  CHECK(wait.code_ == static_cast<int>(cmdlib::exit_code::usage));
  CHECK(wait.err_ == "error: invalid value for '--daemon-wait'\n");
  CHECK(invoke(space, {"--daemon", "never", "--daemon-wait", "500ms", "run", "list"}).code_ == 0);
}

namespace {

// A daemon served from this process over the workspace's database, with @p options.
struct test_daemon {
  centurion::engine::transport::daemon_lock           lock_;
  centurion::engine::runtime::runtime                 host_;
  std::optional<centurion::engine::transport::server> server_{};

  test_daemon(centurion::engine::transport::daemon_lock lock, centurion::engine::runtime::runtime host)
      : lock_(std::move(lock)), host_(std::move(host)) {
  }

  static auto start(workspace const& space, centurion::engine::transport::serve_options options) -> std::unique_ptr<test_daemon> {
    namespace rt = centurion::engine::runtime;
    auto lock    = centurion::engine::transport::daemon_lock::acquire(space.path("engine.db"));
    REQUIRE(lock.has_value());
    auto host = rt::runtime::open(rt::runtime_options{.database_ = {.path_ = space.path("engine.db")}});
    REQUIRE(host.has_value());
    REQUIRE(host->recover().has_value());
    REQUIRE(host->start().has_value());
    auto daemon    = std::make_unique<test_daemon>(std::move(*lock), std::move(*host));
    auto listening = centurion::engine::transport::server::start(daemon->host_, daemon->lock_, std::move(options));
    REQUIRE(listening.has_value());
    daemon->server_.emplace(std::move(*listening));
    return daemon;
  }
  ~test_daemon() {
    if (server_) {
      server_->stop();
    }
    static_cast<void>(host_.stop());
  }
  test_daemon(test_daemon const&)                    = delete;
  auto operator=(test_daemon const&) -> test_daemon& = delete;
};

constexpr std::string_view approval_script =
    R"lua(return workflow.complete(workflow.interact("approve", [[{"version":1,"prompt":"Ship it?","type":"approval"}]])))lua";
constexpr std::string_view receive_script = R"lua(return workflow.complete(workflow.receive("go", "proceed")))lua";

// Starts, in-process, a run waiting on an approval and one waiting on a signal; returns the interaction and the
// signal's run.
auto waiting_runs(workspace const& space) -> std::pair<std::string, std::string> {
  space.write("ask.lua", approval_script);
  space.write("wait.lua", receive_script);
  REQUIRE(invoke(space, {"script", "run", space.path("ask.lua"), "--wait", "--timeout", "20"}).code_ ==
          static_cast<int>(cmdlib::exit_code::run_waiting));
  auto const listed = invoke(space, {"interaction", "list"});
  REQUIRE(listed.code_ == 0);
  auto const interaction_id = listed.out_.substr(0, listed.out_.find(' '));
  auto const before         = invoke(space, {"run", "list"}).out_;
  REQUIRE(invoke(space, {"script", "run", space.path("wait.lua"), "--engine-version", "lua-5.5-v9", "--wait", "--timeout", "20"})
              .code_ == static_cast<int>(cmdlib::exit_code::run_waiting));
  auto const after = invoke(space, {"--json", "run", "list"}).out_;
  auto       runs  = std::vector<std::string>{};
  for (auto at = after.find(R"("id":")"); at != std::string::npos; at = after.find(R"("id":")", at + 1)) {
    runs.push_back(after.substr(at + 6, after.find('"', at + 6) - at - 6));
  }
  auto const signal_run = std::ranges::find_if(runs, [&](std::string const& id) { return !before.contains(id); });
  REQUIRE(signal_run != runs.end());
  return {interaction_id, *signal_run};
}

} // namespace

TEST_CASE("under join, answers, signals and run control go through the daemon serving the database", "[cli][daemon-mode]") {
  workspace space;
  auto const [interaction_id, signal_run] = waiting_runs(space);
  auto daemon                             = test_daemon::start(space, {});

  auto answered = invoke(space, {"interaction", "answer", interaction_id, "approve", "--key", "a-1"});
  INFO(answered.err_);
  REQUIRE(answered.code_ == 0);
  CHECK(answered.out_.find("answered  run ") != std::string::npos);
  CHECK(answered.out_.ends_with(" is runnable\n"));
  // The daemon's request ledger replays the key, as the store does in-process.
  CHECK(invoke(space, {"interaction", "answer", interaction_id, "approve", "--key", "a-1"}).out_.find("replayed") !=
        std::string::npos);
  CHECK(invoke(space, {"interaction", "answer", interaction_id, "maybe"}).code_ == static_cast<int>(cmdlib::exit_code::usage));

  auto sent = invoke(space, {"run", "signal", signal_run, "proceed", "--payload", R"({"ok":true})", "--key", "s-1"});
  INFO(sent.err_);
  CHECK(sent.code_ == 0);
  CHECK(sent.out_.find("ordinal 1  delivered") != std::string::npos);
  CHECK(invoke(space, {"--json", "run", "signal", signal_run, "proceed", "--payload", R"({"ok":true})", "--key", "s-1"})
            .out_.find(R"("replayed":true)") != std::string::npos);
  CHECK(invoke(space, {"run", "signal", signal_run, "proceed", "--payload", "{nope"}).code_ ==
        static_cast<int>(cmdlib::exit_code::usage));

  // The protocol's mutations take no lineage.
  auto lineage = invoke(space, {"run", "signal", signal_run, "proceed", "--lineage", "l-1"});
  CHECK(lineage.code_ == static_cast<int>(cmdlib::exit_code::usage));
  CHECK(lineage.err_.find("--lineage isn't served through a daemon") != std::string::npos);

  // Another principal can't see the run, through the daemon as in-process.
  auto other = invoke(space, {"--principal", "bob", "run", "signal", signal_run, "proceed"});
  CHECK(other.code_ == static_cast<int>(cmdlib::exit_code::failure));
  CHECK(other.err_.starts_with("error: not_found: "));
}

TEST_CASE("a daemon that withholds direct actions refuses them to join, and --daemon never still acts in-process",
          "[cli][daemon-mode]") {
  workspace space;
  auto const [interaction_id, signal_run] = waiting_runs(space);
  auto options                            = centurion::engine::transport::serve_options{};
  options.direct_actions_                 = false;
  auto daemon                             = test_daemon::start(space, std::move(options));

  auto answer = invoke(space, {"interaction", "answer", interaction_id, "approve"});
  CHECK(answer.code_ == static_cast<int>(cmdlib::exit_code::failure));
  CHECK(answer.err_ == "error: unsupported: this daemon does not serve interaction.answer\n");
  auto signal = invoke(space, {"run", "signal", signal_run, "proceed"});
  CHECK(signal.code_ == static_cast<int>(cmdlib::exit_code::failure));
  CHECK(signal.err_ == "error: unsupported: this daemon does not serve run.signal\n");

  // Run control still goes through the daemon, which serves it.
  auto paused = invoke(space, {"run", "pause", signal_run});
  INFO(paused.err_);
  CHECK(paused.code_ == 0);
  CHECK(paused.out_.find("paused") != std::string::npos);
  auto resumed = invoke(space, {"run", "resume", signal_run});
  INFO(resumed.err_);
  CHECK(resumed.code_ == 0);

  // A start under never is refused while a daemon serves, as --local is.
  space.write("echo.lua", "return workflow.complete(workflow.input())");
  auto never_start = invoke(space, {"--daemon", "never", "script", "run", space.path("echo.lua")});
  CHECK(never_start.code_ == static_cast<int>(cmdlib::exit_code::failure));
  CHECK(never_start.err_.find("--daemon never is refused while a daemon serves it") != std::string::npos);

  // A known gap: under --daemon never an answer and a signal from the daemon's own uid are made in-process,
  // past the daemon's route rule. Only a separate uid would close it.
  auto bypass = invoke(space, {"--daemon", "never", "interaction", "answer", interaction_id, "approve"});
  INFO(bypass.err_);
  CHECK(bypass.code_ == 0);
  CHECK(bypass.out_.find("answered") != std::string::npos);
  auto bypass_signal = invoke(space, {"--daemon", "never", "run", "signal", signal_run, "proceed"});
  INFO(bypass_signal.err_);
  CHECK(bypass_signal.code_ == 0);
}

TEST_CASE("serve status and serve stop report and stop the daemon serving the database", "[cli][serve][daemon-mode]") {
  workspace space;
  CHECK(invoke(space, {"serve", "status"}).out_ == std::format("no daemon serves {}\n", space.path("engine.db")));
  CHECK(invoke(space, {"--json", "serve", "status"}).out_ == "{\"served\":false}\n");
  CHECK(invoke(space, {"serve", "stop"}).out_ == std::format("no daemon serves {}\n", space.path("engine.db")));

  auto       served = std::async(std::launch::async, [&space] { return invoke(space, {"serve"}); });
  auto const until  = std::chrono::steady_clock::now() + std::chrono::seconds{10};
  while (!std::filesystem::exists(space.path("engine.db.sock")) && std::chrono::steady_clock::now() < until) {
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
  }
  auto status = invoke(space, {"serve", "status"});
  INFO(status.err_);
  CHECK(status.code_ == 0);
  CHECK(status.out_.starts_with(std::format("pid {}  centurion-engine ", ::getpid())));
  CHECK(status.out_.find("long_running") != std::string::npos);
  CHECK(status.out_.find("staying up: long_running") != std::string::npos);
  auto json_status = invoke(space, {"--json", "serve", "status"});
  CHECK(json_status.out_.starts_with(R"({"served":true,"daemon":{"server":"centurion-engine )"));

  auto stopped = invoke(space, {"serve", "stop"});
  INFO(stopped.err_);
  CHECK(stopped.code_ == 0);
  CHECK(stopped.out_ == std::format("stopped pid {}\n", ::getpid()));
  REQUIRE(served.wait_for(std::chrono::seconds{20}) == std::future_status::ready);
  CHECK(served.get().err_.ends_with("stopping: daemon.stop\n"));
  CHECK_FALSE(centurion::engine::transport::served_by(space.path("engine.db")).has_value());
}

namespace {

// The command surface the tree declares, one line for each command path, positional and option, in the format of
// command-surface.txt: the list the CLI11 wrapper registered before the move to etcli-cpp, kept as test data.
auto surface_of_tree() -> std::vector<std::string> {
  constexpr auto& tree    = cw::tree;
  auto            lines   = std::vector<std::string>{};
  auto const      path_of = [&](std::size_t node) {
    auto words = std::vector<std::string_view>{};
    for (auto current = node; current != etcli::npos && current != 0; current = tree.nodes_[current].parent_) {
      words.push_back(tree.nodes_[current].name_.view());
    }
    std::ranges::reverse(words);
    auto path = std::string{};
    for (auto const word : words) {
      path += (path.empty() ? "" : " ");
      path += word;
    }
    return path;
  };
  for (std::size_t node = 0; node < tree.size(); ++node) {
    auto const& command = tree.nodes_[node];
    auto const  path    = node == 0 ? std::string{"(global)"} : path_of(node);
    if (node != 0) {
      lines.push_back("command " + path);
    }
    for (std::size_t index = 0; index < command.option_count_; ++index) {
      auto const& option = command.options_[index];
      auto        line   = std::format("option {} {}", path, option.long_name_.view());
      if (!option.environment_.empty()) {
        line += std::format(" env {}", option.environment_.view());
      }
      lines.push_back(std::move(line));
    }
    for (std::size_t index = 0; index < command.positional_count_; ++index) {
      lines.push_back(std::format("positional {} <{}>", path, command.positionals_[index].name_.view()));
    }
  }
  std::ranges::sort(lines);
  return lines;
}

auto surface_of_file(std::string const& path) -> std::vector<std::string> {
  auto lines = std::vector<std::string>{};
  auto input = std::ifstream{path};
  REQUIRE(input.good());
  for (auto line = std::string{}; std::getline(input, line);) {
    if (!line.empty() && line.front() != '#') {
      lines.push_back(line);
    }
  }
  std::ranges::sort(lines);
  return lines;
}

} // namespace

TEST_CASE("the tree declares the command surface the CLI11 wrapper registered, and no other", "[cli][surface]") {
  auto const before = surface_of_file(CENTURION_WORKFLOW_SURFACE);
  auto const after  = surface_of_tree();
  REQUIRE_FALSE(before.empty());
  auto missing = std::vector<std::string>{};
  auto added   = std::vector<std::string>{};
  std::ranges::set_difference(before, after, std::back_inserter(missing));
  std::ranges::set_difference(after, before, std::back_inserter(added));
  INFO("missing from the tree: " << missing.size() << ", added by the tree: " << added.size());
  for (auto const& line : missing) {
    UNSCOPED_INFO("missing: " << line);
  }
  for (auto const& line : added) {
    UNSCOPED_INFO("added: " << line);
  }
  CHECK(missing.empty());
  CHECK(added.empty());
  CHECK(before == after);
}

TEST_CASE("a value of the wrong kind is a parse error with the usage code, and no handler runs", "[cli][kinds]") {
  workspace  space;
  auto const usage = static_cast<int>(cmdlib::exit_code::usage);
  struct bad_value {
    std::vector<std::string> words_;
    std::string_view         message_; // etcli's line for the kind of failure
  };
  constexpr auto invalid_timeout = "error: invalid value for '--timeout'\n";
  constexpr auto invalid_empty   = "error: invalid value '': must not be empty\n";
  auto const     cases           = std::vector<bad_value>{
      {{"run", "start", "greet", "--timeout", "soon"}, invalid_timeout},                            // an integer
      {{"run", "start", "greet", "--timeout", "-1"}, invalid_timeout},                              // unsigned
      {{"serve", "stop", "--timeout", "1.5"}, invalid_timeout},                                     // an integer
      {{"--daemon-wait", "soon", "run", "list"}, "error: invalid value for '--daemon-wait'\n"},     // a duration
      {{"--daemon-wait", "10d", "run", "list"}, "error: invalid value for '--daemon-wait'\n"},      // a duration
      {{"--daemon", "sometimes", "run", "list"}, "error: unrecognized choice value 'sometimes'\n"}, // a choice
      {{"interaction", "list", "--status", "done"}, "error: unrecognized choice value 'done'\n"},   // a choice
      {{"run", "start", "greet", "--effects", ""}, invalid_empty},                                  // text that must not be empty
      {{"run", "cancel", "r1", "--reason", ""}, invalid_empty},                                     // text that must not be empty
      {{"script", "run", "x.lua", "--modules", ""}, invalid_empty}, // a path that must not be empty
  };
  for (auto const& each : cases) {
    auto const refused = invoke(space, each.words_);
    INFO(each.words_.back() << ": " << refused.err_);
    CHECK(refused.code_ == usage);
    CHECK(refused.err_ == each.message_);
    CHECK(refused.out_.empty());
  }
  // The database was never opened: the parse failed before any handler ran.
  CHECK_FALSE(std::filesystem::exists(space.path("engine.db")));
}

TEST_CASE("a duration without a unit is seconds, and an unsigned option takes no sign", "[cli][kinds]") {
  workspace space;
  CHECK(invoke(space, {"--daemon", "never", "--daemon-wait", "5", "run", "list"}).code_ == 0);
  CHECK(invoke(space, {"--daemon", "never", "--daemon-wait", "250ms", "run", "list"}).code_ == 0);
  CHECK(invoke(space, {"--daemon", "never", "--daemon-wait", "2m", "run", "list"}).code_ == 0);
}

TEST_CASE("a handler's failure keeps its exit code and its stderr text through the failure hook", "[cli][exit-codes]") {
  workspace space;
  space.write("bundles/greet/bundle.json", manifest);
  space.write("bundles/greet/main.lua", "return workflow.complete(workflow.input())\n");
  REQUIRE(invoke(space, {"bundle", "install", space.path("bundles")}).code_ == 0);

  // 1: a command that fails, with its `error: <code>: <message>` line.
  auto const refused = invoke(space, {"run", "start", "greet", "--input", "{}"});
  CHECK(refused.code_ == static_cast<int>(cmdlib::exit_code::failure));
  CHECK(refused.err_ == "error: invalid_argument: input is missing required field who\n");
  CHECK(refused.out_.empty());

  // 2: an invalid request the handler itself refuses.
  auto const unnamed = invoke(space, {"bundle", "publish", "greet"});
  CHECK(unnamed.code_ == static_cast<int>(cmdlib::exit_code::usage));
  CHECK(unnamed.err_ == "error: name the bundle as name@version\n");

  // A command word that needs a subcommand, and no command at all, are usage errors too.
  auto const group = invoke(space, {"run"});
  CHECK(group.code_ == static_cast<int>(cmdlib::exit_code::usage));
  CHECK(group.err_ == "error: run needs a subcommand; run --help lists them\n");

  // 3 and 5 are covered where a run fails or replays differently, in the end-to-end cases above; 4 is `blocked:`.
  auto const missing = invoke(space, {"run", "show", "no-such-run"});
  CHECK(missing.code_ == static_cast<int>(cmdlib::exit_code::failure));
  CHECK(missing.err_ == "error: workflow run no-such-run does not exist\n");
}

TEST_CASE("the help page quoted in docs/cli.md is the one the binary writes", "[cli][help]") {
  auto guide = std::ifstream{CENTURION_WORKFLOW_CLI_GUIDE};
  REQUIRE(guide.good());
  auto const text   = std::string{std::istreambuf_iterator<char>{guide}, std::istreambuf_iterator<char>{}};
  auto const marker = std::string_view{"```text\n$ centurion-workflow run start --help\n"};
  auto const begin  = text.find(marker);
  REQUIRE(begin != std::string::npos);
  auto const body = begin + marker.size();
  auto const end  = text.find("\n```\n", body);
  REQUIRE(end != std::string::npos);
  auto const quoted = text.substr(body, end - body) + "\n";

  workspace const space;
  auto const      help = invoke(space, {"run", "start", "--help"});
  CHECK(help.code_ == 0);
  CHECK(help.err_.empty());
  CHECK(help.out_ == quoted);

  // An unknown word near a known one is answered with a suggestion, as docs/cli.md says.
  auto const typo = invoke(space, {"ruun", "list"});
  CHECK(typo.code_ == static_cast<int>(cmdlib::exit_code::usage));
  CHECK(typo.err_ == "error: unrecognized command 'ruun'; did you mean 'run'?\n");
}

TEST_CASE("pool list shows each pool of the database, as text and as JSON", "[cli][pool]") {
  workspace space;
  REQUIRE(invoke(space, {"db", "migrate"}).code_ == 0);
  CHECK(invoke(space, {"pool", "list"}).out_.empty());
  CHECK(invoke(space, {"pool", "list", "--json"}).out_ == "{\"pools\":[]}\n");
  CHECK(invoke(space, {"pool"}).code_ == static_cast<int>(cmdlib::exit_code::usage));
}

TEST_CASE("a held run is listed as one, cannot be answered, and exports", "[cli][e2e][held]") {
  namespace rt = centurion::engine::runtime;
  workspace space;
  space.write("bundles/greet/bundle.json", manifest);
  space.write("bundles/greet/main.lua", "return workflow.complete(workflow.input())\n");
  {
    auto options         = rt::runtime_options{};
    options.database_    = {.path_ = space.path("engine.db")};
    options.start_check_ = [](rt::start_subject const&) -> std::expected<std::optional<rt::start_question>, std::string> {
      return rt::start_question{.prompt_ = "May greet start?"};
    };
    auto host = rt::runtime::open(std::move(options));
    REQUIRE(host.has_value());
    REQUIRE(rt::install_bundles(
                host->bundles(), space.path("bundles"), [&host] { return host->new_identifier(); }, rt::utc_now())
                .has_value());
    REQUIRE(
        rt::start_bundle_run(
            *host,
            rt::bundle_start{.name_ = "greet", .input_json_ = R"({"who":"x"})", .principal_ = "local", .request_key_ = "held"})
            .has_value());
  }
  auto const run_id = first_run_id(space);

  auto listed = invoke(space, {"interaction", "list"});
  REQUIRE(listed.code_ == 0);
  CHECK(listed.out_.find("May greet start?") != std::string::npos);
  CHECK(listed.out_.find("held start: the host that asked settles it") != std::string::npos);
  CHECK(listed.out_.find("approve, reject") == std::string::npos);
  auto const json_list = invoke(space, {"--json", "interaction", "list"});
  CHECK(json_list.out_.find(R"("held_start":true)") != std::string::npos);
  auto const at = json_list.out_.find(R"("id":")");
  REQUIRE(at != std::string::npos);
  auto const id = json_list.out_.substr(at + 6, 36);

  auto answered = invoke(space, {"interaction", "answer", id, "approve"});
  CHECK(answered.code_ == static_cast<int>(cmdlib::exit_code::failure));
  CHECK(answered.err_.find("the host that asked settles it, or cancel the run") != std::string::npos);
  CHECK(answered.err_.find("gate") == std::string::npos);

  auto exported = invoke(space, {"run", "export", run_id});
  CHECK(exported.code_ == 0);
  CHECK(exported.out_.find("waiting_user") != std::string::npos);
  CHECK(exported.out_.find("interaction.requested") != std::string::npos);
  CHECK(exported.out_.find("May greet start?") != std::string::npos);
  auto const replayed = invoke(space, {"--json", "run", "replay", run_id});
  CHECK(replayed.code_ == 0);
  CHECK(replayed.out_.find(R"("verdict":"consistent")") != std::string::npos);
}

namespace {

namespace wire = centurion::engine::wire;

// A daemon that only answers `hello`, with the welcome it is given, and keeps every operation it is asked for. It holds
// the database's daemon lock, so commands under `join` come to it.
class answering_daemon {
  std::filesystem::path                                    _socket;
  std::optional<centurion::engine::transport::daemon_lock> _lock;
  int                                                      _listener{-1};
  std::mutex                                               _mutex;
  std::vector<std::string>                                 _asked;
  std::jthread                                             _thread;

  void serve(int connection, wire::welcome& greeting) {
    auto reader = wire::frame_reader{};
    auto buffer = std::array<char, 4096>{};
    for (;;) {
      auto const got = ::recv(connection, buffer.data(), buffer.size(), 0);
      if (got <= 0) {
        return;
      }
      reader.feed(std::string_view{buffer.data(), static_cast<std::size_t>(got)});
      for (auto frame = reader.next(); frame && *frame; frame = reader.next()) {
        auto const message = wire::parse_client_message(**frame);
        if (!message) {
          return;
        }
        if (auto const* asked = std::get_if<wire::request>(&*message)) {
          {
            auto const held = std::lock_guard{_mutex};
            _asked.push_back(asked->op_);
          }
          if (on_request_) {
            on_request_(*asked, greeting);
          }
          return;
        }
        if (std::holds_alternative<wire::hello>(*message)) {
          auto const sent = wire::encode_frame(*wire::encode(wire::server_message{greeting}));
          static_cast<void>(::send(connection, sent->data(), sent->size(), 0));
        }
      }
    }
  }

public:
  // What a request does before its connection is closed with no answer. It may change what the next caller is greeted
  // with.
  using on_request = std::function<void(wire::request const&, wire::welcome&)>;
  on_request on_request_;

  answering_daemon(workspace const& space, wire::welcome greeting, on_request hook = {})
      : _socket(space.path("engine.db.sock")), on_request_(std::move(hook)) {
    auto lock = centurion::engine::transport::daemon_lock::acquire(space.path("engine.db"));
    REQUIRE(lock.has_value());
    _lock.emplace(std::move(*lock));
    std::filesystem::remove(_socket);
    auto address       = ::sockaddr_un{};
    address.sun_family = AF_UNIX;
    auto const name    = _socket.string();
    REQUIRE(name.size() < sizeof address.sun_path);
    std::ranges::copy(name, address.sun_path);
    _listener = ::socket(AF_UNIX, SOCK_STREAM, 0);
    REQUIRE(::bind(_listener, reinterpret_cast<::sockaddr const*>(&address), sizeof address) == 0);
    REQUIRE(::listen(_listener, 8) == 0);
    _thread = std::jthread{[this, greeting = std::move(greeting)](std::stop_token const& stop) mutable {
      // Neither wait is left open: a test that goes wrong fails here rather than hangs.
      while (!stop.stop_requested()) {
        auto ready = ::pollfd{.fd = _listener, .events = POLLIN, .revents = 0};
        if (::poll(&ready, 1, 20) <= 0) {
          continue;
        }
        auto const connection = ::accept(_listener, nullptr, nullptr);
        if (connection < 0) {
          continue;
        }
        auto const limit = ::timeval{.tv_sec = 30, .tv_usec = 0};
        ::setsockopt(connection, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
        serve(connection, greeting);
        ::close(connection);
      }
    }};
  }
  answering_daemon(answering_daemon const&)                    = delete;
  auto operator=(answering_daemon const&) -> answering_daemon& = delete;
  ~answering_daemon() {
    die();
    _thread = {}; // Stops and joins it.
    ::close(_listener);
  }
  // Stops being there: the socket goes and the lock is released.
  void die() {
    ::shutdown(_listener, SHUT_RDWR);
    std::filesystem::remove(_socket);
    _lock.reset();
  }
  [[nodiscard]] auto asked() -> std::vector<std::string> {
    auto const held = std::lock_guard{_mutex};
    return _asked;
  }
};

auto own_server() -> std::string {
  return std::format("centurion-engine {}", centurion::engine::version::to_string(centurion::engine::version::current));
}

} // namespace

TEST_CASE("a command that changes something sends nothing to a daemon it must not ask", "[cli][daemon-mode]") {
  struct daemon_of {
    std::string   what_;
    std::string   server_;
    std::uint64_t schema_;
  };
  auto const current  = centurion::engine::store::schema_version();
  auto const daemons  = std::vector<daemon_of>{{"another version", "centurion-engine 0.0.0", current},
                                               {"says no schema", own_server(), 0},
                                               {"an older schema", own_server(), current - 1},
                                               {"a newer schema", own_server(), current + 1}};
  auto const commands = std::vector<std::vector<std::string>>{{"script", "run", "echo.lua", "--input", "{}"},
                                                              {"script", "run", "echo.lua", "--input", "{}", "--wait"},
                                                              {"run", "start", "greet", "--input", "{}"},
                                                              {"interaction", "answer", "i-1", "approve"},
                                                              {"run", "signal", "r-1", "proceed"},
                                                              {"run", "pause", "r-1"},
                                                              {"run", "resume", "r-1"},
                                                              {"run", "cancel", "r-1"}};
  for (auto const& each : daemons) {
    for (auto const* mode : {"join", "auto"}) {
      // A daemon of one schema and another name, such as a consumer program's, is one `join` works with.
      if (std::string_view{mode} == "join" && each.schema_ == current) {
        continue;
      }
      for (auto words : commands) {
        workspace space;
        space.write("echo.lua", "return workflow.complete(workflow.input())");
        if (words.front() == "script") {
          words[2] = space.path("echo.lua");
        }
        words.insert(words.begin(), {"--daemon", mode});
        auto daemon = answering_daemon{space, wire::welcome{.engine_    = "0",
                                                            .principal_ = "local",
                                                            .ops_       = {},
                                                            .limits_    = {},
                                                            .server_    = each.server_,
                                                            .contracts_ = centurion::engine::transport::contracts_digest({}),
                                                            .schema_    = each.schema_}};
        auto const refused = invoke(space, words);
        INFO(each.what_ << ' ' << mode << ' ' << words[2] << ' ' << words[3] << ": " << refused.err_);
        CHECK(refused.code_ == static_cast<int>(cmdlib::exit_code::failure));
        CHECK(refused.err_.contains(std::format("serve stop --database {}", space.path("engine.db"))));
        CHECK(daemon.asked().empty());
        // Nothing was made beside the daemon's lock and socket either.
        CHECK_FALSE(std::filesystem::exists(space.path("engine.db")));
      }
    }
  }
}

TEST_CASE("under join, a daemon of another program and one schema starts, controls and refuses as before", "[cli][daemon-mode]") {
  workspace space;
  auto const [interaction_id, signal_run] = waiting_runs(space);
  space.write("bundles/greet/bundle.json", manifest);
  space.write("bundles/greet/main.lua", "return workflow.complete(workflow.input())\n");
  REQUIRE(invoke(space, {"bundle", "install", space.path("bundles")}).code_ == 0);
  // A daemon that names itself and withholds direct actions, as a consumer's daemon may.
  auto options            = centurion::engine::transport::serve_options{};
  options.server_         = "another-program 0.0.1";
  options.direct_actions_ = false;
  auto daemon             = test_daemon::start(space, std::move(options));

  auto const started = invoke(space, {"run", "start", "greet", "--input", R"({"who":"x"})", "--wait", "--timeout", "20"});
  INFO(started.err_);
  CHECK(started.code_ == 0);
  CHECK(started.out_.contains("completed"));
  for (auto const* control : {"pause", "resume", "cancel"}) {
    auto const done = invoke(space, {"run", control, signal_run});
    INFO(control << ": " << done.err_);
    CHECK(done.code_ == 0);
  }
  auto const answer = invoke(space, {"interaction", "answer", interaction_id, "approve"});
  CHECK(answer.err_ == "error: unsupported: this daemon does not serve interaction.answer\n");
  auto const signal = invoke(space, {"run", "signal", signal_run, "proceed"});
  CHECK(signal.err_ == "error: unsupported: this daemon does not serve run.signal\n");
}

namespace {

auto current_greeting() -> wire::welcome {
  return wire::welcome{.engine_    = "0",
                       .principal_ = "local",
                       .ops_       = {},
                       .limits_    = {},
                       .server_    = own_server(),
                       .contracts_ = centurion::engine::transport::contracts_digest({}),
                       .schema_    = centurion::engine::store::schema_version()};
}

auto member_of(std::string const& args_json, std::string_view name) -> std::string {
  auto const document = centurion::engine::json::document::parse(args_json);
  REQUIRE(document.has_value());
  return document->at_key(name)
      .and_then([](centurion::engine::json::value found) { return found.get<std::string>(); })
      .value_or("");
}

auto times(std::string const& text, std::string_view part) -> std::size_t {
  auto count = std::size_t{0};
  for (auto at = text.find(part); at != std::string::npos; at = text.find(part, at + 1)) {
    ++count;
  }
  return count;
}

} // namespace

TEST_CASE("a request a daemon carried out and never answered is not carried out again in this process", "[cli][daemon-mode]") {
  namespace rt = centurion::engine::runtime;
  workspace space;
  auto const [interaction_id, signal_run] = waiting_runs(space);
  space.write("bundles/greet/bundle.json", manifest);
  space.write("bundles/greet/main.lua", "return workflow.complete(workflow.input())\n");
  REQUIRE(invoke(space, {"bundle", "install", space.path("bundles")}).code_ == 0);
  space.write("echo.lua", "return workflow.complete(workflow.input())");
  auto const runs   = [&] { return times(invoke(space, {"--json", "run", "list", "--all"}).out_, R"("id":")"); };
  auto const before = runs();
  // The daemon does what it was asked, then dies before it answers.
  auto const lost = [&](std::vector<std::string> words, std::function<void(rt::runtime&, std::string const&)> does) {
    answering_daemon* self = nullptr;
    auto              hook = [&](wire::request const& asked, wire::welcome&) {
      auto host = rt::runtime::open(rt::runtime_options{.database_ = {.path_ = space.path("engine.db")}});
      REQUIRE(host.has_value());
      does(*host, asked.args_json_);
      self->die();
    };
    auto daemon = answering_daemon{space, current_greeting(), hook};
    self        = &daemon;
    return invoke(space, std::move(words));
  };

  auto const started =
      lost({"run", "start", "greet", "--input", R"({"who":"x"})"}, [](rt::runtime& host, std::string const& args) {
        REQUIRE(rt::start_bundle_run(host, rt::bundle_start{.name_        = "greet",
                                                            .input_json_  = R"({"who":"x"})",
                                                            .principal_   = "local",
                                                            .request_key_ = member_of(args, "request_key")})
                    .has_value());
      });
  INFO(started.err_);
  CHECK(started.code_ == 0);
  CHECK(runs() == before + 1);

  auto const scripted =
      lost({"script", "run", space.path("echo.lua"), "--input", "{}"}, [](rt::runtime& host, std::string const& args) {
        REQUIRE(rt::start_script_run(host, rt::script_start{.source_      = member_of(args, "source"),
                                                            .name_        = "echo",
                                                            .input_json_  = "{}",
                                                            .principal_   = "local",
                                                            .request_key_ = member_of(args, "request_key")})
                    .has_value());
      });
  INFO(scripted.err_);
  CHECK(scripted.code_ == 0);
  CHECK(runs() == before + 2);

  auto const signalled =
      lost({"run", "signal", signal_run, "proceed", "--payload", "{}"}, [&](rt::runtime& host, std::string const& args) {
        REQUIRE(host.signal(rt::signal_send{.run_id_       = signal_run,
                                            .name_         = "proceed",
                                            .payload_json_ = "{}",
                                            .principal_    = "local",
                                            .lineage_ref_  = std::nullopt,
                                            .request_key_  = member_of(args, "request_key")})
                    .has_value());
      });
  INFO(signalled.err_);
  CHECK(signalled.code_ == 0);
  CHECK(signalled.out_.contains("delivered")); // A second signal would find the run no longer waiting, and be queued.
  CHECK(times(invoke(space, {"run", "history", signal_run}).out_, "signal.received") == 1);
}

TEST_CASE("a refusal after a request was sent says that it may have been carried out", "[cli][daemon-mode]") {
  auto const commands = std::vector<std::pair<std::vector<std::string>, std::string>>{
      {{"run", "start", "greet", "--input", "{}"}, "run list --all"},
      {{"run", "signal", "r-1", "proceed"}, "run history r-1"},
      {{"run", "cancel", "r-1"}, "run history r-1"},
      {{"interaction", "answer", "i-1", "approve"}, "interaction list"}};
  for (auto const* mode : {"join", "auto"}) {
    for (auto const& [command, shows] : commands) {
      workspace space;
      // The daemon takes the request and is then one of an older program.
      auto daemon =
          answering_daemon{space, current_greeting(), [](wire::request const&, wire::welcome& next) { next.schema_ = 0; }};
      auto words = command;
      words.insert(words.begin(), {"--daemon", mode});
      auto const refused = invoke(space, words);
      INFO(mode << ' ' << command[1] << ": " << refused.err_);
      CHECK(refused.code_ == static_cast<int>(cmdlib::exit_code::failure));
      CHECK(refused.err_.contains("may have been carried out"));
      CHECK(refused.err_.contains(shows));
      CHECK(daemon.asked().size() == 1);
    }
  }
}

// Waits out the client's own limit on a response, so it takes about half a minute.
TEST_CASE("a request a daemon never answers may have been carried out, and the command says how to see", "[cli][daemon-mode]") {
  workspace  space;
  auto       daemon = answering_daemon{space, current_greeting(), [](wire::request const&, wire::welcome&) {
                                   std::this_thread::sleep_for(std::chrono::seconds{31});
                                       }};
  auto const silent = invoke(space, {"--principal", "other", "run", "cancel", "r-1"});
  INFO(silent.err_);
  CHECK(silent.code_ == static_cast<int>(cmdlib::exit_code::failure));
  CHECK(silent.err_.contains("may have been carried out"));
  CHECK(silent.err_.contains(std::format("`run history r-1 --database {} --principal other`", space.path("engine.db"))));
  CHECK(daemon.asked().size() == 1);
}

TEST_CASE("bundle install says that a bundle keeps another copy of the host's modules", "[cli][bundle]") {
  namespace rt = centurion::engine::runtime;
  workspace space;
  space.write("bundles/greet/bundle.json",
              centurion::engine::testing::manifest_text({.name_ = "greet", .engine_version_ = "lua-5.5-v10"}));
  space.write("bundles/greet/main.lua", "return workflow.complete('{}')\n");
  {
    auto options      = rt::runtime_options{};
    options.database_ = centurion::engine::store::options{.path_ = space.path("engine.db")};
    auto host         = rt::runtime::open(std::move(options));
    REQUIRE(host.has_value());
    auto const modules = std::vector<rt::lua_module>{{.name_ = "host.one", .source_ = "return 1"}};
    REQUIRE(rt::install_bundles(
                host->bundles(), space.path("bundles"), [&host] { return host->new_identifier(); }, rt::utc_now(), modules)
                .has_value());
  }
  auto const again = invoke(space, {"bundle", "install", space.path("bundles")});
  REQUIRE(again.code_ == 0);
  CHECK(again.out_.starts_with("unchanged greet@1"));
  CHECK(again.out_.find("keeps another copy of the host's modules") != std::string::npos);
}
