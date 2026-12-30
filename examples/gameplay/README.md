# Gameplay examples

| Folder | What it is |
|---|---|
| `resources/` | Five reference resources and `AGENTS.md`: copy the folder into a server and change what you like |
| `host/` | `msix_gameplay_demo`, a small server application that runs the resources with synthetic players and restarts on the same database |

## Running the demo

```powershell
scripts\msix.cmd cmake --build --preset release --target msix_gameplay_demo
build\windows-x64\bin\Release\msix_gameplay_demo.exe examples\gameplay\resources $env:TEMP\demo.db
```

It prints each step (`[ ok ]` or `[FAIL]`) and ends with `DEMO PASSED`. The test suite runs it as `gameplay.reference_resources`.

| Phase | What happens |
|---|---|
| 1-2 | The session coordinator starts; two synthetic players log in; `gameplay.characters` creates and activates their first characters (100.00 starting cash); a duplicate login and a bad credential are refused |
| 3 | Banking: a loan, deposits, a payment sent twice with the same `request_key` (paid once), an overdraft refused |
| 4 | Shops: water from cash, a jacket from the bank, an unaffordable purchase refused |
| 5 | Apartments: purchase, second purchase refused, entry refused, invitation, entry into the owner's instance |
| 6 | Jobs: on duty, the clock advances 10 minutes, salary paid |
| 7 | Alice creates a second character (switch) and goes back |
| 8 | Bob's connection drops: his session is suspended, he resumes with the same character, his shift ended |
| 9-11 | The server crashes; on restart both sessions are recovered; Alice resumes with her balances, items and apartment, then quits |

## The resources

| Resource | Commands | Shows |
|---|---|---|
| `gameplay.characters` (2.0) | `characters`, `character-create`, `character-select`, `character-menu`, `character-retire` | The login flow on `session.*` events: character menu, creation, selection, switching; export `character_of(session)`; event `characters.ready` |
| `gameplay.banking` | `balance`, `deposit`, `withdraw`, `pay` | Balances, transfers, idempotent payments |
| `gameplay.shops` | `buy`, `inventory`, `wear` | Item definitions and shops from config, purchases, equipment |
| `gameplay.apartments` | `apartments`, `apartment-buy`, `apartment-sell`, `apartment-invite`, `apartment-enter` | Property definitions, purchase and sale, access, instances; event `apartments.entered` |
| `gameplay.jobs` | `duty` | Salaries on a timer with idempotent request keys |

All coordinates, interiors, items and prices are synthetic placeholders.
