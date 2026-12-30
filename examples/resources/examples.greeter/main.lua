-- Configuration loading and communication between resources.
local cfg = msix.config

msix.on("player.connected", function(player)
  if not cfg.announce_joins then return end
  -- Exports of a dependency are called synchronously; values are copied.
  local name = msix.resources.call("examples.core", "format_name", player.name)
  local n = msix.resources.call("examples.core", "count_greeting")
  msix.log.info(("%s, %s%s (greeting #%d)"):format(cfg.greeting, name, cfg.style.suffix, n))
end)

-- Events emitted by other resources (here: the say command in examples.commands).
msix.on("chat.announcement", function(msg, info)
  msix.log.info(("[announcement from %s via %s] %s"):format(msg.from, info.source, msg.text))
end)

msix.on("resource.stop", function() msix.log.info("greeter stopping, goodbye") end)
