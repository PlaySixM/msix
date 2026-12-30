-- A library resource: it exposes functions to resources that declare it as a dependency.
local greetings = 0

msix.exports.define("format_name", function(name)
  if type(name) ~= "string" or name == "" then error("name must be a non-empty string", 0) end
  return name:sub(1, 1):upper() .. name:sub(2)
end)

msix.exports.define("count_greeting", function()
  greetings = greetings + 1
  return greetings
end)
