-- Basic event handling. The server emits synthetic player events; this resource
-- reacts to them and asks the host for the current player list.
local online = 0

msix.on("player.connected", function(player, info)
  online = online + 1
  msix.log.info(("%s joined (source: %s); %d online"):format(player.name, info.source, online))
end)

msix.on("player.disconnected", function(player)
  online = online - 1
  msix.log.info(("%s left (%s); %d online"):format(player.name, player.reason or "quit", online))
end)

-- Other resources can ask for the count through an export.
msix.exports.define("online_count", function() return online end)

-- Native host functions are only callable with the right permission.
if msix.has_permission("players.read") then
  msix.log.info("players already online: " .. #msix.players.list())
end
