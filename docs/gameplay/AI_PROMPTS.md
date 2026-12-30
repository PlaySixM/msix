# Example prompts for AI-assisted development

These prompts are for server owners who use a coding agent to write resources. Each prompt names the documents the agent should read, the limits it must respect and how to check the result. Adapt the names and values; keep the structure.

Point the agent at `AGENTS.md` in your resources folder first: it lists the rules and the reading order. The agent does not need MSix's source code.

## A new resource

> Read `resources/AGENTS.md`, then `docs/gameplay/SCRIPTING_API.md` and `docs/gameplay/RESOURCE_MANIFEST.md`.
>
> Create a resource `myserver.fishing` in `resources/myserver.fishing/`:
> - The command `fish <session>` gives the player's character one random fish from a list in `config.toml` (mackerel 3.00, tuna 25.00), at most once every 30 seconds per character.
> - The command `sell-fish <session>` sells all fish for their price into the character's cash, using a `request_key` so a retried command pays once.
> - Use `gameplay.characters` to map sessions to characters.
> - Request only the permissions you use.
>
> Wrap service calls in `pcall` and turn reason codes into short player messages. Then run `msix_gameplay_demo resources test.db` and fix every error it prints.

## Changing a reference resource

> Read `resources/AGENTS.md` and `resources/gameplay.shops/`. Change the shop so that:
> - prices come from `config.toml` with a 10% discount on Sundays (use `os.date`);
> - buying more than 10 of one item at once is refused with a clear message.
>
> Do not change other resources. Keep the existing commands and their output format.

## A custom system on top of the services

> Read `docs/gameplay/TUTORIALS.md` ("A gang hideout") and `docs/gameplay/PROPERTY.md`.
>
> Write `myserver.gangs`:
> - A gang has a name, a leader and members (store membership in `msix.characters.data`).
> - The leader can invite and remove members with commands.
> - Each gang has a hideout property (kind `hideout`, defined in `config.toml`, not for sale).
> - Members get `resident` access, the leader `manager`.
> - Removing a member revokes their access.
>
> List the edge cases you handled (leader leaves, member in two gangs, retired characters) at the end.

## Reviewing a resource for safety

> Review `resources/myserver.casino/` against the rules in `resources/AGENTS.md` and the permission risks in `docs/gameplay/RESOURCE_MANIFEST.md`. Report:
> 1. any place where a character id could come from a player instead of the session mapping;
> 2. value-moving calls without a `request_key`;
> 3. permissions requested but not needed;
> 4. callbacks that loop over unbounded data;
> 5. arithmetic on money that could produce fractions.
>
> Quote the line for each finding. Do not change code yet.

## Debugging

> The command `apartment-buy` fails with `not-owner: ...`. Read `docs/gameplay/TROUBLESHOOTING.md` and the resource's `main.lua`, explain the cause, and propose the smallest fix.

## Data and UI contracts

> Read `docs/gameplay/EVENT_CONTRACTS.md` and `schemas/gameplay-events.v1.schema.json`. Write a resource function `wallet.summary(session)`, exported to the UI page of `myserver.hud`, that returns the character's cash and bank balances. Update the page whenever a `gameplay.economy.transaction` involving that character arrives. Never send other players' balances to the page.

## Tips

- Ask for a list of the documents the agent used; if it did not read `SCRIPTING_API.md`, the field names are probably guessed.
- Ask the agent to run the resource (with the reference host or your server) and paste the output. Claims without output are not tests.
- Keep prompts to one resource at a time; give the folder name and the id.
- Give money as cents in prompts too ("2500 = 25.00"), so the agent does not introduce decimals.

## A complete login flow and character menu

> Read `resources/AGENTS.md` (section "Sessions"), `docs/gameplay/SESSION_ARCHITECTURE.md` and `docs/gameplay/TUTORIALS.md` section 6.
>
> Replace `gameplay.characters` with `myserver.login`:
> - On `session.authenticated`, send the character list to the player's UI page (resource UI function `login.characters`).
> - Let the page create a character (name, archetype and hair chosen from `msix.characters.capabilities`) or select one.
> - Show friendly messages for `name-taken`, `slot-limit` and `unsupported`.
> - Export `character_of(session)`. Update the other resources' dependencies to `myserver.login`.
> - Keep per-player state keyed by character id; clear it on `session.character_deactivated`.
>
> Do not authenticate players in Lua: the server application does that.

## An economy and an apartment system on sessions

> Read `docs/gameplay/SCRIPTING_API.md` (Sessions, Economy, Property) and `docs/gameplay/TUTORIALS.md` 6.3 and 6.4.
>
> Write `myserver.bank` and `myserver.homes`:
> - Every command gets the acting character from the session.
> - Payments carry `request_key = "<command>:" .. character_id .. ":" .. client_request_id`.
> - Homes: buy, sell, invite by name (`characters.find`), list guests (`property.access_list`).
>
> Prove it: run `msix_gameplay_demo` with your resources and paste the output, including one refused action for a player who is not online (`no-session`).
