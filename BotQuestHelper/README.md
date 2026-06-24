# BotQuestHelper Addon v0.3

Adds buttons for both object approaches:

- GO Info / GO Use / GO Loot: experimental direct gameobject commands.
- Loot Setup / Survey / Loot Objects / Loot All: safer playerbot command bridge.
- Run Last: executes the most recent suggested `/t BotName ...` or `/p ...` command emitted by the server.

Direct gameobject loot may not work for all object types. If GO Loot reports no loot window, use Survey / Loot Objects / Run Last instead.


## v0.4 LOS bridge

The most reliable object workflow for playerbots is not direct `go->Use`.
It is the playerbot command flow:

```text
/t <bot> los
/t <bot> u <object name>
```

New buttons:
- Bot LOS
- Obj Name field
- Use Name
- Use GO Name
- `/bqh los`
