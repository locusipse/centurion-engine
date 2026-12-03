-- Build, ask a person, then deploy or stop. Input: {"version": "1.4.0"}.
--
-- workflow.interact records a question and the run waits, in
-- `waiting_user`, without holding anything: no thread, no lease. Another
-- caller answers it later, from another process if it likes, and the run
-- carries on from here.
local input = json.decode(workflow.input())
local build = json.decode(workflow.activity("build", "example.build@1", json.encode({ version = input.version })))

local spec = json.encode({ version = 1, type = "approval", prompt = "Deploy " .. build.artifact .. "?" })
local answer = json.decode(workflow.interact("approve-deploy", spec))
if answer ~= "approve" then
  workflow.complete(json.encode({ status = "rejected", artifact = build.artifact }))
  return
end

local deployed = json.decode(workflow.activity("deploy", "example.deploy@1", json.encode({ artifact = build.artifact })))
workflow.complete(json.encode({ status = "deployed", artifact = build.artifact, at = deployed.at }))
