-- Reference resource: jobs and salary payments.
--
-- Each payment uses a request key built from a per-character counter kept in this
-- resource's character data: if the server stops between paying and saving the
-- counter, the next attempt reuses the key and the payment is not made twice.

local cfg = msix.config
local on_duty = {}   -- character_id -> job id

local salaries = {}
for _, j in ipairs(cfg.jobs or {}) do salaries[j.id] = j.salary end

local function character(session)
  local id = msix.resources.call("gameplay.characters", "character_of", session)
  if not id then error("not-found: no character for session " .. tostring(session), 0) end
  return id
end

local function pay(id, job)
  local count = (msix.characters.data.get({character_id = id, key = "payments"}) or 0) + 1
  msix.economy.grant({character_id = id, currency = cfg.currency, kind = "bank", amount = salaries[job],
                      reason = "salary: " .. job, request_key = "salary:" .. id .. ":" .. count})
  msix.characters.data.set({character_id = id, key = "payments", value = count})
end

msix.commands.register("duty", "duty <session> <job>|off", function(args)
  local id = character(args[1])
  if args[2] == "off" then
    on_duty[id] = nil
    return "off duty"
  end
  if not salaries[args[2]] then error("not-found: no job " .. tostring(args[2]), 0) end
  on_duty[id] = args[2]
  return "on duty as " .. args[2]
end)

msix.timer.every(cfg.pay_interval_ms or 600000, function()
  for id, job in pairs(on_duty) do
    local ok, err = pcall(pay, id, job)
    if not ok then msix.log.warn("salary for", id, "failed:", err) end
  end
end)

-- Players who stop playing (switch, quit, lost connection) go off duty.
msix.on("session.character_deactivated", function(e) on_duty[e.character_id] = nil end)
msix.on("session.suspended", function(e) on_duty[e.character_id] = nil end)
