// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * AzerothCore module: Bot Quest Helper
 *
 * Phase 0.2B:
 * - List online bot/alt quest logs
 * - Abandon one/all quests on a managed bot
 * - Target an NPC and list quests that NPC starts/ends for the remembered bot
 * - Accept eligible NPC quests for a bot
 * - Turn in already-complete bot quests to the targeted NPC
 * - Phase 2A loot-control bridge for playerbots:
 *   corpse/object collection setup, survey/get workflow helpers, and addon protocol lines
 *
 * BOTQ:* protocol lines are for the 3.3.5 addon.
 */

#include "Chat.h"
#include "ChatCommand.h"
#include "Config.h"
#include "Creature.h"
#include "DatabaseEnv.h"
#include "GameObject.h"
#include "Group.h"
#include "Log.h"
#include "ObjectAccessor.h"
#include "ObjectGuid.h"
#include "ObjectMgr.h"
#include "Opcodes.h"
#include "Player.h"
#include "QuestDef.h"
#include "ScriptMgr.h"
#include "SharedDefines.h"
#include "StringFormat.h"
#include "Unit.h"
#include "WorldPacket.h"
#include "WorldSession.h"
#include "RBAC.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <limits>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace Acore::ChatCommands;

namespace BotQuestHelper
{
    static bool g_enabled = true;
    static bool g_requireSameAccount = true;
    static bool g_gmBypass = true;
    static bool g_requireTargetIsBot = false;
    static float g_requiredNpcDistance = 8.0f;
    static uint32 g_defaultCollectDistance = 20;
    static float g_gameObjectLootDistance = 10.0f;

    static std::map<ObjectGuid::LowType, ObjectGuid> g_selectedBotByManager;

    static std::string Sanitize(std::string s)
    {
        for (char& c : s)
        {
            if (c == ':' || c == '\n' || c == '\r' || c == '\t')
                c = ' ';
        }

        while (s.find("  ") != std::string::npos)
            s.erase(s.find("  "), 1);

        return s;
    }

    static std::string ToLower(std::string s)
    {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        return s;
    }

    static std::vector<std::string> Tokenize(char const* args)
    {
        std::vector<std::string> out;
        if (!args)
            return out;

        std::istringstream iss(args);
        std::string tok;
        while (iss >> tok)
            out.push_back(tok);

        return out;
    }

    static bool TryParseUInt32(std::string const& s, uint32& out)
    {
        if (s.empty())
            return false;

        char* end = nullptr;
        unsigned long value = std::strtoul(s.c_str(), &end, 10);
        if (!end || *end != '\0' || value > std::numeric_limits<uint32>::max())
            return false;

        out = uint32(value);
        return true;
    }

    static void SendProtocol(ChatHandler* handler, std::string const& line)
    {
        if (handler)
            handler->SendSysMessage(line.c_str());
    }

    static void SendOk(ChatHandler* handler, std::string const& msg)
    {
        SendProtocol(handler, "BOTQ:OK:" + Sanitize(msg));
        if (handler)
            handler->SendSysMessage(("BotQuestHelper: " + msg).c_str());
    }

    static void SendError(ChatHandler* handler, std::string const& msg)
    {
        SendProtocol(handler, "BOTQ:ERR:" + Sanitize(msg));
        if (handler)
            handler->SendSysMessage(("BotQuestHelper error: " + msg).c_str());
    }

    static void LoadConfig()
    {
        g_enabled = sConfigMgr->GetOption<bool>("BotQuestHelper.Enable", true);
        g_requireSameAccount = sConfigMgr->GetOption<bool>("BotQuestHelper.RequireSameAccount", true);
        g_gmBypass = sConfigMgr->GetOption<bool>("BotQuestHelper.GMBypass", true);
        g_requireTargetIsBot = sConfigMgr->GetOption<bool>("BotQuestHelper.RequireTargetIsBot", false);
        g_requiredNpcDistance = sConfigMgr->GetOption<float>("BotQuestHelper.RequiredNpcDistance", 8.0f);
        g_defaultCollectDistance = sConfigMgr->GetOption<uint32>("BotQuestHelper.DefaultCollectDistance", 20);
        g_gameObjectLootDistance = sConfigMgr->GetOption<float>("BotQuestHelper.GameObjectLootDistance", 10.0f);

        if (g_defaultCollectDistance < 5)
            g_defaultCollectDistance = 5;
        if (g_defaultCollectDistance > 100)
            g_defaultCollectDistance = 100;

        if (g_requiredNpcDistance < 1.0f)
            g_requiredNpcDistance = 1.0f;
        if (g_requiredNpcDistance > 50.0f)
            g_requiredNpcDistance = 50.0f;

        if (g_gameObjectLootDistance < 1.0f)
            g_gameObjectLootDistance = 1.0f;
        if (g_gameObjectLootDistance > 50.0f)
            g_gameObjectLootDistance = 50.0f;
    }

    static bool CanManageTarget(Player* manager, Player* target, std::string& reason)
    {
        reason.clear();

        if (!manager || !target)
        {
            reason = "Missing manager or target.";
            return false;
        }

        if (manager == target)
        {
            reason = "Refusing to manage your own quest log through bot tools.";
            return false;
        }

        if (!target->GetSession())
        {
            reason = "Target has no active session.";
            return false;
        }

        if (g_requireTargetIsBot && !target->GetSession()->IsHeadless())
        {
            reason = "Target is not marked as a bot.";
            return false;
        }

        if (g_requireSameAccount && manager->GetSession() && target->GetSession())
        {
            uint32 managerAccount = manager->GetSession()->GetAccountId();
            uint32 targetAccount = target->GetSession()->GetAccountId();

            bool bypass = g_gmBypass && manager->GetSession()->GetSecurity() > SEC_PLAYER;
            if (!bypass && managerAccount != targetAccount)
            {
                reason = "Target is not on your account.";
                return false;
            }
        }

        return true;
    }

    static void RememberSelectedBot(Player* manager, Player* target)
    {
        if (!manager || !target)
            return;

        g_selectedBotByManager[manager->GetGUID().GetCounter()] = target->GetGUID();
    }

    static Player* GetRememberedBot(Player* manager)
    {
        if (!manager)
            return nullptr;

        auto itr = g_selectedBotByManager.find(manager->GetGUID().GetCounter());
        if (itr == g_selectedBotByManager.end() || itr->second.IsEmpty())
            return nullptr;

        Player* bot = ObjectAccessor::FindPlayer(itr->second);
        if (!bot || !bot->IsInWorld())
            return nullptr;

        return bot;
    }

    static Player* GetSelectedOrRememberedBot(ChatHandler* handler, Player* manager)
    {
        if (!handler || !manager)
            return nullptr;

        Unit* selected = manager->GetSelectedUnit();
        if (selected)
        {
            if (Player* selectedPlayer = selected->ToPlayer())
            {
                RememberSelectedBot(manager, selectedPlayer);
                return selectedPlayer;
            }
        }

        return GetRememberedBot(manager);
    }

    static Creature* GetSelectedNpc(Player* manager)
    {
        if (!manager)
            return nullptr;

        Unit* selected = manager->GetSelectedUnit();
        if (!selected)
            return nullptr;

        return selected->ToCreature();
    }

    static bool NpcDistanceOk(Player* bot, Creature* npc)
    {
        return bot && npc && bot->IsInWorld() && npc->IsInWorld() && bot->IsWithinDistInMap(npc, g_requiredNpcDistance);
    }

    static std::string QuestTitle(uint32 questId)
    {
        Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
        if (!quest)
            return Acore::StringFormat("Quest {}", questId);

        return Sanitize(quest->GetTitle());
    }

    static void SendUsage(ChatHandler* handler)
    {
        SendProtocol(handler, "BOTQ:USAGE:.botq bots | target log | target abandon <questId> confirm | target abandon all confirm | npc list | npc accept <questId> | npc turnin <questId> [rewardIndex] | loot help | loot setup [distance] | loot survey | loot corpse [distance] | loot objects [distance] | loot all [distance] | loot target [distance]");

        if (!handler)
            return;

        handler->SendSysMessage("Bot Quest Helper commands:");
        handler->SendSysMessage(".botq bots");
        handler->SendSysMessage(".botq target log");
        handler->SendSysMessage(".botq target abandon <questId> confirm");
        handler->SendSysMessage(".botq target abandon all confirm");
        handler->SendSysMessage(".botq npc list");
        handler->SendSysMessage(".botq npc accept <questId>");
        handler->SendSysMessage(".botq npc turnin <questId> [rewardIndex]");
        handler->SendSysMessage(".botq loot help");
        handler->SendSysMessage(".botq loot setup [distance]");
        handler->SendSysMessage(".botq loot survey");
        handler->SendSysMessage(".botq loot corpse [distance]");
        handler->SendSysMessage(".botq loot objects [distance]");
        handler->SendSysMessage(".botq loot all [distance]");
        handler->SendSysMessage(".botq loot target [distance]");
        handler->SendSysMessage(".botq go info [guidLow]      - show nearest/specified gameobject info");
        handler->SendSysMessage(".botq go use [guidLow]       - make remembered bot use nearest/specified gameobject");
        handler->SendSysMessage(".botq go loot [guidLow]      - use nearest/specified gameobject and autoloot normal loot slots");
    }

    static void ListBots(ChatHandler* handler, Player* manager)
    {
        if (!handler || !manager)
            return;

        SendProtocol(handler, "BOTQ:BOTS:BEGIN");

        Group* group = manager->GetGroup();
        if (!group)
        {
            SendProtocol(handler, "BOTQ:BOTS:END");
            SendError(handler, "You are not in a group.");
            return;
        }

        for (GroupReference* itr = group->GetFirstMember(); itr != nullptr; itr = itr->next())
        {
            Player* member = itr->GetSource();
            if (!member || member == manager)
                continue;

            std::string reason;
            bool manageable = CanManageTarget(manager, member, reason);
            SendProtocol(handler, Acore::StringFormat("BOTQ:BOT:{}:{}:{}:{}",
                Sanitize(member->GetName()),
                uint32(member->GetGUID().GetCounter()),
                uint32(member->GetLevel()),
                manageable ? 1 : 0));
        }

        SendProtocol(handler, "BOTQ:BOTS:END");
    }

    static void SendQuestLog(ChatHandler* handler, Player* manager, Player* target)
    {
        if (!handler || !manager || !target)
            return;

        std::string reason;
        if (!CanManageTarget(manager, target, reason))
        {
            SendError(handler, reason);
            return;
        }

        RememberSelectedBot(manager, target);

        SendProtocol(handler, Acore::StringFormat("BOTQ:LOG:BEGIN:{}", Sanitize(target->GetName())));

        for (uint16 slot = 0; slot < MAX_QUEST_LOG_SIZE; ++slot)
        {
            uint32 questId = target->GetQuestSlotQuestId(slot);
            if (!questId)
                continue;

            Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
            uint32 status = uint32(target->GetQuestStatus(questId));
            uint32 level = quest ? quest->GetQuestLevel() : 0;

            SendProtocol(handler, Acore::StringFormat("BOTQ:LOG:QUEST:{}:{}:{}:{}:{}:{}",
                Sanitize(target->GetName()),
                uint32(slot),
                questId,
                status,
                level,
                QuestTitle(questId)));
        }

        SendProtocol(handler, Acore::StringFormat("BOTQ:LOG:END:{}", Sanitize(target->GetName())));
    }

    static bool AbandonQuestById(ChatHandler* handler, Player* manager, Player* target, uint32 questId)
    {
        if (!handler || !manager || !target || !questId)
            return false;

        std::string reason;
        if (!CanManageTarget(manager, target, reason))
        {
            SendError(handler, reason);
            return false;
        }

        for (uint16 slot = 0; slot < MAX_QUEST_LOG_SIZE; ++slot)
        {
            if (target->GetQuestSlotQuestId(slot) != questId)
                continue;

            target->TakeQuestSourceItem(questId, false);
            target->SetQuestSlot(slot, 0);
            target->RemoveActiveQuest(questId);

            SendProtocol(handler, Acore::StringFormat("BOTQ:ABANDON:{}:{}:{}", Sanitize(target->GetName()), questId, QuestTitle(questId)));
            return true;
        }

        SendError(handler, Acore::StringFormat("{} does not have quest {} in the log.", Sanitize(target->GetName()), questId));
        return false;
    }

    static bool HandleAbandonOne(ChatHandler* handler, Player* manager, uint32 questId, bool confirm)
    {
        Player* target = GetSelectedOrRememberedBot(handler, manager);
        if (!target)
        {
            SendError(handler, "Target or scan an online playerbot/alt first.");
            return true;
        }

        if (!confirm)
        {
            SendError(handler, "Abandon requires confirm.");
            return true;
        }

        if (AbandonQuestById(handler, manager, target, questId))
        {
            SendOk(handler, Acore::StringFormat("{} abandoned quest {}.", Sanitize(target->GetName()), questId));
            SendQuestLog(handler, manager, target);
        }

        return true;
    }

    static bool HandleAbandonAll(ChatHandler* handler, Player* manager, bool confirm)
    {
        Player* target = GetSelectedOrRememberedBot(handler, manager);
        if (!target)
        {
            SendError(handler, "Target or scan an online playerbot/alt first.");
            return true;
        }

        if (!confirm)
        {
            SendError(handler, "Abandon all requires confirm.");
            return true;
        }

        std::vector<uint32> quests;
        for (uint16 slot = 0; slot < MAX_QUEST_LOG_SIZE; ++slot)
        {
            uint32 questId = target->GetQuestSlotQuestId(slot);
            if (questId)
                quests.push_back(questId);
        }

        uint32 removed = 0;
        for (uint32 questId : quests)
            if (AbandonQuestById(handler, manager, target, questId))
                ++removed;

        SendOk(handler, Acore::StringFormat("{} abandoned {} quest(s).", Sanitize(target->GetName()), removed));
        SendQuestLog(handler, manager, target);
        return true;
    }

    static bool NpcStartsQuest(Creature* npc, uint32 questId)
    {
        if (!npc || !questId)
            return false;

        QueryResult result = WorldDatabase.Query("SELECT 1 FROM `creature_queststarter` WHERE `id` = {} AND `quest` = {} LIMIT 1", npc->GetEntry(), questId);
        return bool(result);
    }

    static bool NpcEndsQuest(Creature* npc, uint32 questId)
    {
        if (!npc || !questId)
            return false;

        QueryResult result = WorldDatabase.Query("SELECT 1 FROM `creature_questender` WHERE `id` = {} AND `quest` = {} LIMIT 1", npc->GetEntry(), questId);
        return bool(result);
    }

    static void ListNpcQuests(ChatHandler* handler, Player* manager, Player* bot, Creature* npc)
    {
        if (!handler || !manager || !bot || !npc)
            return;

        std::string reason;
        if (!CanManageTarget(manager, bot, reason))
        {
            SendError(handler, reason);
            return;
        }

        if (!NpcDistanceOk(bot, npc))
        {
            SendError(handler, Acore::StringFormat("{} is too far from NPC {}.", Sanitize(bot->GetName()), Sanitize(npc->GetName())));
            return;
        }

        SendProtocol(handler, Acore::StringFormat("BOTQ:NPC:BEGIN:{}:{}:{}", Sanitize(npc->GetName()), uint32(npc->GetEntry()), Sanitize(bot->GetName())));

        if (QueryResult result = WorldDatabase.Query("SELECT `quest` FROM `creature_queststarter` WHERE `id` = {}", npc->GetEntry()))
        {
            do
            {
                Field* fields = result->Fetch();
                uint32 questId = fields[0].Get<uint32>();
                Quest const* quest = sObjectMgr->GetQuestTemplate(questId);

                uint32 canTake = 0;
                if (quest && bot->CanTakeQuest(quest, false) && bot->CanAddQuest(quest, false))
                    canTake = 1;

                uint32 status = uint32(bot->GetQuestStatus(questId));

                SendProtocol(handler, Acore::StringFormat("BOTQ:NPC:START:{}:{}:{}:{}:{}",
                    Sanitize(npc->GetName()),
                    questId,
                    canTake,
                    status,
                    QuestTitle(questId)));
            }
            while (result->NextRow());
        }

        if (QueryResult result = WorldDatabase.Query("SELECT `quest` FROM `creature_questender` WHERE `id` = {}", npc->GetEntry()))
        {
            do
            {
                Field* fields = result->Fetch();
                uint32 questId = fields[0].Get<uint32>();
                Quest const* quest = sObjectMgr->GetQuestTemplate(questId);

                uint32 canReward = 0;
                if (quest && bot->GetQuestStatus(questId) == QUEST_STATUS_COMPLETE && bot->CanRewardQuest(quest, false))
                    canReward = 1;

                uint32 status = uint32(bot->GetQuestStatus(questId));

                SendProtocol(handler, Acore::StringFormat("BOTQ:NPC:ENDR:{}:{}:{}:{}:{}",
                    Sanitize(npc->GetName()),
                    questId,
                    canReward,
                    status,
                    QuestTitle(questId)));
            }
            while (result->NextRow());
        }

        SendProtocol(handler, Acore::StringFormat("BOTQ:NPC:END:{}:{}:{}", Sanitize(npc->GetName()), uint32(npc->GetEntry()), Sanitize(bot->GetName())));
    }

    static bool HandleNpcList(ChatHandler* handler, Player* manager)
    {
        Player* bot = GetRememberedBot(manager);
        if (!bot)
            bot = GetSelectedOrRememberedBot(handler, manager);

        if (!bot)
        {
            SendError(handler, "Scan/target a bot first.");
            return true;
        }

        Creature* npc = GetSelectedNpc(manager);
        if (!npc)
        {
            SendError(handler, "Target a quest NPC first.");
            return true;
        }

        ListNpcQuests(handler, manager, bot, npc);
        return true;
    }

    static bool HandleNpcAccept(ChatHandler* handler, Player* manager, uint32 questId)
    {
        Player* bot = GetRememberedBot(manager);
        if (!bot)
            bot = GetSelectedOrRememberedBot(handler, manager);

        Creature* npc = GetSelectedNpc(manager);

        if (!bot)
        {
            SendError(handler, "Scan/target a bot first.");
            return true;
        }

        if (!npc)
        {
            SendError(handler, "Target a quest NPC first.");
            return true;
        }

        std::string reason;
        if (!CanManageTarget(manager, bot, reason))
        {
            SendError(handler, reason);
            return true;
        }

        if (!NpcDistanceOk(bot, npc))
        {
            SendError(handler, Acore::StringFormat("{} is too far from NPC {}.", Sanitize(bot->GetName()), Sanitize(npc->GetName())));
            return true;
        }

        if (!NpcStartsQuest(npc, questId))
        {
            SendError(handler, Acore::StringFormat("NPC {} does not start quest {}.", Sanitize(npc->GetName()), questId));
            return true;
        }

        Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
        if (!quest)
        {
            SendError(handler, "Quest template not found.");
            return true;
        }

        if (!bot->CanTakeQuest(quest, false) || !bot->CanAddQuest(quest, false))
        {
            SendError(handler, Acore::StringFormat("{} cannot accept quest {}.", Sanitize(bot->GetName()), questId));
            return true;
        }

        bot->AddQuest(quest, npc);

        SendProtocol(handler, Acore::StringFormat("BOTQ:ACCEPT:{}:{}:{}", Sanitize(bot->GetName()), questId, QuestTitle(questId)));
        SendOk(handler, Acore::StringFormat("{} accepted quest {} from {}.", Sanitize(bot->GetName()), questId, Sanitize(npc->GetName())));
        SendQuestLog(handler, manager, bot);
        return true;
    }


    static uint32 NormalizeCollectDistance(uint32 distance)
    {
        if (!distance)
            distance = g_defaultCollectDistance;

        if (distance < 5)
            distance = 5;
        if (distance > 100)
            distance = 100;

        return distance;
    }

    static Player* GetLootBot(ChatHandler* handler, Player* manager)
    {
        Player* bot = GetRememberedBot(manager);
        if (!bot)
            bot = GetSelectedOrRememberedBot(handler, manager);

        return bot;
    }

    static bool EnsureLootBot(ChatHandler* handler, Player* manager, Player*& bot)
    {
        bot = GetLootBot(handler, manager);
        if (!bot)
        {
            SendError(handler, "Scan/target a bot first. Use .botq bots or target the bot and use .botq target log.");
            return false;
        }

        std::string reason;
        if (!CanManageTarget(manager, bot, reason))
        {
            SendError(handler, reason);
            return false;
        }

        return true;
    }

    static void SendPlayerbotCommandSuggestion(ChatHandler* handler, Player* bot, std::string const& botCommand)
    {
        if (!handler || !bot)
            return;

        std::string whisperCommand = Acore::StringFormat("/t {} {}", Sanitize(bot->GetName()), botCommand);
        SendProtocol(handler, "BOTQ:LOOT:COMMAND:" + Sanitize(whisperCommand));
        handler->SendSysMessage(("BotQuestHelper suggested playerbot command: " + whisperCommand).c_str());
    }

    static void SendPartyCommandSuggestion(ChatHandler* handler, std::string const& partyCommand)
    {
        if (!handler)
            return;

        std::string chatCommand = "/p " + partyCommand;
        SendProtocol(handler, "BOTQ:LOOT:PARTYCOMMAND:" + Sanitize(chatCommand));
        handler->SendSysMessage(("BotQuestHelper suggested party command: " + chatCommand).c_str());
    }

    static bool HandleLootHelp(ChatHandler* handler)
    {
        if (!handler)
            return false;

        SendProtocol(handler, "BOTQ:LOOT:HELP:BEGIN");
        SendProtocol(handler, "BOTQ:LOOT:HELP:.botq loot setup [distance]");
        SendProtocol(handler, "BOTQ:LOOT:HELP:.botq loot survey");
        SendProtocol(handler, "BOTQ:LOOT:HELP:.botq loot corpse [distance]");
        SendProtocol(handler, "BOTQ:LOOT:HELP:.botq loot objects [distance]");
        SendProtocol(handler, "BOTQ:LOOT:HELP:.botq loot all [distance]");
        SendProtocol(handler, "BOTQ:LOOT:HELP:.botq loot target [distance]");
        SendProtocol(handler, "BOTQ:LOOT:HELP:END");

        handler->SendSysMessage("Bot Quest Helper loot bridge:");
        handler->SendSysMessage(".botq loot setup [distance]  - suggests collect loot quest objects distance:N for the remembered bot");
        handler->SendSysMessage(".botq loot survey            - suggests survey for gameobjects");
        handler->SendSysMessage(".botq loot corpse [distance] - suggests corpse loot/quest/profession collection");
        handler->SendSysMessage(".botq loot objects [distance]- suggests object collection");
        handler->SendSysMessage(".botq loot all [distance]    - suggests corpse + object collection");
        handler->SendSysMessage(".botq loot target [distance] - if you target a dead creature, reports it and suggests corpse collection");
        handler->SendSysMessage("Phase 2A uses playerbot collect/survey/get commands instead of unsafe direct item injection.");
        return true;
    }

    static bool HandleLootSetup(ChatHandler* handler, Player* manager, uint32 distance)
    {
        Player* bot = nullptr;
        if (!EnsureLootBot(handler, manager, bot))
            return true;

        distance = NormalizeCollectDistance(distance);
        SendProtocol(handler, Acore::StringFormat("BOTQ:LOOT:SETUP:{}:{}", Sanitize(bot->GetName()), distance));
        SendPlayerbotCommandSuggestion(handler, bot, Acore::StringFormat("collect loot quest objects distance:{}", distance));
        SendOk(handler, Acore::StringFormat("Loot collection suggestion prepared for {} at distance {}.", Sanitize(bot->GetName()), distance));
        return true;
    }

    static bool HandleLootSurvey(ChatHandler* handler, Player* manager)
    {
        Player* bot = nullptr;
        if (!EnsureLootBot(handler, manager, bot))
            return true;

        SendProtocol(handler, Acore::StringFormat("BOTQ:LOOT:SURVEY:{}", Sanitize(bot->GetName())));
        SendPlayerbotCommandSuggestion(handler, bot, "survey");
        SendPartyCommandSuggestion(handler, "survey");
        SendOk(handler, Acore::StringFormat("Survey suggestion prepared for {}. Use the generated gameobject links with find/get.", Sanitize(bot->GetName())));
        return true;
    }

    static bool HandleLootCorpse(ChatHandler* handler, Player* manager, uint32 distance)
    {
        Player* bot = nullptr;
        if (!EnsureLootBot(handler, manager, bot))
            return true;

        distance = NormalizeCollectDistance(distance);
        SendProtocol(handler, Acore::StringFormat("BOTQ:LOOT:CORPSE:{}:{}", Sanitize(bot->GetName()), distance));
        SendPlayerbotCommandSuggestion(handler, bot, Acore::StringFormat("collect loot quest profession distance:{}", distance));
        SendOk(handler, Acore::StringFormat("Corpse loot suggestion prepared for {} at distance {}.", Sanitize(bot->GetName()), distance));
        return true;
    }

    static bool HandleLootObjects(ChatHandler* handler, Player* manager, uint32 distance)
    {
        Player* bot = nullptr;
        if (!EnsureLootBot(handler, manager, bot))
            return true;

        distance = NormalizeCollectDistance(distance);
        SendProtocol(handler, Acore::StringFormat("BOTQ:LOOT:OBJECTS:{}:{}", Sanitize(bot->GetName()), distance));
        SendPlayerbotCommandSuggestion(handler, bot, Acore::StringFormat("collect objects distance:{}", distance));
        SendPlayerbotCommandSuggestion(handler, bot, "survey");
        SendOk(handler, Acore::StringFormat("Object collection + survey suggestions prepared for {} at distance {}.", Sanitize(bot->GetName()), distance));
        return true;
    }

    static bool HandleLootAll(ChatHandler* handler, Player* manager, uint32 distance)
    {
        Player* bot = nullptr;
        if (!EnsureLootBot(handler, manager, bot))
            return true;

        distance = NormalizeCollectDistance(distance);
        SendProtocol(handler, Acore::StringFormat("BOTQ:LOOT:ALL:{}:{}", Sanitize(bot->GetName()), distance));
        SendPlayerbotCommandSuggestion(handler, bot, Acore::StringFormat("collect loot quest profession objects distance:{}", distance));
        SendPlayerbotCommandSuggestion(handler, bot, "survey");
        SendOk(handler, Acore::StringFormat("Full loot/object collection suggestions prepared for {} at distance {}.", Sanitize(bot->GetName()), distance));
        return true;
    }

    static bool HandleLootTarget(ChatHandler* handler, Player* manager, uint32 distance)
    {
        Player* bot = nullptr;
        if (!EnsureLootBot(handler, manager, bot))
            return true;

        Unit* selected = manager ? manager->GetSelectedUnit() : nullptr;
        Creature* creature = selected ? selected->ToCreature() : nullptr;
        if (!creature)
        {
            SendError(handler, "Target a dead lootable creature corpse first. Gameobject targets are handled by playerbot survey/get links in Phase 2A.");
            return true;
        }

        if (creature->IsAlive())
        {
            SendError(handler, Acore::StringFormat("{} is alive; target a corpse.", Sanitize(creature->GetName())));
            return true;
        }

        distance = NormalizeCollectDistance(distance);
        SendProtocol(handler, Acore::StringFormat("BOTQ:LOOT:TARGET:CORPSE:{}:{}:{}:{}", Sanitize(bot->GetName()), Sanitize(creature->GetName()), uint32(creature->GetEntry()), distance));
        SendPlayerbotCommandSuggestion(handler, bot, Acore::StringFormat("collect loot quest profession distance:{}", distance));
        SendOk(handler, Acore::StringFormat("Target corpse {} noted. Collection suggestion prepared for {}.", Sanitize(creature->GetName()), Sanitize(bot->GetName())));
        return true;
    }

    static bool TryExtractGameObjectLowGuid(std::string const& token, ObjectGuid::LowType& out)
    {
        out = 0;
        if (token.empty())
            return false;

        std::string raw = token;
        std::size_t linkPos = raw.find("Hgameobject:");
        if (linkPos != std::string::npos)
        {
            std::size_t start = linkPos + std::string("Hgameobject:").size();
            std::size_t end = raw.find_first_of(":|] ", start);
            raw = raw.substr(start, end == std::string::npos ? std::string::npos : end - start);
        }

        uint32 low = 0;
        if (!TryParseUInt32(raw, low) || !low)
            return false;

        out = ObjectGuid::LowType(low);
        return true;
    }

    static GameObject* GetGameObjectByArgOrNearest(ChatHandler* handler, Player* manager, std::vector<std::string> const& tokens, std::size_t argIndex)
    {
        if (!handler || !manager)
            return nullptr;

        if (tokens.size() > argIndex)
        {
            ObjectGuid::LowType lowGuid = 0;
            if (TryExtractGameObjectLowGuid(tokens[argIndex], lowGuid))
                return handler->GetObjectFromPlayerMapByDbGuid(lowGuid);
        }

        return handler->GetNearbyGameObject();
    }

    static void SendGameObjectInfo(ChatHandler* handler, Player* manager, Player* bot, GameObject* go)
    {
        if (!handler || !manager || !go)
            return;

        float managerDist = manager->GetDistance(go);
        float botDist = bot ? bot->GetDistance(go) : 0.0f;

        SendProtocol(handler, Acore::StringFormat("BOTQ:GO:INFO:{}:{}:{}:{}:{:.2f}:{:.2f}",
            Sanitize(go->GetName()),
            uint32(go->GetEntry()),
            uint32(go->GetSpawnId()),
            uint32(go->GetGoType()),
            managerDist,
            botDist));

        handler->SendSysMessage(Acore::StringFormat("GameObject: {} | entry {} | spawn/guid {} | type {} | you {:.1f} yd | bot {:.1f} yd",
            Sanitize(go->GetName()),
            uint32(go->GetEntry()),
            uint32(go->GetSpawnId()),
            uint32(go->GetGoType()),
            managerDist,
            botDist).c_str());

        handler->SendSysMessage(Acore::StringFormat("Link/command key: .botq go loot {}", uint32(go->GetSpawnId())).c_str());
    }

    static bool EnsureGameObjectReadyForBot(ChatHandler* handler, Player* bot, GameObject* go)
    {
        if (!bot)
        {
            SendError(handler, "Scan/target a bot first. Use .botq bots or target the bot and use .botq target log.");
            return false;
        }

        if (!go || !go->IsInWorld())
        {
            SendError(handler, "No loaded gameobject found. Stand near it, or pass a loaded spawn/guid from .gobject near / BOTQ:GO:INFO.");
            return false;
        }

        if (!bot->IsInWorld() || bot->GetMap() != go->GetMap())
        {
            SendError(handler, "Remembered bot is not on the same map as the gameobject.");
            return false;
        }

        float botDistance = bot->GetDistance(go);
        if (botDistance > g_gameObjectLootDistance)
        {
            SendError(handler, Acore::StringFormat("{} is {:.1f} yd from {}. Move closer; BotQuestHelper.GameObjectLootDistance is {:.1f}.",
                Sanitize(bot->GetName()), botDistance, Sanitize(go->GetName()), g_gameObjectLootDistance));
            return false;
        }

        return true;
    }

    static uint32 AutoLootCurrentGameObjectLoot(ChatHandler* handler, Player* bot, GameObject* go)
    {
        if (!handler || !bot || !bot->GetSession() || !go)
            return 0;

        ObjectGuid lootGuid = bot->GetLootGUID();
        if (!lootGuid || lootGuid != go->GetGUID())
        {
            SendProtocol(handler, Acore::StringFormat("BOTQ:GO:AUTOLOOT:NO_OPEN_LOOT:{}:{}", Sanitize(bot->GetName()), Sanitize(go->GetName())));
            return 0;
        }

        Loot* loot = &go->loot;

        WorldPacket moneyPacket(CMSG_LOOT_MONEY, 0);
        bot->GetSession()->HandleLootMoneyOpcode(moneyPacket);

        uint32 maxSlot = loot->GetMaxSlotInLootFor(bot);
        uint32 attempted = 0;

        for (uint32 slot = 0; slot < maxSlot && slot < uint32(MAX_NR_LOOT_ITEMS + MAX_NR_QUEST_ITEMS); ++slot)
        {
            WorldPacket itemPacket(CMSG_AUTOSTORE_LOOT_ITEM, 1);
            itemPacket << uint8(slot);
            bot->GetSession()->HandleAutostoreLootItemOpcode(itemPacket);
            ++attempted;
        }

        ObjectGuid releaseGuid = bot->GetLootGUID();
        if (releaseGuid)
        {
            WorldPacket releasePacket(CMSG_LOOT_RELEASE, 8);
            releasePacket << releaseGuid;
            bot->GetSession()->HandleLootReleaseOpcode(releasePacket);
        }

        return attempted;
    }

    static bool HandleGameObjectInfo(ChatHandler* handler, Player* manager, std::vector<std::string> const& tokens, std::size_t argIndex)
    {
        Player* bot = GetLootBot(handler, manager);
        GameObject* go = GetGameObjectByArgOrNearest(handler, manager, tokens, argIndex);

        if (!go)
        {
            SendError(handler, "No nearby/loaded gameobject found. Stand beside it or pass its spawn/guid low.");
            return true;
        }

        SendGameObjectInfo(handler, manager, bot, go);
        return true;
    }

    static bool HandleGameObjectUse(ChatHandler* handler, Player* manager, std::vector<std::string> const& tokens, std::size_t argIndex, bool autoloot)
    {
        Player* bot = nullptr;
        if (!EnsureLootBot(handler, manager, bot))
            return true;

        GameObject* go = GetGameObjectByArgOrNearest(handler, manager, tokens, argIndex);
        if (!EnsureGameObjectReadyForBot(handler, bot, go))
            return true;

        SendGameObjectInfo(handler, manager, bot, go);

        SendProtocol(handler, Acore::StringFormat("BOTQ:GO:USE:{}:{}:{}:{}",
            Sanitize(bot->GetName()), Sanitize(go->GetName()), uint32(go->GetEntry()), uint32(go->GetSpawnId())));

        go->Use(bot);

        bool lootOpened = bot->GetLootGUID() && bot->GetLootGUID() == go->GetGUID();
        uint32 attemptedSlots = 0;
        if (autoloot)
            attemptedSlots = AutoLootCurrentGameObjectLoot(handler, bot, go);

        SendProtocol(handler, Acore::StringFormat("BOTQ:GO:RESULT:{}:{}:{}:{}:{}",
            Sanitize(bot->GetName()),
            Sanitize(go->GetName()),
            uint32(go->GetEntry()),
            lootOpened ? 1 : 0,
            attemptedSlots));

        SendOk(handler, Acore::StringFormat("{} used gameobject {}{}{}.",
            Sanitize(bot->GetName()),
            Sanitize(go->GetName()),
            autoloot ? Acore::StringFormat("; autoloot attempted {} slot(s)", attemptedSlots) : "",
            (!lootOpened && autoloot) ? " but no loot window opened" : ""));

        SendQuestLog(handler, manager, bot);
        return true;
    }

    static bool HandleNpcTurnIn(ChatHandler* handler, Player* manager, uint32 questId, uint32 rewardIndex)
    {
        Player* bot = GetRememberedBot(manager);
        if (!bot)
            bot = GetSelectedOrRememberedBot(handler, manager);

        Creature* npc = GetSelectedNpc(manager);

        if (!bot)
        {
            SendError(handler, "Scan/target a bot first.");
            return true;
        }

        if (!npc)
        {
            SendError(handler, "Target a quest NPC first.");
            return true;
        }

        std::string reason;
        if (!CanManageTarget(manager, bot, reason))
        {
            SendError(handler, reason);
            return true;
        }

        if (!NpcDistanceOk(bot, npc))
        {
            SendError(handler, Acore::StringFormat("{} is too far from NPC {}.", Sanitize(bot->GetName()), Sanitize(npc->GetName())));
            return true;
        }

        if (!NpcEndsQuest(npc, questId))
        {
            SendError(handler, Acore::StringFormat("NPC {} does not end quest {}.", Sanitize(npc->GetName()), questId));
            return true;
        }

        Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
        if (!quest)
        {
            SendError(handler, "Quest template not found.");
            return true;
        }

        if (bot->GetQuestStatus(questId) != QUEST_STATUS_COMPLETE)
        {
            SendError(handler, Acore::StringFormat("{} has not completed quest {}.", Sanitize(bot->GetName()), questId));
            return true;
        }

        if (!bot->CanRewardQuest(quest, false))
        {
            SendError(handler, Acore::StringFormat("{} cannot be rewarded for quest {} yet.", Sanitize(bot->GetName()), questId));
            return true;
        }

        bot->RewardQuest(quest, rewardIndex, npc, false);

        SendProtocol(handler, Acore::StringFormat("BOTQ:TURNIN:{}:{}:{}", Sanitize(bot->GetName()), questId, QuestTitle(questId)));
        SendOk(handler, Acore::StringFormat("{} turned in quest {} to {}.", Sanitize(bot->GetName()), questId, Sanitize(npc->GetName())));
        SendQuestLog(handler, manager, bot);
        return true;
    }
}

class mod_bot_quest_helper_commandscript : public CommandScript
{
public:
    mod_bot_quest_helper_commandscript() : CommandScript("mod_bot_quest_helper_commandscript") {}

    std::vector<Acore::ChatCommands::ChatCommandBuilder> GetCommands() const override
    {
        using namespace Acore::ChatCommands;

        static std::vector<ChatCommandBuilder> commandTable =
        {
            // Keep SEC_PLAYER here for broad AzerothCore compatibility.
            // SQL below provides help text; command availability can be restricted later with RBAC if desired.
            { "botq", HandleBotQCommand, SEC_PLAYER, Console::No }
        };

        return commandTable;
    }

private:
    static bool HandleBotQCommand(ChatHandler* handler, char const* args)
    {
        Player* manager = handler && handler->GetSession() ? handler->GetSession()->GetPlayer() : nullptr;
        if (!manager)
            return false;

        if (!BotQuestHelper::g_enabled)
        {
            BotQuestHelper::SendError(handler, "Bot Quest Helper is disabled.");
            return true;
        }

        std::vector<std::string> tokens = BotQuestHelper::Tokenize(args);
        if (tokens.empty() || BotQuestHelper::ToLower(tokens[0]) == "help")
        {
            BotQuestHelper::SendUsage(handler);
            return true;
        }

        std::string command = BotQuestHelper::ToLower(tokens[0]);

        if (command == "bots")
        {
            BotQuestHelper::ListBots(handler, manager);
            return true;
        }

        if (command == "target")
        {
            if (tokens.size() >= 2 && BotQuestHelper::ToLower(tokens[1]) == "log")
            {
                Player* target = BotQuestHelper::GetSelectedOrRememberedBot(handler, manager);
                if (!target)
                {
                    BotQuestHelper::SendError(handler, "Target or scan an online playerbot/alt first.");
                    return true;
                }

                BotQuestHelper::SendQuestLog(handler, manager, target);
                return true;
            }

            if (tokens.size() >= 4 && BotQuestHelper::ToLower(tokens[1]) == "abandon" && BotQuestHelper::ToLower(tokens[2]) == "all")
            {
                bool confirm = BotQuestHelper::ToLower(tokens[3]) == "confirm";
                return BotQuestHelper::HandleAbandonAll(handler, manager, confirm);
            }

            if (tokens.size() >= 4 && BotQuestHelper::ToLower(tokens[1]) == "abandon")
            {
                uint32 questId = 0;
                if (!BotQuestHelper::TryParseUInt32(tokens[2], questId) || !questId)
                {
                    BotQuestHelper::SendError(handler, "Usage: .botq target abandon <questId> confirm");
                    return true;
                }

                bool confirm = BotQuestHelper::ToLower(tokens[3]) == "confirm";
                return BotQuestHelper::HandleAbandonOne(handler, manager, questId, confirm);
            }

            BotQuestHelper::SendUsage(handler);
            return true;
        }


        if (command == "loot")
        {
            if (tokens.size() < 2 || BotQuestHelper::ToLower(tokens[1]) == "help")
                return BotQuestHelper::HandleLootHelp(handler);

            std::string sub = BotQuestHelper::ToLower(tokens[1]);
            uint32 distance = 0;
            if (tokens.size() >= 3)
                BotQuestHelper::TryParseUInt32(tokens[2], distance);

            if (sub == "setup")
                return BotQuestHelper::HandleLootSetup(handler, manager, distance);

            if (sub == "survey")
                return BotQuestHelper::HandleLootSurvey(handler, manager);

            if (sub == "corpse" || sub == "corpses")
                return BotQuestHelper::HandleLootCorpse(handler, manager, distance);

            if (sub == "object" || sub == "objects")
                return BotQuestHelper::HandleLootObjects(handler, manager, distance);

            if (sub == "all")
                return BotQuestHelper::HandleLootAll(handler, manager, distance);

            if (sub == "target")
                return BotQuestHelper::HandleLootTarget(handler, manager, distance);

            BotQuestHelper::SendUsage(handler);
            return true;
        }

        if (command == "go" || command == "gobject" || command == "object")
        {
            if (tokens.size() < 2 || BotQuestHelper::ToLower(tokens[1]) == "help")
            {
                handler->SendSysMessage("Bot Quest Helper gameobject commands:");
                handler->SendSysMessage(".botq go info [guidLow]  - show nearest/specified loaded gameobject");
                handler->SendSysMessage(".botq go use [guidLow]   - remembered bot uses nearest/specified gameobject");
                handler->SendSysMessage(".botq go loot [guidLow]  - remembered bot uses nearest/specified gameobject and autoloots open loot");
                handler->SendSysMessage("Tip: no guid means nearest loaded gameobject to you. You can pass the spawn/guid shown by .botq go info.");
                return true;
            }

            std::string sub = BotQuestHelper::ToLower(tokens[1]);

            if (sub == "info" || sub == "near" || sub == "nearest")
                return BotQuestHelper::HandleGameObjectInfo(handler, manager, tokens, 2);

            if (sub == "use" || sub == "open" || sub == "click")
                return BotQuestHelper::HandleGameObjectUse(handler, manager, tokens, 2, false);

            if (sub == "loot" || sub == "autoloot")
                return BotQuestHelper::HandleGameObjectUse(handler, manager, tokens, 2, true);

            BotQuestHelper::SendUsage(handler);
            return true;
        }

        if (command == "npc")
        {
            if (tokens.size() >= 2 && BotQuestHelper::ToLower(tokens[1]) == "list")
                return BotQuestHelper::HandleNpcList(handler, manager);

            if (tokens.size() >= 3 && BotQuestHelper::ToLower(tokens[1]) == "accept")
            {
                uint32 questId = 0;
                if (!BotQuestHelper::TryParseUInt32(tokens[2], questId) || !questId)
                {
                    BotQuestHelper::SendError(handler, "Usage: .botq npc accept <questId>");
                    return true;
                }

                return BotQuestHelper::HandleNpcAccept(handler, manager, questId);
            }

            if (tokens.size() >= 3 && BotQuestHelper::ToLower(tokens[1]) == "turnin")
            {
                uint32 questId = 0;
                if (!BotQuestHelper::TryParseUInt32(tokens[2], questId) || !questId)
                {
                    BotQuestHelper::SendError(handler, "Usage: .botq npc turnin <questId> [rewardIndex]");
                    return true;
                }

                uint32 rewardIndex = 0;
                if (tokens.size() >= 4)
                    BotQuestHelper::TryParseUInt32(tokens[3], rewardIndex);

                return BotQuestHelper::HandleNpcTurnIn(handler, manager, questId, rewardIndex);
            }

            BotQuestHelper::SendUsage(handler);
            return true;
        }

        BotQuestHelper::SendUsage(handler);
        return true;
    }
};

class mod_bot_quest_helper_worldscript : public WorldScript
{
public:
    mod_bot_quest_helper_worldscript() : WorldScript("mod_bot_quest_helper_worldscript") {}

    void OnAfterConfigLoad(bool /*reload*/) override
    {
        BotQuestHelper::LoadConfig();
        LOG_INFO("module", "BotQuestHelper loaded. Enabled: {}", BotQuestHelper::g_enabled ? "yes" : "no");
    }
};

void AddSC_mod_bot_quest_helper()
{
    new mod_bot_quest_helper_worldscript();
    new mod_bot_quest_helper_commandscript();
}
