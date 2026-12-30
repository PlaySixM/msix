# Example resources

Each folder is one resource, named after its id: a `resource.toml` manifest, Lua scripts and optional files. They show the scripting API ([docs/SCRIPTING_API.md](../../docs/SCRIPTING_API.md)) and are run by the external consumer example ([../scripting_consumer](../scripting_consumer)).

| Resource | Shows |
|---|---|
| `examples.welcome` | Basic event handling: synthetic `player.connected` / `player.disconnected` events, a native host function (`msix.players.list`, permission `players.read`) |
| `examples.commands` | Custom commands with arguments and an invoker; a privileged native function (`msix.players.kick`, permission `players.kick`) |
| `examples.timers` | One-shot and repeating timers, cancelling, `require` of a module in the resource |
| `examples.core` | A library resource: exports other resources can call |
| `examples.greeter` | A dependency (`examples.core` `^1.0`), calling its exports, configuration loading (`config.toml`), events between resources |
| `examples.faulty` | Error handling and recovery: errors caught with `pcall`, errors the server records, and the resource keeps working |
