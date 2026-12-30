-- Reference resource: the player flow from login to play.
--
--   connection + credential  ->  (host) SessionCoordinator.connect
--   session.authenticated    ->  this resource: character menu (auto-create / auto-select per config)
--   session.select_character / create_character  ->  session.character_activated
--   gameplay (other resources use character_of(session))
--   disconnect               ->  session.suspended (connection lost) or session.closed (quit)
--
-- Replace it with your own login and character menu: everything it does goes through
-- documented msix.session.* and msix.characters.* functions.
--
-- Emits:   characters.ready {session, character_id, name, visits, resumed}
-- Exports: character_of(session) -> character_id, or nil when the session has no active character

local cfg = msix.config

local function most_recent(list)
  local best
  for _, c in ipairs(list) do
    if not best or c.last_played_at > best.last_played_at then best = c end
  end
  return best
end

-- A valid character name from the account's display name ("alice" -> "Alice").
local function default_name(display)
  local name = (display or ""):gsub("[^%a%s'%-%.]", "")
  name = name:sub(1, 1):upper() .. name:sub(2)
  if #name < 3 then name = "Player " .. name end
  return name
end

-- The character menu. A real server would send the list to the client's UI and wait for a
-- choice; this reference picks automatically when configured to.
msix.on("session.authenticated", function(e)
  local list = msix.session.characters({session = e.session})
  local ok, err
  if #list == 0 and cfg.auto_create then
    ok, err = pcall(msix.session.create_character, {
      session = e.session,
      name = default_name(e.display_name),
      appearance = cfg.default_appearance,
      metadata = {created_by = msix.resource.id},
    })
  elseif #list > 0 and cfg.auto_select then
    ok, err = pcall(msix.session.select_character, {session = e.session, character_id = most_recent(list).character_id})
  else
    return  -- wait for character-create / character-select
  end
  if not ok then msix.log.warn("character menu for", e.session, "failed:", err) end
end)

msix.on("session.character_activated", function(e)
  -- Data in this resource's own namespace (other resources cannot read it). A resumed
  -- session is the same visit.
  local visits = msix.characters.data.get({character_id = e.character_id, key = "visits"}) or 0
  if not e.resumed then
    visits = visits + 1
    msix.characters.data.set({character_id = e.character_id, key = "visits", value = visits})
  end
  msix.log.info(e.name, e.resumed and "resumed" or "joined", "visit", visits)
  msix.emit("characters.ready", {session = e.session, character_id = e.character_id, name = e.name,
                                 visits = visits, resumed = e.resumed})
end)

msix.exports.define("character_of", function(session)
  local ok, id = pcall(msix.session.character, {session = session})
  if ok then return id end
  return nil
end)

local function find_own(session, wanted)
  for _, c in ipairs(msix.session.characters({session = session})) do
    if c.character_id == wanted or c.name == wanted then return c end
  end
  error("not-found: no character '" .. tostring(wanted) .. "' on this account", 0)
end

msix.commands.register("characters", "characters <session>: the session's characters", function(args)
  local out = {}
  for _, c in ipairs(msix.session.characters({session = args[1]})) do out[#out + 1] = c.name end
  return table.concat(out, ", ")
end)

msix.commands.register("character-create", "character-create <session> <name...>: create and play a character", function(args)
  local snap = msix.session.create_character({session = args[1], name = table.concat(args, " ", 2), appearance = cfg.default_appearance})
  return snap.character.character_id
end)

msix.commands.register("character-select", "character-select <session> <name...|character_id>: play (or switch to) a character", function(args)
  local c = find_own(args[1], table.concat(args, " ", 2))
  msix.session.select_character({session = args[1], character_id = c.character_id})
  return c.name
end)

msix.commands.register("character-menu", "character-menu <session>: stop playing and go back to the menu", function(args)
  msix.session.deactivate({session = args[1]})
  return "menu"
end)

msix.commands.register("character-retire", "character-retire <session> <name...>: retire one of your characters (not the one you play)", function(args)
  local s = msix.session.get({session = args[1]})
  local c = find_own(args[1], table.concat(args, " ", 2))
  msix.characters.retire({account_id = s.account_id, character_id = c.character_id})
  return "retired"
end)
