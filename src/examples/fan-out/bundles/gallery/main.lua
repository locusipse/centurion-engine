-- Ingests one gallery. A gallery whose name starts with "broken" can't be read, and the run fails.
local input = json.decode(workflow.input())
if string.sub(input.name, 1, 6) == "broken" then
  error("unreadable gallery " .. input.name)
end
return workflow.complete(json.encode({ images = #input.name }))
