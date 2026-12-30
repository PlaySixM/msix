# MSix

The libraries under SixM: network transport, sandboxed Lua resources, server management and gameplay services (characters, money,
inventories, vehicles, appearance). They know nothing about one game and can be used without SixM.

SixM is a community project. It is not made, approved or supported by Rockstar Games or Take-Two Interactive.
This repository contains no game files and no lists copied out of the game. We do not provide the game.

## Where do I start?

| I want to | Go to |
| --- | --- |
| Run a game server or write a game mode | The [**SixM**](https://github.com/PlaySixM/SixM) repository. It uses this one and has the quick start |
| Look up a Lua function | [Scripting API](docs/SCRIPTING_API.md), [gameplay API](docs/gameplay/SCRIPTING_API.md) |
| Use a library in my own C++ program | [Integration guide](docs/INTEGRATION_GUIDE.md) and `examples/` |
| Build and test it | [BUILDING](BUILDING.md) |
| Find any other guide | [All guides](docs/README.md) |

## What is here

| Folder | What it is |
| --- | --- |
| `src/transport/` | Encrypted transport (MsQuic, GameNetworkingSockets, ENet). Windows. SixM works without it |
| `src/scripting/` | Lua 5.4 resources with a sandbox, permissions and limits |
| `src/server/` | Configuration, start and stop, admin commands, roles, monitoring |
| `src/gameplay/` | SQLite storage and the gameplay services |
| `src/runtime/` | Headers for a module that runs in a game, and the link to the page host |
| `examples/`, `schemas/`, `docs/` | Examples, JSON schemas and the documentation |

Third-party parts: [docs/THIRD_PARTY_NOTICES.md](docs/THIRD_PARTY_NOTICES.md). It calls no service of ours.

Help out: [CONTRIBUTING](CONTRIBUTING.md). A security problem: [SECURITY](SECURITY.md).

## Licence

Copyright (c) 2026 the SixM contributors. The code is under the [Mozilla Public License 2.0](LICENSE): use it, change it, share it, and keep
changes to these files open. Everything in `examples` is under the [MIT licence](examples/LICENSE), so you can do what you like with it. Parts from others keep their own licence.

The licences do not cover the name and logo: [TRADEMARK](TRADEMARK.md).
