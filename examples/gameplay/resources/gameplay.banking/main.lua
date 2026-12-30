-- Reference resource: banking commands for connected players.
-- Amounts are integers in minor units (cents): 1250 = 12.50.

local currency = msix.config.currency or "USD"

local function character(session)
  local id = msix.resources.call("gameplay.characters", "character_of", session)
  if not id then error("not-found: no character for session " .. tostring(session), 0) end
  return id
end

local function amount(text)
  local n = math.tointeger(tonumber(text))
  if not n or n <= 0 then error("invalid: amount must be a positive whole number of cents", 0) end
  return n
end

msix.commands.register("balance", "balance <session>", function(args)
  local id = character(args[1])
  local cash = msix.economy.balance({character_id = id, currency = currency, kind = "cash"})
  local bank = msix.economy.balance({character_id = id, currency = currency, kind = "bank"})
  return {cash = cash.balance, bank = bank.balance}
end)

msix.commands.register("deposit", "deposit <session> <cents>", function(args)
  return msix.economy.deposit({character_id = character(args[1]), currency = currency, amount = amount(args[2])})
end)

msix.commands.register("withdraw", "withdraw <session> <cents>", function(args)
  return msix.economy.withdraw({character_id = character(args[1]), currency = currency, amount = amount(args[2])})
end)

msix.commands.register("pay", "pay <session> <to_session> <cents> [request_key]", function(args)
  local from = character(args[1])
  return msix.economy.transfer({
    from_character = from, from_kind = "bank",
    to_character = character(args[2]), to_kind = "bank",
    currency = currency, amount = amount(args[3]), reason = "payment",
    -- A client retrying the same payment sends the same key. Prefixing it with the payer keeps
    -- one player's keys from colliding with another's (keys are shared by the whole resource).
    request_key = args[4] and ("pay:" .. from .. ":" .. args[4]) or nil,
  })
end)
