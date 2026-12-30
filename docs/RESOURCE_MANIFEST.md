# Resource manifest (`resource.toml`)

Every resource is a directory, **named after the resource id** (for example `resources/examples.greeter/`), containing a `resource.toml` file in [TOML 1.0](https://toml.io), plus its scripts and other files. The server reads the manifest when it discovers the resource and again each time it starts the resource (so edits take effect on restart).

## Example

```toml
[resource]
id = "examples.greeter"            # required, unique
name = "Greeter"                   # optional, defaults to id
version = "1.0.0"                  # required, semantic version
description = "Greets players."    # optional
authors = ["Example Studio"]       # optional
runtime = "lua"                    # optional, default "lua"
api = 1                            # optional, scripting API level (default 1)
scripts = ["main.lua", "chat.lua"] # required, run in this order
config = "config.toml"             # optional, resource configuration
permissions = ["players.read"]     # optional, permissions beyond the baseline

[dependencies]                     # optional
"examples.core" = "^1.0"
"examples.chat" = ">=2.1, <3"

[limits]                           # optional; can only lower the server's limits
memory_mb = 8
instructions_per_call = 1000000
```

## `[resource]`

| Key | Type | Required | Rules |
|---|---|---|---|
| `id` | string | yes | 3–64 characters: lower-case letters, digits, `_` and `-`, in `.`-separated segments that each start with a letter (`examples.greeter`, `acme.race-timer`). Must be unique among the server's resources and equal to the name of the resource's folder, so that an id, and the permissions the operator grants to it, belong to one folder. `host` is reserved. |
| `version` | string | yes | Semantic version `MAJOR.MINOR.PATCH`, optionally `-prerelease` and `+build` (build metadata is ignored). No leading zeros. |
| `scripts` | array of strings | yes | 1–64 relative paths, no duplicates, executed in order when the resource starts. Each must exist inside the resource directory (see "Paths"). |
| `name` | string | no | ≤ 64 characters. Default: the id. |
| `description` | string | no | ≤ 1024 characters. |
| `authors` | array of strings | no | ≤ 32 entries. |
| `runtime` | string | no | Scripting language; `"lua"` (Lua 5.4) is built in. A server can register others. Unknown runtimes fail the start with `UnsupportedRuntime`. |
| `api` | integer | no | Scripting API level the resource was written for. Must be between 1 and the server's level (currently 1); a resource for a newer level is rejected with a clear message. |
| `config` | string | no | Relative path of a TOML configuration file, exposed to scripts as `msix.config`. Must exist. |
| `permissions` | array of strings | no | ≤ 64 permission names (lower-case letters, digits, `.`, `_`, `-`; start with a letter). Requesting a permission does not grant it: the server operator decides (see SCRIPTING_SECURITY.md). |

## `[dependencies]`

A table of `"resource.id" = "requirement"` (at most 64). The server starts dependencies first, stops dependents first, and refuses to start a resource whose dependencies are missing, have an unsuitable version, or form a cycle.

| Requirement | Accepts |
|---|---|
| `^1.2` or `1.2` | `>=1.2.0, <2.0.0`; for `0.x`: same minor (`^0.3` is `>=0.3.0, <0.4.0`) |
| `~1.2` | `>=1.2.0, <1.3.0`. A missing minor counts as 0: `~1` is `~1.0` and `^0` is `^0.0` (this differs from Cargo) |
| `=1.2.3` | exactly 1.2.3 |
| `>1.2`, `>=1.2`, `<2`, `<=2.1` | the comparison (missing parts count as 0) |
| `*` | any version |
| `>=1.2, <1.5` | all comma-separated terms must hold |

Pre-release versions (`1.3.0-beta`) satisfy a requirement only if a term names a pre-release of the same version, for example `>=1.3.0-beta`.

A resource may call the exports of its dependencies only (`msix.resources.call`). It may not depend on itself.

## `[limits]`

| Key | Range | Meaning |
|---|---|---|
| `memory_mb` | 1–4096 | Memory limit of the resource's script instance. The effective limit is the lower of this and the server's limit. |
| `instructions_per_call` | ≥ 1000 | VM instructions per callback invocation. The effective limit is the lower of this and the server's. |

A manifest cannot raise the server's limits. The server operator configures them in `ManagerConfig::limits`.

## Paths

Every path in the manifest, and every path a script passes to `require` or `msix.files.read`, is relative to the resource directory and must pass these checks:
- only plain segments separated by `/` or `\`, at most 32 segments and 260 bytes;
- no `.` or `..` segments, no empty segments, no absolute or UNC paths, no drive letters, no `:` (which would allow NTFS alternate data streams);
- no wildcard or control characters, no segment ending in `.` or a space, no reserved Windows device names (`CON`, `NUL`, `COM1`, `LPT1`, ... even with an extension);
- after symbolic links and junctions are resolved, the file must still be inside the resource directory.

## Validation and diagnostics

- Errors make the manifest invalid. `discover()` reports them in `diagnostics()` with the directory and the reason, and skips that resource; the others still load.
- Unknown keys are warnings (logged), so a newer manifest still loads on an older server where that is safe.
- The manifest is at most 64 KiB.

## Configuration file

The optional `config` file is TOML. Its contents become `msix.config`:
- tables become Lua tables;
- arrays become sequences;
- dates and times become strings.

The server can override top-level keys per resource (`ManagerConfig::config_overrides`), for example to change a setting without editing the resource. Each script instance receives its own copy, so changing `msix.config` in a script affects only that resource.
