-- Error handling and recovery.
local handled = 0

-- 1. Errors the script expects are caught with pcall and handled locally.
msix.on("player.connected", function(player)
  local ok, err = pcall(function()
    if player.name:find("^bot") then error("bots are not welcome") end
  end)
  if not ok then
    handled = handled + 1
    msix.log.warn("handled locally: " .. err .. " (" .. handled .. " so far)")
  end
end)

-- 2. An uncaught error: the server records it (error count, last error, observer) and
--    the resource keeps running. Too many errors in a short time stop the resource.
msix.on("examples.crash", function(payload)
  error("deliberate failure: " .. tostring(payload and payload.reason))
end)

-- 3. Runaway code is interrupted by the instruction and time limits.
msix.on("examples.runaway", function()
  while true do end
end)

msix.on("examples.status", function()
  msix.log.info("still running; handled " .. handled .. " errors locally")
end)
