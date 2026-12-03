-- The `greet` workflow. Its input is {"name": "..."}. It asks the host's
-- `example.greet@1` activity for a greeting and completes with it.
--
-- `workflow.input()` and every activity result are JSON strings. The call to
-- `workflow.activity` is recorded under its key ("greeting"): on a replay, or
-- after a crash, the recorded result comes back instead of running it again.
local input = json.decode(workflow.input())
local reply = json.decode(workflow.activity("greeting", "example.greet@1", json.encode({ name = input.name })))
workflow.complete(json.encode({ greeting = reply.text }))
