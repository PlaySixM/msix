local countdown = require("lib.countdown")

-- A one-shot timer.
msix.timer.after(100, function() msix.log.info("100 ms after start") end)

-- A repeating timer that cancels itself after three ticks (inside the module).
countdown.start(3, 50, function()
  msix.log.info("countdown finished")
  msix.emit("timers.countdown_done", { resource = msix.resource.id })
end)
