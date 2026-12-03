-- Send one notification, at most once. Input: {"to": "ada", "text": "build finished"}.
--
-- The send is an `at_most_once` activity: if its process dies at a point
-- where nobody can tell whether the message went out, the engine parks it
-- for reconciliation instead of sending it again.
local input = json.decode(workflow.input())
local sent = json.decode(workflow.activity("send", "example.send@1", json.encode(input)))
workflow.complete(json.encode(sent))
