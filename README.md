# mod-bot-quest-helper v0.3 review/fix build

No-CMake AzerothCore module.

## Safe parts

- `.botq target log`
- `.botq target abandon <questId> confirm`
- `.botq target abandon all confirm`
- `.botq npc list`
- `.botq npc accept <questId>`
- `.botq npc turnin <questId> [rewardIndex]`

## Object parts

There are two object approaches:

1. Safer playerbot bridge commands:
   - `.botq loot setup [distance]`
   - `.botq loot survey`
   - `.botq loot objects [distance]`
   - `.botq loot all [distance]`
   These only suggest/run normal playerbot chat commands such as `collect objects distance:20` and `survey`.

2. Experimental direct gameobject use:
   - `.botq go info [guidLow]`
   - `.botq go use [guidLow]`
   - `.botq go loot [guidLow]`
   This calls `GameObject::Use(bot)` and then tries normal loot packet handlers if a loot window opens. It may not work on every quest object type.

## v0.3 changes

- Explicit bot-to-object distance check.
- Adds `BOTQ:GO:RESULT` so the addon reports whether a loot window actually opened and how many slots were attempted.
- Pairs with addon v0.3, which exposes the playerbot loot bridge buttons and “Run Last Suggestion.”
