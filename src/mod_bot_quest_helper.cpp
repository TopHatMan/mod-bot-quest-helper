// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * AzerothCore module: Bot Quest Helper
 *
 * Phase 0.1:
 * - List online bot/alt quest logs
 * - Abandon one/all quests on a managed bot
 * - Target an NPC and list quests that NPC starts/ends for the remembered bot
 * - Accept eligible NPC quests for a bot
 * - Turn in already-complete bot quests to the targeted NPC
 *
 * BOTQ:* protocol lines are for the 3.3.5 addon.
 */

#include "Chat.h"
#include "ChatCommand.h"
#include "Config.h"
#include "Creature.h"
#include "DatabaseEnv.h"
#include "Group.h"
#include "Log.h"
#include "ObjectAccessor.h"
#include "ObjectGuid.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "QuestDef.h"
#include "ScriptMgr.h"
#include "SharedDefines.h"
#include "StringFormat.h"
#include "Unit.h"
#include "WorldSession.h"

#include <algorithm>
#include <cctype>
#include <limits>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace BotQuestHelper
{
    static bool g_enabled = true;
    static bool g_requireSameAccount = true;
    static bool g_gmBypass = true;
    static bool g_requireTargetIsBot = false;
    static float g_requiredNpcDistance = 8.0f;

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

        if (g_requiredNpcDistance < 1.0f)
            g_requiredNpcDistance = 1.0f;
        if (g_requiredNpcDistance > 50.0f)
            g_requiredNpcDistance = 50.0f;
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

        if (g_requireTargetIsBot && !target->GetSession()->IsBot())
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
        SendProtocol(handler, "BOTQ:USAGE:.botq bots | target log | target abandon <questId> confirm | target abandon all confirm | npc list | npc accept <questId> | npc turnin <questId> [rewardIndex]");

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

    ChatCommandTable GetCommands() const override
    {
        static ChatCommandTable commandTable =
        {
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
