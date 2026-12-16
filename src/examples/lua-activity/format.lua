-- A module the activity requires (through `require`, frozen with the activity's code).
return {
  join = function(names) return table.concat(names, ", ") end,
}
