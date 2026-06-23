# mod-bot-quest-helper v0.1

No-CMake AzerothCore module.

## Purpose

Safe quest-log control for online playerbots/alts you are allowed to manage.

## Commands

```text
.botq
.botq bots
.botq target log
.botq target abandon <questId> confirm
.botq target abandon all confirm
.botq npc list
.botq npc accept <questId>
.botq npc turnin <questId> [rewardIndex]
```

## No-cheat rules

- Same-account only by default.
- NPC actions require a real targeted NPC.
- Bot must be near the NPC.
- Accept checks that the NPC actually starts the quest in `creature_queststarter`.
- Turn-in checks that the NPC actually ends the quest in `creature_questender`.
- Turn-in only rewards quests already complete on the bot.
- No magic quest completion.

## Install

Copy folder to:

```text
Z:\ac\modules\mod-bot-quest-helper
```

No `CMakeLists.txt` is included.
