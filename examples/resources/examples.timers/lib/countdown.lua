-- A module loaded with require("lib.countdown") from this resource's own folder.
local M = {}

function M.start(from, every_ms, on_done)
  local left = from
  local id
  id = msix.timer.every(every_ms, function()
    left = left - 1
    msix.log.info("countdown: " .. left)
    if left == 0 then
      msix.timer.cancel(id)
      on_done()
    end
  end)
  return id
end

return M
