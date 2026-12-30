# Contributing

Thank you for helping. Small, clear changes are the easiest to accept.

## Before you start

1. Look for an open issue. For a large change, open one first and wait for a reply.
2. Build it and run the tests. [BUILDING](BUILDING.md) shows how.

## What we accept

- Bug fixes with a test that failed before the fix.
- Features for every server owner, switched off by default when they change how a server plays.
- Documentation, translations and examples.

## What we do not accept

- Game files, or anything extracted, converted or copied from the game. That includes filled game lists.
- Code you do not have the right to share, such as leaked source or code without a licence.
- Keys, passwords, player data, private addresses or logs with names in them.
- Prebuilt binaries. Say how to build it instead.
- Changes that weaken sign-in, encryption or the update check.

## Rules for the code

- **Never trust the client.** The server decides. Everything a client sends is a claim: check its size, rate and sense.
- **Never punish a slow player.** A check may correct a value or ignore a message. It may not kick, ban or take money
  from a player whose connection or PC is slow. Test with 300 ms delay and lost packets.
- **Nothing may depend on secret code.** Assume an attacker reads this repository. Secrets are settings of a service.
- Keep names, addresses and keys of a service in the service configuration, never in the middle of the code.
- Follow the style of the file you edit.

## What happens to your change

1. **You fork the repository, change it and open a pull request.** Nobody outside the project can write to `main`.
2. **Checks run on their own.** They look for secrets, game files and programs, build everything on Linux and run the tests. A red check says what to fix.
3. **A maintainer reads every line**, asks questions and tries it out. What touches sign-in, updates or money gets a second look.
4. **We merge it, or say why not.** You stay the author of your commit.
5. **It ships with the next official update**, which only the project can build and sign, and the changelog thanks you.

You don't have to wait for us: you may run your own changed version, under the licence. Please give it a name of its own ([TRADEMARK](TRADEMARK.md)).

## Pull requests

- One subject per pull request. Say what changed, why, and how you tested it. Say what you did not test.
- By sending it you confirm you may share it under the licence of the repository. Sign off with `git commit -s`.
- A maintainer reviews every change. Builds of pull requests never get the release key.
- Official releases are built and signed by the SixM project only.
