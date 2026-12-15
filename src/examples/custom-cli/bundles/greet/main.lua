-- The `greet` workflow of the custom-cli example. Its input is {"name": "..."}; it completes with a greeting and
-- calls no activity, so the example's binary needs no extension of its own.
local input = json.decode(workflow.input())
workflow.complete(json.encode({ greeting = "Hello, " .. input.name .. "!" }))
