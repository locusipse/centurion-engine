-- One activity that works for longer than its lease. Input: {"millis": 3000}.
--
-- The engine renews the attempt's lease while the handler runs, every
-- heartbeat interval, so the attempt keeps its claim however long it takes.
local input = json.decode(workflow.input())
local done = json.decode(workflow.activity("work", "example.work@1", json.encode({ millis = input.millis })))
workflow.complete(json.encode(done))
