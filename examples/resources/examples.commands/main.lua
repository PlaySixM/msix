-- Custom commands. Each handler receives the arguments (an array of strings) and the
-- invoker ({ name = ..., console = true/false }) and returns the reply.

msix.commands.register("players", "Lists connected players", function()
  local names = {}
  for _, p in ipairs(msix.players.list()) do names[#names + 1] = p.name end
  if #names == 0 then return "nobody is online" end
  return table.concat(names, ", ")
end)

msix.commands.register("kick", "kick <name> [reason]: disconnects a player", function(args, invoker)
  local name = args[1]
  if not name then error("usage: kick <name> [reason]", 0) end
  local reason = table.concat(args, " ", 2)
  if reason == "" then reason = "kicked by " .. invoker.name end
  -- msix.players.kick needs the 'players.kick' permission, granted by the server operator.
  local ok, err = pcall(msix.players.kick, name, reason)
  if not ok then return "cannot kick " .. name .. ": " .. tostring(err) end
  return ("kicked %s (%s)"):format(name, reason)
end)

msix.commands.register("say", "say <text>: announces a message to all resources", function(args, invoker)
  local text = table.concat(args, " ")
  msix.emit("chat.announcement", { from = invoker.name, text = text })
  return "announced: " .. text
end)
