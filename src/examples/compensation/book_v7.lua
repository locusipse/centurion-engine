-- Book an item as book.lua does, on lua-5.5-v7 (ADR-0020): a payment that
-- FAILS is now a value too. workflow.try_activity returns nil and the error,
-- so the script gives the hold back and then fails the run with its own,
-- structured reason.
local order = json.decode(workflow.input())

local hold = json.decode(workflow.activity("hold", "example.hold@1", json.encode({ item = order.item })))
local body, err = workflow.try_activity("charge", "example.charge@1",
  json.encode({ amount = order.amount, card = order.card }))

if not body then
  workflow.activity("release", "example.release@1", json.encode({ hold = hold.hold }))
  workflow.fail(json.encode({ code = "payment_failed", cause = json.decode(err).code, released = hold.hold }))
end

local payment = json.decode(body)
if payment.ok then
  workflow.complete(json.encode({ status = "booked", hold = hold.hold }))
else
  workflow.activity("release", "example.release@1", json.encode({ hold = hold.hold }))
  workflow.complete(json.encode({ status = "declined", reason = payment.reason }))
end
