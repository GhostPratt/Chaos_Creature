/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license: https://github.com/azerothcore/azerothcore-wotlk/blob/master/LICENSE-AGPL3
 */

#include "ScriptMgr.h"
#include "Player.h"
#include "Config.h"
#include "Chat.h"
#include "Creature.h"
#include "TemporarySummon.h"
#include "ObjectAccessor.h"
#include "WorldSession.h"
#include "Unit.h"
#include <vector>
#include <unordered_map>
#include <sstream>
#include <algorithm>

// Structure to track active challenges
struct ChaosChallenge
{
    std::vector<ObjectGuid> creatureGuids;
    uint32 endTime;
    uint8 originalLevel;
    uint32 totalCreatures;
    bool completed;
    bool initialized; // Add this flag to track if challenge is fully set up
    ObjectGuid playerGuid;
};

// Global map to track active challenges per player
static std::unordered_map<ObjectGuid, ChaosChallenge> activeChallenges;

// Forward declarations
class ChaosTimeoutEvent;
class ChaosCreaturePlayerScript;

// Global function to handle creature death
void HandleChaosCreatureDeath(Player* player, Creature* killed)
{
    ChatHandler(player->GetSession()).SendSysMessage("DEBUG: Inside HandleChaosCreatureDeath - START");

    if (!sConfigMgr->GetOption<bool>("ChaosCreature.Enable", true))
    {
        ChatHandler(player->GetSession()).SendSysMessage("DEBUG: Module disabled");
        return;
    }

    auto it = activeChallenges.find(player->GetGUID());
    if (it == activeChallenges.end())
    {
        ChatHandler(player->GetSession()).SendSysMessage("DEBUG: No active challenge found for player");
        return;
    }

    ChaosChallenge& challenge = it->second;

    ChatHandler(player->GetSession()).SendSysMessage("DEBUG: Challenge found, checking creature GUID");

    // Check if this creature is part of the challenge
    auto creatureIt = std::find(challenge.creatureGuids.begin(), challenge.creatureGuids.end(), killed->GetGUID());
    if (creatureIt == challenge.creatureGuids.end())
    {
        std::ostringstream msg;
        msg << "DEBUG: Creature GUID " << killed->GetGUID().GetRawValue() << " not in challenge list";
        ChatHandler(player->GetSession()).SendSysMessage(msg.str().c_str());
        return;
    }

    // Remove the creature from the list
    challenge.creatureGuids.erase(creatureIt);

    // Announce progress
    uint32 remaining = challenge.creatureGuids.size();

    std::ostringstream progressMsg;
    progressMsg << "DEBUG: Creature removed. Remaining: " << remaining;
    ChatHandler(player->GetSession()).SendSysMessage(progressMsg.str().c_str());

    if (sConfigMgr->GetOption<bool>("ChaosCreature.AnnounceChallenge", true))
    {
        if (remaining > 0)
        {
            std::ostringstream msg;
            msg << "Chaos Challenge: " << remaining << " creatures remaining!";
            ChatHandler(player->GetSession()).SendSysMessage(msg.str().c_str());
        }
    }

    // Check if all creatures are defeated
    if (remaining == 0 && !challenge.completed)
    {
        ChatHandler(player->GetSession()).SendSysMessage("DEBUG: All creatures defeated!");

        // Ensure this isn't being called spuriously - we should have had creatures to begin with
        if (challenge.totalCreatures == 0)
        {
            ChatHandler(player->GetSession()).SendSysMessage("DEBUG: ERROR - totalCreatures was 0");
            return;
        }

        challenge.completed = true;

        // Check if still within time limit
        if (getMSTime() < challenge.endTime)
        {
            ChatHandler(player->GetSession()).SendSysMessage("DEBUG: Within time limit - AWARDING TALENT POINTS NOW");

            // Success! Award the player
            uint32 talentPoints = sConfigMgr->GetOption<uint32>("ChaosCreature.TalentPointReward", 1);
            uint32 currentTalentPoints = player->GetFreeTalentPoints();

            std::ostringstream awardMsg;
            awardMsg << "DEBUG: Current talent points: " << currentTalentPoints
                     << ", Adding: " << talentPoints;
            ChatHandler(player->GetSession()).SendSysMessage(awardMsg.str().c_str());

            player->SetFreeTalentPoints(currentTalentPoints + talentPoints);

            uint32 newTalentPoints = player->GetFreeTalentPoints();
            std::ostringstream confirmMsg;
            confirmMsg << "DEBUG: New talent points: " << newTalentPoints;
            ChatHandler(player->GetSession()).SendSysMessage(confirmMsg.str().c_str());

            // Announce success
            if (sConfigMgr->GetOption<bool>("ChaosCreature.AnnounceChallenge", true))
            {
                std::ostringstream msg;
                msg << "|cff00FF00CHAOS CHALLENGE COMPLETE!|r You have been awarded "
                    << talentPoints << " talent point" << (talentPoints > 1 ? "s" : "") << "!";
                ChatHandler(player->GetSession()).SendSysMessage(msg.str().c_str());
            }

            // Remove from active challenges
            activeChallenges.erase(it);
            ChatHandler(player->GetSession()).SendSysMessage("DEBUG: Challenge removed from active list");
        }
        else
        {
            ChatHandler(player->GetSession()).SendSysMessage("DEBUG: Time limit exceeded - no reward");
        }
    }
    else if (challenge.completed)
    {
        ChatHandler(player->GetSession()).SendSysMessage("DEBUG: Challenge already completed");
    }
}

class ChaosCreaturePlayerScript : public PlayerScript
{
public:
    ChaosCreaturePlayerScript() : PlayerScript("ChaosCreaturePlayerScript") { }

    void OnPlayerLevelChanged(Player* player, uint8 oldLevel) override
    {
        if (!sConfigMgr->GetOption<bool>("ChaosCreature.Enable", true))
            return;

        // Only trigger on level up, not level down
        if (player->GetLevel() <= oldLevel)
            return;

        // Debug: Check if there's an existing challenge
        auto existingIt = activeChallenges.find(player->GetGUID());
        if (existingIt != activeChallenges.end())
        {
            std::ostringstream msg;
            msg << "DEBUG: Found existing challenge with " << existingIt->second.creatureGuids.size()
                << " creatures, completed: " << existingIt->second.completed;
            ChatHandler(player->GetSession()).SendSysMessage(msg.str().c_str());
        }

        // Clean up any existing challenge for this player
        CleanupChallenge(player->GetGUID());

        // Start new challenge
        StartChaosChallenge(player);
    }

    void OnPlayerLogout(Player* player) override
    {
        // Clean up challenge when player logs out
        CleanupChallenge(player->GetGUID());
    }

    void CompleteChaosChallenge(Player* player, bool success)
    {
        auto it = activeChallenges.find(player->GetGUID());
        if (it == activeChallenges.end())
            return;

        if (!success)
        {
            // Announce failure (timeout)
            if (sConfigMgr->GetOption<bool>("ChaosCreature.AnnounceChallenge", true))
            {
                ChatHandler(player->GetSession()).SendSysMessage(
                    "|cffFF0000CHAOS CHALLENGE FAILED!|r Time ran out before all creatures were defeated.");
            }
        }
        // Note: Success case is handled in HandleChaosCreatureDeath when the last creature dies

        // Clean up
        CleanupChallenge(player->GetGUID());
    }

    void StartChaosChallenge(Player* player);
    void CleanupChallenge(ObjectGuid playerGuid);
};

// Event class for handling timeout
class ChaosTimeoutEvent : public BasicEvent
{
public:
    ChaosTimeoutEvent(ObjectGuid playerGuid, ChaosCreaturePlayerScript* script)
        : _playerGuid(playerGuid), _script(script) {}

    bool Execute(uint64 /*time*/, uint32 /*diff*/) override
    {
        auto it = activeChallenges.find(_playerGuid);
        if (it != activeChallenges.end() && !it->second.completed)
        {
            if (Player* player = ObjectAccessor::FindPlayer(_playerGuid))
            {
                _script->CompleteChaosChallenge(player, false);
            }
        }
        return true; // Return true to delete event
    }

private:
    ObjectGuid _playerGuid;
    ChaosCreaturePlayerScript* _script;
};

// UnitScript to handle creature death
class ChaosCreatureUnitScript : public UnitScript
{
public:
    ChaosCreatureUnitScript() : UnitScript("ChaosCreatureUnitScript") { }

    void OnUnitDeath(Unit* unit, Unit* killer) override
    {
        // Debug: Log all death events
        if (Player* debugPlayer = killer ? killer->GetCharmerOrOwnerPlayerOrPlayerItself() : nullptr)
        {
            ChatHandler(debugPlayer->GetSession()).SendSysMessage("DEBUG: OnUnitDeath triggered");
        }

        Creature* creature = unit->ToCreature();
        if (!creature)
            return;

        // Make sure the creature is actually dead
        if (!creature->isDead())
            return;

        Player* player = killer ? killer->GetCharmerOrOwnerPlayerOrPlayerItself() : nullptr;
        if (!player)
            return;

        // Check if this creature is part of any challenge
        auto it = activeChallenges.find(player->GetGUID());
        if (it != activeChallenges.end())
        {
            // Additional check: make sure the challenge is initialized
            if (it->second.initialized && !it->second.completed)
            {
                ChatHandler(player->GetSession()).SendSysMessage("DEBUG: Calling HandleChaosCreatureDeath");
                HandleChaosCreatureDeath(player, creature);
            }
            else
            {
                std::ostringstream msg;
                msg << "DEBUG: Challenge found but not ready - initialized: " << it->second.initialized
                    << ", completed: " << it->second.completed;
                ChatHandler(player->GetSession()).SendSysMessage(msg.str().c_str());
            }
        }
        else
        {
            ChatHandler(player->GetSession()).SendSysMessage("DEBUG: No active challenge for player");
        }
    }
};

void ChaosCreaturePlayerScript::StartChaosChallenge(Player* player)
{
    if (!player || !player->IsInWorld())
        return;

    // Debug: Check talent points at start
    uint32 startingTalentPoints = player->GetFreeTalentPoints();
    std::ostringstream startDebug;
    startDebug << "DEBUG: Starting challenge - Player has " << startingTalentPoints << " free talent points (Level " << (uint32)player->GetLevel() << ")";
    ChatHandler(player->GetSession()).SendSysMessage(startDebug.str().c_str());

    // Get configuration values
    uint32 baseCreatureCount = sConfigMgr->GetOption<uint32>("ChaosCreature.CreatureCount", 3);
    float maxSpawnRadius = sConfigMgr->GetOption<float>("ChaosCreature.SpawnRadius", 15.0f);
    float minSpawnRadius = sConfigMgr->GetOption<float>("ChaosCreature.MinSpawnRadius", 5.0f);
    uint32 timeLimit = sConfigMgr->GetOption<uint32>("ChaosCreature.TimeLimit", 60);
    bool scaleWithLevel = sConfigMgr->GetOption<bool>("ChaosCreature.ScaleWithLevel", true);
    bool useRandomCreatures = sConfigMgr->GetOption<bool>("ChaosCreature.UseRandomHostileCreatures", true);
    std::string creatureEntryList = sConfigMgr->GetOption<std::string>("ChaosCreature.CreatureEntries", "299,1984,2034,2069,2237,2384");

    // Build list of creature entries to use
    std::vector<uint32> creatureEntries;

    if (useRandomCreatures)
    {
        // Build a list of hostile creature entries that are appropriate for combat
        // These are common hostile creature IDs from vanilla WoW that work well for combat
        // We'll use a curated list of hostile creatures to avoid problematic NPCs

        // Beasts
        for (uint32 id = 30; id <= 50; ++id) creatureEntries.push_back(id);      // Wolves, bears
        for (uint32 id = 113; id <= 119; ++id) creatureEntries.push_back(id);   // Harvest Watchers
        for (uint32 id = 152; id <= 157; ++id) creatureEntries.push_back(id);   // Murlocs
        for (uint32 id = 285; id <= 285; ++id) creatureEntries.push_back(id);   // Murlocs
        for (uint32 id = 330; id <= 390; ++id) creatureEntries.push_back(id);   // Spiders, boars
        for (uint32 id = 422; id <= 458; ++id) creatureEntries.push_back(id);   // Murlocs, gnolls
        for (uint32 id = 500; id <= 550; ++id) creatureEntries.push_back(id);   // Raptors, crocolisks

        // Humanoids
        for (uint32 id = 94; id <= 124; ++id) creatureEntries.push_back(id);    // Defias
        for (uint32 id = 171; id <= 172; ++id) creatureEntries.push_back(id);   // Murlocs
        for (uint32 id = 440; id <= 485; ++id) creatureEntries.push_back(id);   // Gnolls, kobolds
        for (uint32 id = 589; id <= 590; ++id) creatureEntries.push_back(id);   // Defias
        for (uint32 id = 732; id <= 736; ++id) creatureEntries.push_back(id);   // Murlocs

        // Undead
        for (uint32 id = 1501; id <= 1509; ++id) creatureEntries.push_back(id); // Skeletons, zombies
        for (uint32 id = 1520; id <= 1555; ++id) creatureEntries.push_back(id); // Ghouls, skeletons
        for (uint32 id = 1652; id <= 1675; ++id) creatureEntries.push_back(id); // Undead

        // Orcs and Trolls
        for (uint32 id = 2952; id <= 2979; ++id) creatureEntries.push_back(id); // Trolls
        for (uint32 id = 3098; id <= 3131; ++id) creatureEntries.push_back(id); // Orcs, raptors

        // Elementals
        for (uint32 id = 2656; id <= 2686; ++id) creatureEntries.push_back(id); // Elementals
        for (uint32 id = 2745; id <= 2763; ++id) creatureEntries.push_back(id); // Elementals

        // Demons
        for (uint32 id = 3630; id <= 3640; ++id) creatureEntries.push_back(id); // Imps, voidwalkers
        for (uint32 id = 4661; id <= 4705; ++id) creatureEntries.push_back(id); // Satyrs

        // Dragons/Dragonkin
        for (uint32 id = 2725; id <= 2736; ++id) creatureEntries.push_back(id); // Whelps
        for (uint32 id = 4323; id <= 4331; ++id) creatureEntries.push_back(id); // Dragonkin

        // Remove any duplicates and invalid entries
        std::sort(creatureEntries.begin(), creatureEntries.end());
        creatureEntries.erase(std::unique(creatureEntries.begin(), creatureEntries.end()), creatureEntries.end());

        // If we somehow have no valid entries, fall back to defaults
        if (creatureEntries.empty())
        {
            creatureEntries = {299, 1984, 2034, 2069, 2237, 2384};
        }

        // Debug: Show how many potential creatures we have
        std::ostringstream poolMsg;
        poolMsg << "DEBUG: Using random hostile creatures from pool of " << creatureEntries.size() << " creature types";
        ChatHandler(player->GetSession()).SendSysMessage(poolMsg.str().c_str());
    }
    else
    {
        // Parse creature entries from config
        std::stringstream ss(creatureEntryList);
        std::string token;
        while (std::getline(ss, token, ','))
        {
            try {
                uint32 entry = std::stoul(token);
                creatureEntries.push_back(entry);
            }
            catch (...) {
                // Invalid entry, skip
            }
        }

        if (creatureEntries.empty())
        {
            // Default fallback creatures
            creatureEntries = {299, 1984, 2034, 2069, 2237, 2384};
        }
    }

    // Calculate number of creatures based on level
    uint32 creatureCount = baseCreatureCount;
    if (scaleWithLevel)
    {
        creatureCount = baseCreatureCount + (player->GetLevel() / 10);
    }

    // Create challenge data
    ChaosChallenge challenge;
    challenge.originalLevel = player->GetLevel();
    challenge.endTime = getMSTime() + (timeLimit * 1000);
    challenge.totalCreatures = creatureCount;
    challenge.completed = false;
    challenge.initialized = false; // Not yet initialized
    challenge.playerGuid = player->GetGUID();

    // Spawn creatures around the player
    uint32 actuallySpawned = 0;
    for (uint32 i = 0; i < creatureCount; ++i)
    {
        // Random angle and distance
        float angle = frand(0, 2 * M_PI);
        float dist = frand(minSpawnRadius, maxSpawnRadius);

        float x = player->GetPositionX() + dist * cos(angle);
        float y = player->GetPositionY() + dist * sin(angle);
        float z = player->GetPositionZ();

        // Update Z coordinate to ground level
        player->UpdateGroundPositionZ(x, y, z);

        // Select random creature entry
        uint32 entry = creatureEntries[urand(0, creatureEntries.size() - 1)];

        // Spawn the creature
        if (TempSummon* summon = player->SummonCreature(entry, x, y, z, 0, TEMPSUMMON_TIMED_OR_DEAD_DESPAWN, timeLimit * 1000))
        {
            // Scale creature level if enabled
            if (scaleWithLevel)
            {
                uint8 targetLevel = std::max<uint8>(1, player->GetLevel() - 1);
                summon->SetLevel(targetLevel);

                // Update health and stats based on level
                summon->UpdateAllStats();
                summon->SetFullHealth();
                Powers powerType = summon->getPowerType();
                summon->SetPower(powerType, summon->GetMaxPower(powerType));
            }

            // Make creature hostile to player
            summon->SetFaction(14); // Hostile to all

            // Ensure creature has full health before engaging
            summon->SetFullHealth();

            // Add small delay before attacking to ensure creature is fully initialized
            summon->AI()->AttackStart(player);

            // Add to challenge tracking
            challenge.creatureGuids.push_back(summon->GetGUID());
            actuallySpawned++;
        }
    }

    // Only proceed if we actually spawned creatures
    if (actuallySpawned == 0)
    {
        ChatHandler(player->GetSession()).SendSysMessage("|cffFF0000ERROR:|r Failed to spawn chaos creatures!");
        return;
    }

    // Update actual creature count
    challenge.totalCreatures = actuallySpawned;
    challenge.initialized = true; // Mark as initialized

    // Store challenge data AFTER populating it with creatures
    activeChallenges[player->GetGUID()] = challenge;

    // Debug: Verify what was stored
    auto verifyIt = activeChallenges.find(player->GetGUID());
    if (verifyIt != activeChallenges.end())
    {
        std::ostringstream verifyMsg;
        verifyMsg << "DEBUG: Stored challenge verified - " << verifyIt->second.creatureGuids.size()
                  << " creatures, initialized: " << verifyIt->second.initialized
                  << ", completed: " << verifyIt->second.completed;
        ChatHandler(player->GetSession()).SendSysMessage(verifyMsg.str().c_str());
    }

    // Debug: Show how many creatures were added to tracking
    if (sConfigMgr->GetOption<bool>("ChaosCreature.AnnounceChallenge", true))
    {
        std::ostringstream debugMsg;
        debugMsg << "DEBUG: Challenge started with " << challenge.creatureGuids.size() << " creatures tracked.";
        ChatHandler(player->GetSession()).SendSysMessage(debugMsg.str().c_str());
    }

    // Announce challenge start
    if (sConfigMgr->GetOption<bool>("ChaosCreature.AnnounceChallenge", true))
    {
        std::ostringstream msg;
        msg << "|cffFF0000CHAOS CHALLENGE!|r Level up chaos spawned " << actuallySpawned
            << " hostile creatures! Defeat them all within " << timeLimit
            << " seconds to earn bonus talent points!";
        ChatHandler(player->GetSession()).SendSysMessage(msg.str().c_str());
    }

    // Schedule timeout check
    player->m_Events.AddEvent(new ChaosTimeoutEvent(player->GetGUID(), this), player->m_Events.CalculateTime(timeLimit * 1000));
}

void ChaosCreaturePlayerScript::CleanupChallenge(ObjectGuid playerGuid)
{
    auto it = activeChallenges.find(playerGuid);
    if (it == activeChallenges.end())
        return;

    // Despawn any remaining creatures
    Player* player = ObjectAccessor::FindPlayer(playerGuid);
    if (player)
    {
        for (const auto& creatureGuid : it->second.creatureGuids)
        {
            if (Creature* creature = ObjectAccessor::GetCreature(*player, creatureGuid))
            {
                creature->DespawnOrUnsummon();
            }
        }
    }

    // Remove from active challenges
    activeChallenges.erase(it);
}

class ChaosCreatureWorldScript : public WorldScript
{
public:
    ChaosCreatureWorldScript() : WorldScript("ChaosCreatureWorldScript") { }

    void OnStartup() override
    {
        LOG_INFO("module", "Chaos Creature Module loaded successfully!");
    }

    void OnShutdown() override
    {
        // Clear all active challenges on shutdown
        activeChallenges.clear();
    }
};

// Add all scripts in one
void AddChaosCreatureScripts()
{
    new ChaosCreaturePlayerScript();
    new ChaosCreatureUnitScript();
    new ChaosCreatureWorldScript();
}