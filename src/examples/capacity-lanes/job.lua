-- One job in a lane. Input: {"lane": "encode", "item": 3}.
--
-- The script doesn't limit anything. Each activity type declares how many
-- of its attempts may run at once, across every run, and the engine admits
-- attempts within that limit: a lane.
local input = json.decode(workflow.input())
local done = json.decode(workflow.activity("work", "example." .. input.lane .. "@1", json.encode({ item = input.item })))
workflow.complete(json.encode(done))
