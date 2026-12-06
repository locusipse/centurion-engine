-- A module the activity requires (ADR-0029's `require`, frozen with the activity's code).
return {
  join = function(names) return table.concat(names, ", ") end,
}
