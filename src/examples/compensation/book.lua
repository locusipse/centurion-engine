-- Book an item: hold it, take payment, and give the hold back if payment is
-- declined. Input: {"item": "...", "amount": 120, "card": "ok" | "declined" | "broken"}.
--
-- A declined card is an expected outcome, so `example.charge@1` reports it as
-- a successful result ({"ok": false, ...}) and this script compensates.
--
-- An activity that FAILS stops the workflow: lua-5.5-v5 has no way to catch
-- it, so the release below never runs and the hold stays. That is the gap
-- docs/use-cases.md calls "activity failures as values" (S8).
local order = json.decode(workflow.input())

local hold = json.decode(workflow.activity("hold", "example.hold@1", json.encode({ item = order.item })))
local payment = json.decode(workflow.activity("charge", "example.charge@1",
  json.encode({ amount = order.amount, card = order.card })))

if payment.ok then
  workflow.complete(json.encode({ status = "booked", hold = hold.hold }))
else
  workflow.activity("release", "example.release@1", json.encode({ hold = hold.hold }))
  workflow.complete(json.encode({ status = "declined", reason = payment.reason }))
end
