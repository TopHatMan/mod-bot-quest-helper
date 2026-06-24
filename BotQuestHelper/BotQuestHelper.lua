-- Bot Quest Helper Addon
-- WoW 3.3.5a UI bridge for AzerothCore mod-bot-quest-helper
-- Commands expected server-side:
-- .botq bots
-- .botq target log
-- .botq target abandon <questId> confirm
-- .botq target abandon all confirm
-- .botq npc list
-- .botq npc accept <questId>
-- .botq npc turnin <questId> [rewardIndex]
-- .botq go info [guidLow]
-- .botq go use [guidLow]
-- .botq go loot [guidLow]
-- Playerbot object bridge:
--   /t <remembered bot> los
--   /t <remembered bot> u <object name>

local ADDON_NAME = ...
local BQH = CreateFrame("Frame", "BotQuestHelperEventFrame")

BotQuestHelperDB = BotQuestHelperDB or {}

BQH.state = {
    bots = {},
    questLog = {},
    npcStarts = {},
    npcEnds = {},
    gameObjects = {},
    log = {},
    selectedQuestId = "",
    selectedGoGuid = "",
    selectedGoName = "",
    currentBot = "",
    lastMode = "",
    lastSuggestion = "",
}

local MAX_LOG_LINES = 28
local PANEL_WIDTH = 620
local PANEL_HEIGHT = 610

local function Trim(s)
    if not s then return "" end
    return (s:gsub("^%s+", ""):gsub("%s+$", ""))
end

local function AddLog(line)
    if not line or line == "" then return end
    table.insert(BQH.state.log, line)
    while #BQH.state.log > MAX_LOG_LINES do
        table.remove(BQH.state.log, 1)
    end
    if BQH.logBox then
        BQH.logBox:SetText(table.concat(BQH.state.log, "\n"))
    end
end

local function SetStatus(text)
    if BQH.status then
        BQH.status:SetText(text or "")
    end
end

local function UpdateInputs()
    if BQH.questEdit and BQH.state.selectedQuestId then
        BQH.questEdit:SetText(BQH.state.selectedQuestId)
    end
    if BQH.goEdit and BQH.state.selectedGoGuid then
        BQH.goEdit:SetText(BQH.state.selectedGoGuid)
    end
    if BQH.objectNameEdit and BQH.state.selectedGoName then
        BQH.objectNameEdit:SetText(BQH.state.selectedGoName)
    end
end

local function SendDotCommand(cmd)
    cmd = Trim(cmd)
    if cmd == "" then return end

    -- GM/server dot commands are safest when sent exactly as if typed into chat.
    -- This avoids accidentally sending ".botq" to /say on some clients.
    local editBox = ChatFrame1EditBox or (DEFAULT_CHAT_FRAME and DEFAULT_CHAT_FRAME.editBox) or ChatFrameEditBox
    if not editBox then
        DEFAULT_CHAT_FRAME:AddMessage("BotQuestHelper: could not find chat edit box.", 1, 0.2, 0.2)
        return
    end

    AddLog("> " .. cmd)
    editBox:SetText(cmd)
    ChatEdit_SendText(editBox)
end

local function SendBotWhisper(command)
    command = Trim(command)
    if command == "" then return end

    local bot = Trim(BQH.state.currentBot or "")
    if bot == "" then
        AddLog("Need a remembered bot first. Target the bot and click Target Log.")
        SetStatus("Need remembered bot")
        return
    end

    SendDotCommand("/t " .. bot .. " " .. command)
end


local function MakeButton(parent, text, x, y, w, h, onClick)
    local b = CreateFrame("Button", nil, parent, "UIPanelButtonTemplate")
    b:SetSize(w or 95, h or 22)
    b:SetPoint("TOPLEFT", parent, "TOPLEFT", x, y)
    b:SetText(text)
    b:SetScript("OnClick", onClick)
    return b
end

local function MakeLabel(parent, text, x, y, w)
    local fs = parent:CreateFontString(nil, "OVERLAY", "GameFontNormalSmall")
    fs:SetPoint("TOPLEFT", parent, "TOPLEFT", x, y)
    fs:SetWidth(w or 120)
    fs:SetJustifyH("LEFT")
    fs:SetText(text)
    return fs
end

local function MakeEdit(parent, name, x, y, w, h)
    local e = CreateFrame("EditBox", name, parent, "InputBoxTemplate")
    e:SetSize(w or 90, h or 22)
    e:SetPoint("TOPLEFT", parent, "TOPLEFT", x, y)
    e:SetAutoFocus(false)
    e:SetTextInsets(2, 2, 0, 0)
    e:SetScript("OnEscapePressed", function(self) self:ClearFocus() end)
    e:SetScript("OnEnterPressed", function(self) self:ClearFocus() end)
    return e
end

local function ClearLists()
    BQH.state.bots = {}
    BQH.state.questLog = {}
    BQH.state.npcStarts = {}
    BQH.state.npcEnds = {}
    BQH.state.gameObjects = {}
end

local function RebuildSummary()
    local lines = {}

    if BQH.state.currentBot and BQH.state.currentBot ~= "" then
        table.insert(lines, "Remembered/current bot: " .. BQH.state.currentBot)
    end

    if #BQH.state.bots > 0 then
        table.insert(lines, "")
        table.insert(lines, "Bots:")
        for i, bot in ipairs(BQH.state.bots) do
            table.insert(lines, string.format("%d. %s  low=%s  lvl=%s  manage=%s", i, bot.name, bot.guid, bot.level, bot.manageable))
        end
    end

    if #BQH.state.questLog > 0 then
        table.insert(lines, "")
        table.insert(lines, "Quest log:")
        for i, q in ipairs(BQH.state.questLog) do
            table.insert(lines, string.format("%d. [%s] L%s status=%s slot=%s  %s", i, q.id, q.level, q.status, q.slot, q.title))
        end
    end

    if #BQH.state.npcStarts > 0 then
        table.insert(lines, "")
        table.insert(lines, "NPC starts:")
        for i, q in ipairs(BQH.state.npcStarts) do
            table.insert(lines, string.format("%d. [%s] canTake=%s status=%s  %s", i, q.id, q.canTake, q.status, q.title))
        end
    end

    if #BQH.state.npcEnds > 0 then
        table.insert(lines, "")
        table.insert(lines, "NPC ends:")
        for i, q in ipairs(BQH.state.npcEnds) do
            table.insert(lines, string.format("%d. [%s] canReward=%s status=%s  %s", i, q.id, q.canReward, q.status, q.title))
        end
    end

    if BQH.state.selectedGoName and BQH.state.selectedGoName ~= "" then
        table.insert(lines, "")
        table.insert(lines, "Selected object name for playerbot 'u': " .. BQH.state.selectedGoName)
    end

    if #BQH.state.gameObjects > 0 then
        table.insert(lines, "")
        table.insert(lines, "GameObjects:")
        for i, go in ipairs(BQH.state.gameObjects) do
            table.insert(lines, string.format("%d. %s  entry=%s  guid=%s  type=%s  you=%syd bot=%syd", i, go.name, go.entry, go.guid, go.goType, go.managerDist, go.botDist))
        end
    end

    if BQH.state.lastSuggestion and BQH.state.lastSuggestion ~= "" then
        table.insert(lines, "")
        table.insert(lines, "Last suggested command:")
        table.insert(lines, BQH.state.lastSuggestion)
    end

    if #lines == 0 then
        table.insert(lines, "No BOTQ data yet. Use the buttons above, starting with Target Log or GO Info.")
    end

    if BQH.summaryBox then
        BQH.summaryBox:SetText(table.concat(lines, "\n"))
    end
end

local function SplitBotQ(msg)
    local t = {}
    for part in string.gmatch(msg, "([^:]+)") do
        table.insert(t, part)
    end
    return t
end

local function ParseBotQ(msg)
    if type(msg) ~= "string" or string.sub(msg, 1, 5) ~= "BOTQ:" then
        return false
    end

    local p = SplitBotQ(msg)
    local a = p[2] or ""
    local b = p[3] or ""

    if a == "OK" then
        AddLog("OK: " .. table.concat(p, ":", 3))
        SetStatus("OK")
        return true
    end

    if a == "ERR" then
        AddLog("ERROR: " .. table.concat(p, ":", 3))
        SetStatus("ERROR")
        return true
    end

    if a == "USAGE" then
        AddLog("Usage: " .. table.concat(p, ":", 3))
        return true
    end

    if a == "BOTS" and b == "BEGIN" then
        BQH.state.bots = {}
        AddLog("Bot list begin")
        return true
    end

    if a == "BOT" then
        local bot = {
            name = p[3] or "?",
            guid = p[4] or "?",
            level = p[5] or "?",
            manageable = p[6] or "?",
        }
        table.insert(BQH.state.bots, bot)
        AddLog("Bot: " .. bot.name .. " level " .. bot.level)
        RebuildSummary()
        return true
    end

    if a == "BOTS" and b == "END" then
        AddLog("Bot list end")
        RebuildSummary()
        return true
    end

    if a == "LOG" and b == "BEGIN" then
        BQH.state.questLog = {}
        BQH.state.currentBot = p[4] or ""
        AddLog("Quest log begin: " .. BQH.state.currentBot)
        return true
    end

    if a == "LOG" and b == "QUEST" then
        local q = {
            bot = p[4] or "",
            slot = p[5] or "",
            id = p[6] or "",
            status = p[7] or "",
            level = p[8] or "",
            title = table.concat(p, ":", 9),
        }
        table.insert(BQH.state.questLog, q)
        BQH.state.selectedQuestId = q.id
        AddLog("Quest: [" .. q.id .. "] " .. q.title)
        UpdateInputs()
        RebuildSummary()
        return true
    end

    if a == "LOG" and b == "END" then
        AddLog("Quest log end")
        RebuildSummary()
        return true
    end

    if a == "NPC" and b == "BEGIN" then
        BQH.state.npcStarts = {}
        BQH.state.npcEnds = {}
        AddLog("NPC quest scan begin")
        return true
    end

    if a == "NPC" and b == "START" then
        local q = {
            npc = p[4] or "",
            id = p[5] or "",
            canTake = p[6] or "",
            status = p[7] or "",
            title = table.concat(p, ":", 8),
        }
        table.insert(BQH.state.npcStarts, q)
        BQH.state.selectedQuestId = q.id
        AddLog("NPC starts: [" .. q.id .. "] " .. q.title)
        UpdateInputs()
        RebuildSummary()
        return true
    end

    if a == "NPC" and b == "ENDR" then
        local q = {
            npc = p[4] or "",
            id = p[5] or "",
            canReward = p[6] or "",
            status = p[7] or "",
            title = table.concat(p, ":", 8),
        }
        table.insert(BQH.state.npcEnds, q)
        BQH.state.selectedQuestId = q.id
        AddLog("NPC ends: [" .. q.id .. "] " .. q.title)
        UpdateInputs()
        RebuildSummary()
        return true
    end

    if a == "NPC" and b == "END" then
        AddLog("NPC quest scan end")
        RebuildSummary()
        return true
    end


    if a == "LOOT" and (b == "COMMAND" or b == "PARTYCOMMAND") then
        local suggested = table.concat(p, ":", 4)
        BQH.state.lastSuggestion = suggested
        AddLog("Suggested command: " .. suggested)
        SetStatus("Suggested command ready")
        RebuildSummary()
        return true
    end

    if a == "LOOT" and b == "HELP" then
        AddLog("Loot help: " .. table.concat(p, ":", 4))
        return true
    end

    if a == "GO" and b == "RESULT" then
        AddLog("GO result: bot=" .. (p[4] or "?") .. " object=" .. (p[5] or "?") .. " lootOpened=" .. (p[7] or "?") .. " attemptedSlots=" .. (p[8] or "0"))
        RebuildSummary()
        return true
    end

    if a == "GO" and b == "INFO" then
        local go = {
            name = p[4] or "?",
            entry = p[5] or "?",
            guid = p[6] or "?",
            goType = p[7] or "?",
            managerDist = p[8] or "?",
            botDist = p[9] or "?",
        }
        table.insert(BQH.state.gameObjects, go)
        BQH.state.selectedGoGuid = go.guid
        BQH.state.selectedGoName = go.name
        AddLog("GO: " .. go.name .. " guid=" .. go.guid .. " bot=" .. go.botDist .. "yd")
        UpdateInputs()
        RebuildSummary()
        return true
    end

    if a == "GO" and b == "USE" then
        AddLog("GO use: " .. table.concat(p, ":", 4))
        return true
    end

    if a == "GO" and b == "AUTOLOOT" then
        AddLog("GO autoloot: " .. table.concat(p, ":", 4))
        return true
    end

    -- Unknown but still BOTQ; log it so we can tune the addon later.
    AddLog(msg)
    return true
end

local function BuildUI()
    if BQH.frame then return end

    local f = CreateFrame("Frame", "BotQuestHelperFrame", UIParent)
    f:SetSize(PANEL_WIDTH, PANEL_HEIGHT)
    f:SetPoint("CENTER")
    f:SetMovable(true)
    f:EnableMouse(true)
    f:RegisterForDrag("LeftButton")
    f:SetScript("OnDragStart", f.StartMoving)
    f:SetScript("OnDragStop", f.StopMovingOrSizing)
    f:SetBackdrop({
        bgFile = "Interface\\DialogFrame\\UI-DialogBox-Background",
        edgeFile = "Interface\\DialogFrame\\UI-DialogBox-Border",
        tile = true,
        tileSize = 32,
        edgeSize = 32,
        insets = { left = 11, right = 12, top = 12, bottom = 11 }
    })
    f:Hide()
    BQH.frame = f

    local title = f:CreateFontString(nil, "OVERLAY", "GameFontNormalLarge")
    title:SetPoint("TOP", f, "TOP", 0, -16)
    title:SetText("Bot Quest Helper")

    local close = CreateFrame("Button", nil, f, "UIPanelCloseButton")
    close:SetPoint("TOPRIGHT", f, "TOPRIGHT", -5, -5)

    BQH.status = f:CreateFontString(nil, "OVERLAY", "GameFontHighlightSmall")
    BQH.status:SetPoint("TOPLEFT", f, "TOPLEFT", 22, -42)
    BQH.status:SetWidth(570)
    BQH.status:SetJustifyH("LEFT")
    BQH.status:SetText("Ready. Start with Target Log, NPC List, or GO Info.")

    MakeButton(f, "Bots", 22, -70, 84, 24, function() SendDotCommand(".botq bots") end)
    MakeButton(f, "Target Log", 112, -70, 96, 24, function() SendDotCommand(".botq target log") end)
    MakeButton(f, "NPC List", 214, -70, 86, 24, function() SendDotCommand(".botq npc list") end)
    MakeButton(f, "GO Info", 306, -70, 86, 24, function()
        local guid = Trim(BQH.goEdit:GetText())
        if guid ~= "" then
            SendDotCommand(".botq go info " .. guid)
        else
            SendDotCommand(".botq go info")
        end
    end)
    MakeButton(f, "GO Use", 398, -70, 80, 24, function()
        local guid = Trim(BQH.goEdit:GetText())
        if guid ~= "" then
            SendDotCommand(".botq go use " .. guid)
        else
            SendDotCommand(".botq go use")
        end
    end)
    MakeButton(f, "GO Loot", 484, -70, 86, 24, function()
        local guid = Trim(BQH.goEdit:GetText())
        if guid ~= "" then
            SendDotCommand(".botq go loot " .. guid)
        else
            SendDotCommand(".botq go loot")
        end
    end)

    MakeLabel(f, "Quest ID", 24, -108, 70)
    BQH.questEdit = MakeEdit(f, "BotQuestHelperQuestEdit", 88, -103, 92, 22)
    MakeButton(f, "Abandon", 190, -103, 84, 23, function()
        local q = Trim(BQH.questEdit:GetText())
        if q == "" then AddLog("Need quest ID."); return end
        SendDotCommand(".botq target abandon " .. q .. " confirm")
    end)
    MakeButton(f, "Abandon All", 280, -103, 96, 23, function()
        StaticPopupDialogs["BOTQUESTHELPER_ABANDON_ALL"] = StaticPopupDialogs["BOTQUESTHELPER_ABANDON_ALL"] or {
            text = "Abandon ALL quests on the remembered bot?",
            button1 = "Confirm",
            button2 = "Cancel",
            OnAccept = function() SendDotCommand(".botq target abandon all confirm") end,
            timeout = 0,
            whileDead = true,
            hideOnEscape = true,
        }
        StaticPopup_Show("BOTQUESTHELPER_ABANDON_ALL")
    end)
    MakeButton(f, "NPC Accept", 382, -103, 92, 23, function()
        local q = Trim(BQH.questEdit:GetText())
        if q == "" then AddLog("Need quest ID."); return end
        SendDotCommand(".botq npc accept " .. q)
    end)
    MakeButton(f, "NPC Turn In", 480, -103, 98, 23, function()
        local q = Trim(BQH.questEdit:GetText())
        if q == "" then AddLog("Need quest ID."); return end
        SendDotCommand(".botq npc turnin " .. q)
    end)

    MakeLabel(f, "GO GUID", 24, -140, 70)
    BQH.goEdit = MakeEdit(f, "BotQuestHelperGOEdit", 88, -135, 92, 22)
    MakeButton(f, "Clear GO", 190, -135, 84, 23, function()
        BQH.state.selectedGoGuid = ""
        BQH.state.selectedGoName = ""
        BQH.goEdit:SetText("")
        if BQH.objectNameEdit then BQH.objectNameEdit:SetText("") end
        AddLog("GO GUID/name cleared.")
    end)
    MakeButton(f, "Clear Lists", 280, -135, 96, 23, function()
        ClearLists()
        RebuildSummary()
        AddLog("Lists cleared.")
    end)
    MakeButton(f, "Help", 382, -135, 70, 23, function() SendDotCommand(".botq help") end)
    MakeButton(f, "GO Help", 458, -135, 84, 23, function() SendDotCommand(".botq go help") end)
    MakeLabel(f, "Obj Name", 24, -170, 70)
    BQH.objectNameEdit = MakeEdit(f, "BotQuestHelperObjectNameEdit", 88, -165, 172, 22)
    MakeButton(f, "Bot LOS", 270, -165, 76, 23, function()
        SendBotWhisper("los")
        AddLog("Tip: click/type an object name from the bot's LOS list, then Use Name.")
    end)
    MakeButton(f, "Use Name", 352, -165, 84, 23, function()
        local name = Trim(BQH.objectNameEdit:GetText())
        if name == "" then AddLog("Need object name from LOS list."); return end
        SendBotWhisper("u " .. name)
    end)
    MakeButton(f, "Run Last", 442, -165, 82, 23, function()
        if BQH.state.lastSuggestion and BQH.state.lastSuggestion ~= "" then
            SendDotCommand(BQH.state.lastSuggestion)
        else
            AddLog("No suggested command yet.")
        end
    end)

    MakeButton(f, "Loot Setup", 22, -194, 90, 23, function() SendDotCommand(".botq loot setup 20") end)
    MakeButton(f, "Survey", 118, -194, 74, 23, function() SendDotCommand(".botq loot survey") end)
    MakeButton(f, "Loot Objects", 198, -194, 98, 23, function() SendDotCommand(".botq loot objects 20") end)
    MakeButton(f, "Loot All", 302, -194, 78, 23, function() SendDotCommand(".botq loot all 20") end)
    MakeButton(f, "Use GO Name", 386, -194, 100, 23, function()
        local name = Trim(BQH.state.selectedGoName or "")
        if name == "" and BQH.objectNameEdit then name = Trim(BQH.objectNameEdit:GetText()) end
        if name == "" then AddLog("No GO/object name known yet. Use GO Info or Bot LOS first."); return end
        SendBotWhisper("u " .. name)
    end)

    local summaryTitle = f:CreateFontString(nil, "OVERLAY", "GameFontNormal")
    summaryTitle:SetPoint("TOPLEFT", f, "TOPLEFT", 22, -226)
    summaryTitle:SetText("Parsed BOTQ Data")

    local summaryScroll = CreateFrame("ScrollFrame", "BotQuestHelperSummaryScroll", f, "UIPanelScrollFrameTemplate")
    summaryScroll:SetPoint("TOPLEFT", f, "TOPLEFT", 24, -248)
    summaryScroll:SetSize(548, 189)

    local summaryBox = CreateFrame("EditBox", "BotQuestHelperSummaryBox", summaryScroll)
    summaryBox:SetMultiLine(true)
    summaryBox:SetFontObject(ChatFontNormal)
    summaryBox:SetWidth(528)
    summaryBox:SetAutoFocus(false)
    summaryBox:EnableMouse(true)
    summaryBox:SetScript("OnEscapePressed", function(self) self:ClearFocus() end)
    summaryScroll:SetScrollChild(summaryBox)
    BQH.summaryBox = summaryBox

    local logTitle = f:CreateFontString(nil, "OVERLAY", "GameFontNormal")
    logTitle:SetPoint("TOPLEFT", f, "TOPLEFT", 22, -455)
    logTitle:SetText("Live Log")

    local logScroll = CreateFrame("ScrollFrame", "BotQuestHelperLogScroll", f, "UIPanelScrollFrameTemplate")
    logScroll:SetPoint("TOPLEFT", f, "TOPLEFT", 24, -477)
    logScroll:SetSize(548, 90)

    local logBox = CreateFrame("EditBox", "BotQuestHelperLogBox", logScroll)
    logBox:SetMultiLine(true)
    logBox:SetFontObject(ChatFontNormal)
    logBox:SetWidth(528)
    logBox:SetAutoFocus(false)
    logBox:EnableMouse(true)
    logBox:SetScript("OnEscapePressed", function(self) self:ClearFocus() end)
    logScroll:SetScrollChild(logBox)
    BQH.logBox = logBox

    RebuildSummary()
end

function BQH:Toggle()
    BuildUI()
    if self.frame:IsShown() then
        self.frame:Hide()
    else
        self.frame:Show()
        RebuildSummary()
        UpdateInputs()
    end
end

SLASH_BOTQUESTHELPER1 = "/bqh"
SLASH_BOTQUESTHELPER2 = "/botqh"
SLASH_BOTQUESTHELPER3 = "/botquesthelper"
SlashCmdList["BOTQUESTHELPER"] = function(msg)
    msg = Trim(msg)
    if msg == "" or msg == "show" then
        BQH:Toggle()
        return
    end

    if string.sub(msg, 1, 5) == "send " then
        SendDotCommand(".botq " .. string.sub(msg, 6))
        return
    end

    if msg == "go" then
        SendDotCommand(".botq go info")
        return
    end

    if msg == "los" then
        SendBotWhisper("los")
        return
    end

    DEFAULT_CHAT_FRAME:AddMessage("BotQuestHelper: /bqh, /bqh send <args>, /bqh go, /bqh los", 0.4, 1, 0.4)
end

BQH:RegisterEvent("ADDON_LOADED")
BQH:RegisterEvent("CHAT_MSG_SYSTEM")
BQH:SetScript("OnEvent", function(self, event, ...)
    if event == "ADDON_LOADED" then
        local name = ...
        if name == ADDON_NAME then
            BuildUI()
            DEFAULT_CHAT_FRAME:AddMessage("BotQuestHelper loaded. Type /bqh to open.", 0.4, 1, 0.4)
        end
        return
    end

    if event == "CHAT_MSG_SYSTEM" then
        local msg = ...
        if ParseBotQ(msg) then
            -- We parse it, but cannot suppress the original system line in 3.3.5.
            return
        end
    end
end)
