#include NAVBOT_PCH_FILE
#include <extension.h>
#include <manager.h>
#include <util/helpers.h>
#include <util/entprops.h>
#include <navmesh/nav_mesh.h>
#include <bot/basebot.h>
#include <bot/nmrih/nmrihbot.h>
#include "nmrih_mod.h"
#include <util/sdkcalls.h>
#include <sdkports/sdk_entityoutput.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>

// Controls the forced spawn of bots that have no body. Default on: without it nothing
// spawns a fake client on a server that has no human player connected.
static ConVar nmrih_autospawn("sm_navbot_nmrih_autospawn", "1", FCVAR_CHEAT,
	"NMRiH: a bot without a body spawns itself instead of waiting for a round start.");

// Survival time inside the extraction brush, read from the map's nmrih_extract_point entity
// (extracttime 80 on nmo_suzhou). Only used as the fallback when the key is unavailable.
static ConVar nmrih_extract_time("sm_navbot_nmrih_extract_time", "80", FCVAR_GAMEDLL,
	"NMRiH: seconds a survivor must stay inside the extraction zone before extraction completes.");

// Radius around the extraction brush center that counts as "inside the zone".
static ConVar nmrih_extract_radius("sm_navbot_nmrih_extract_radius", "256", FCVAR_GAMEDLL,
	"NMRiH: radius around the extraction zone center treated as inside the extraction volume.");

// Break-relay assist for NMRiH's point_template respawn bug (see CNMRiHMod::UpdateBreakRelayAssist).
// Default on: without it nmo_fema's break_door can never complete because the respawned door
// plate loses its OnBreak output and the map's break counter stalls below its max of 3.
static ConVar nmrih_break_relay_assist("sm_navbot_nmrih_break_relay_assist", "1", FCVAR_GAMEDLL,
	"NMRiH: re-fire a BREAK objective's map relay after a candidate break that did not respawn it.");

bool CNMRiHMod::IsAutoSpawnEnabled() const
{
	return nmrih_autospawn.GetBool();
}

CNMRiHMod::CNMRiHMod() :
	m_gamemode(NMRiHGamemodes::GAMEMODE_OTHER),
	m_roundactive(false),
	m_extractionAvailable(false),
	m_objectivePos(0.0f, 0.0f, 0.0f),
	m_hasObjectivePos(false),
	m_rallyPos(0.0f, 0.0f, 0.0f),
	m_hasRallyPos(false),
	m_extractionPos(0.0f, 0.0f, 0.0f),
	m_hasExtractionPos(false),
	m_extractZoneCenter(0.0f, 0.0f, 0.0f),
	m_extractZoneRadius(0.0f),
	m_hasExtractZone(false),
	m_extractTime(80.0f),
	m_activeObjectiveCount(0),
	m_objDoneCount(0),
	m_extractionComplete(false),
	m_extractionExpired(false)
{
	m_objLastName[0] = '\0';
	m_activeBoundary[0] = '\0';
	ResetBreakRelayAssist();

	// NMRiH fires teamplay_round_start (and round_start on some builds).
	ListenForGameEvent("teamplay_round_start");
	ListenForGameEvent("round_start");
	ListenForGameEvent("round_end");
	ListenForGameEvent("extraction_begin");
	ListenForGameEvent("extraction_complete");
	ListenForGameEvent("extraction_expire");
	ListenForGameEvent("objective_complete");
	ListenForGameEvent("objective_fail");
	ListenForGameEvent("player_extracted");
}

CNMRiHMod* CNMRiHMod::GetNMRiHMod()
{
	return static_cast<CNMRiHMod*>(extmanager->GetMod());
}

void CNMRiHMod::FireGameEvent(IGameEvent* event)
{
	if (event == nullptr)
	{
		return;
	}

	const char* name = event->GetName();

	if (std::strcmp(name, "teamplay_round_start") == 0 || std::strcmp(name, "round_start") == 0)
	{
		m_roundactive = true;
		m_extractionAvailable = false;
		m_extractionComplete = false;
		m_extractionExpired = false;
		m_activeObjectiveCount = 0; // Reset objective phase counter at round start
		// The objective chain counters restart with the round (the same reset the
		// report plugin performs for its display convars).
		m_objDoneCount = 0;
		m_objLastName[0] = '\0';
		m_activeBoundary[0] = '\0';
		m_roundStartTimer.Start(1.5f);
		return;
	}

	if (std::strcmp(name, "round_end") == 0 || std::strcmp(name, "extraction_complete") == 0)
	{
		// extraction_complete is the game's own "survivors made it out" signal; the
		// bots use it to stop running for the zone (previously read from the
		// sm_nmsr_extract_state display convar).
		if (std::strcmp(name, "extraction_complete") == 0)
		{
			m_extractionComplete = true;
		}

		m_roundactive = false;
		OnRoundEnd();
		return;
	}

	if (std::strcmp(name, "extraction_begin") == 0)
	{
		m_extractionAvailable = true;
		UpdateObjectivePositions();
		return;
	}

	if (std::strcmp(name, "extraction_expire") == 0)
	{
		m_extractionAvailable = false;
		m_extractionExpired = true;
		return;
	}

	if (std::strcmp(name, "objective_complete") == 0)
	{
		// The chain only ever advances here: every real objective_complete the game
		// fires bumps the internal done count (the same completions the report plugin
		// counts for its display convar), so no sm_nmsr_obj_done read is needed.
		//
		// The blank id=-1 / name="" event the game emits while the round state
		// initializes carries no objective. The report plugin's counter never includes
		// it either (its round reset lands after this event fires), so counting it here
		// would leave the internal done count permanently one ahead of the real chain.
		const char* completedname = event->GetString("name", "");

		if (completedname != nullptr && completedname[0] != '\0')
		{
			m_objDoneCount++;
			V_strncpy(m_objLastName, completedname, sizeof(m_objLastName));
		}

		UpdateObjectivePositions();
		return;
	}

	if (std::strcmp(name, "objective_fail") == 0)
	{
		UpdateObjectivePositions();
		return;
	}

	CBaseMod::FireGameEvent(event);
}

void CNMRiHMod::Update()
{
	CBaseMod::Update();

	// NMRiH only spawns players when a real client starts a round, so a server running
	// nothing but fake clients leaves every bot a bodiless spectator forever. Hand out
	// the bodies here: this runs every server frame no matter what the bot AI is doing.
	if (IsAutoSpawnEnabled())
	{
		if (!m_bodyspawnTimer.HasStarted())
		{
			m_bodyspawnTimer.Start(3.0f);
		}
		else if (m_bodyspawnTimer.IsElapsed())
		{
			m_bodyspawnTimer.Start(3.0f);

			auto bodyfunc = [](CBaseBot* bot) {
				CNMRiHBot* nmbot = dynamic_cast<CNMRiHBot*>(bot);

				if (nmbot == nullptr || nmbot->IsAlive() || !nmbot->HasJoinedGame())
				{
					return;
				}

				if (nmbot->ForceSpawnNow())
				{
					nmbot->GetMovementInterface()->ClearStuckStatus("FORCED SPAWN");
				}
			};

			extmanager->ForEachBot(bodyfunc);
		}
	}

	if (m_roundStartTimer.HasStarted() && m_roundStartTimer.IsElapsed())
	{
		m_roundStartTimer.Invalidate();
		OnRoundStart();
	}

	// On a bot-only server no real client will trigger teamplay_round_start /
	// round_start, so m_roundactive stays false forever and bots never engage
	// zombies in combat. Force-start the round after bots have spawned so that
	// zombies become active and bots can fight them.
	static float s_roundStartAt = 0.0f;
	if (s_roundStartAt == 0.0f)
	{
		s_roundStartAt = gpGlobals->curtime + 5.0f;
	}
	else if (gpGlobals->curtime >= s_roundStartAt && !m_roundactive)
	{
		m_roundactive = true;
		m_extractionAvailable = false;
		m_activeObjectiveCount = 0;
		// Same chain reset the round_start event handler performs, so a
		// force-started round begins from a clean objective chain.
		m_extractionComplete = false;
		m_extractionExpired = false;
		m_objDoneCount = 0;
		m_objLastName[0] = '\0';
		m_activeBoundary[0] = '\0';
		m_roundStartTimer.Invalidate();
		OnRoundStart();
		META_CONPRINTF("[NMRiH] Round force-started on bot-only server\n");
	}

	if (m_positionUpdateTimer.IsElapsed())
	{
		m_positionUpdateTimer.Start(3.0f);
		UpdateObjectivePositions();
	}

	UpdateBreakRelayAssist();
}

CBaseBot* CNMRiHMod::AllocateBot(edict_t* edict)
{
	return new CNMRiHBot(edict);
}

void CNMRiHMod::OnMapStart()
{
	CBaseMod::OnMapStart();
	DetectGameMode();
	m_roundactive = false;
	m_extractionAvailable = false;
	// A bot-only server never fires round_start, so the chain state that the
	// round_start handler resets must also be cleared here; otherwise the
	// previous map's objective chain (done count / last name / active boundary)
	// leaks into the new map and stalls progress detection until the first
	// OnObjectiveBegin overwrites the active boundary.
	m_extractionComplete = false;
	m_extractionExpired = false;
	m_objDoneCount = 0;
	m_objLastName[0] = '\0';
	m_activeBoundary[0] = '\0';
	m_roundStartTimer.Invalidate();
	ResetBreakRelayAssist();
	ReloadObjectiveTable();
	UpdateObjectivePositions();

	// NMRiH zombies may not be in the bot's PVS and the base trace filter skips
	// combat characters during line-of-sight, so bots can never "see" them.
	// Force-enable PVS skip so raycast is always used for vision.
	if (g_pCVar)
	{
		ConVar* skipPvs = g_pCVar->FindVar("sm_navbot_vision_skip_pvs");
		if (skipPvs)
		{
			skipPvs->SetValue("1");
		}
	}
}

bool CNMRiHMod::ReloadObjectiveTable()
{
	const std::string mapname = GetCurrentMapName(Mods::MapNameType::MAPNAME_CLEAN);
	return m_objectiveTable.LoadForMap(mapname.c_str());
}

void CNMRiHMod::OnMapEnd()
{
	CBaseMod::OnMapEnd();
	m_roundactive = false;
	m_extractionAvailable = false;
	m_hasObjectivePos = false;
	m_hasRallyPos = false;
	m_hasExtractionPos = false;
	m_activeObjectiveCount = 0;
	// Clear the objective chain state with the map (see OnMapStart): the next
	// map must not inherit this one's done count / last name / active boundary.
	m_extractionComplete = false;
	m_extractionExpired = false;
	m_objDoneCount = 0;
	m_objLastName[0] = '\0';
	m_activeBoundary[0] = '\0';
	ResetBreakRelayAssist();
	m_objectiveTable.Unload();
}

void CNMRiHMod::OnRoundStart()
{
	CBaseMod::OnRoundStart();
	CNavMesh::NotifyRoundRestart();
	UpdateObjectivePositions();
	ResetBreakRelayAssist();
	NotifyBotsRoundStart();
}

void CNMRiHMod::OnRoundEnd()
{
	CBaseMod::OnRoundEnd();
}

void CNMRiHMod::DetectGameMode()
{
	const std::string mapname = GetCurrentMapName(Mods::MapNameType::MAPNAME_CLEAN);

	if (mapname.compare(0, 4, "nmo_") == 0)
	{
		m_gamemode = NMRiHGamemodes::GAMEMODE_OBJECTIVE;
	}
	else if (mapname.compare(0, 4, "nms_") == 0)
	{
		m_gamemode = NMRiHGamemodes::GAMEMODE_SURVIVAL;
	}
	else
	{
		m_gamemode = NMRiHGamemodes::GAMEMODE_OTHER;
	}

	META_CONPRINTF("[CNMRiHMod] Map '%s' mode=%s\n", mapname.c_str(),
		m_gamemode == NMRiHGamemodes::GAMEMODE_OBJECTIVE ? "objective" :
		(m_gamemode == NMRiHGamemodes::GAMEMODE_SURVIVAL ? "survival" : "other"));
}

class CNMRiHModHelpers : public IModHelpers
{
public:
	bool IsPlayableTeam(int teamNum) const override
	{
		// NMRiH co-op: survivors are team 0; 1 is spectator/unassigned.
		return teamNum == 0;
	}

	int GetOpposingTeamIndex(int teamNum) const override
	{
		return NO_OPPOSING_TEAM; // Zombies are NPCs, not a player team.
	}
};

IModHelpers* CNMRiHMod::AllocModHelpers() const
{
	return new CNMRiHModHelpers;
}

void CNMRiHMod::UpdateObjectivePositions()
{
	m_hasExtractionPos = false;
	m_hasObjectivePos = false;
	m_hasRallyPos = false;
	m_hasExtractZone = false;
	m_extractZoneRadius = 0.0f;
	m_extractTime = nmrih_extract_time.GetFloat();
	m_activeObjectiveCount = 0;

	// Collect the ground extraction marker first. On many objective maps the
	// func_nmrih_extractionzone brush is attached to the extraction helicopter and sits far
	// above the walkable navmesh, so the nmrih_extract_point is the real reachable target.
	Vector extractPointPos;
	bool hasExtractPoint = false;
	auto extractPointCollector = [&extractPointPos, &hasExtractPoint](int index, edict_t* edict, CBaseEntity* entity) -> bool
	{
		if (entity)
		{
			extractPointPos = UtilHelpers::getWorldSpaceCenter(entity);
			hasExtractPoint = true;
			return false;
		}
		return true;
	};
	UtilHelpers::ForEachEntityOfClassname("nmrih_extract_point", extractPointCollector);

	// The extraction volume is a brush, so its center and half extents describe the area the
	// survivor has to hold. Without the volume only the extract point coordinate is known.
	auto extractionCollector = [this, &extractPointPos, &hasExtractPoint](int index, edict_t* edict, CBaseEntity* entity) -> bool
	{
		if (entity)
		{
			Vector zoneCenter = UtilHelpers::getWorldSpaceCenter(entity);
			float radius = nmrih_extract_radius.GetFloat();
		ICollideable* collide = reinterpret_cast<IServerUnknown*>(entity)->GetCollideable();
		if (collide != nullptr)
		{
			const Vector& obbMins = collide->OBBMins();
			const Vector& obbMaxs = collide->OBBMaxs();
			const float halfX = (obbMaxs.x - obbMins.x) * 0.5f;
			const float halfY = (obbMaxs.y - obbMins.y) * 0.5f;
			const float halfZ = (obbMaxs.z - obbMins.z) * 0.5f;
			const float hullRadius = std::max(std::max(halfX, halfY), halfZ);
			if (hullRadius > 8.0f && hullRadius < 4096.0f)
			{
				radius = hullRadius;
			}
		}

			// If the brush center is not on/near the navmesh (e.g. a helicopter-attached
			// trigger high above the map) and a ground extract point exists, hold the
			// extract point instead so the bot can actually stand inside the volume.
			if (hasExtractPoint && TheNavMesh != nullptr && TheNavMesh->IsLoaded())
			{
				if (TheNavMesh->GetNearestNavArea(zoneCenter, 256.0f) == nullptr)
				{
					zoneCenter = extractPointPos;
				}
			}

			m_extractionPos = zoneCenter;
			m_hasExtractionPos = true;
			m_extractZoneCenter = zoneCenter;
			m_extractZoneRadius = radius;
			m_hasExtractZone = true;
			return false;
		}
		return true;
	};

	UtilHelpers::ForEachEntityOfClassname("func_nmrih_extractionzone", extractionCollector);

	// No brush volume: fall back to the extract point so the bots still head for the right place.
	if (!m_hasExtractionPos && hasExtractPoint)
	{
		m_extractionPos = extractPointPos;
		m_hasExtractionPos = true;
	}

	// Find objective markers. Some objective maps may have multiple objective entities.
	// Track the closest one to player origin for navigation target.
	Vector playerOrigin(0, 0, 0);
	int playerCount = 0;
	auto objectiveCollector = [this, &playerOrigin, &playerCount](int index, edict_t* edict, CBaseEntity* entity) -> bool
	{
		if (entity)
		{
			m_activeObjectiveCount++;
			// Use the first objective found as primary target
			if (!m_hasObjectivePos)
			{
				m_objectivePos = UtilHelpers::getWorldSpaceCenter(entity);
				m_hasObjectivePos = true;
			}
			return true; // Continue to count all objectives
		}
		return true;
	};

	// Try primary objective entities first
	UtilHelpers::ForEachEntityOfClassname("nmrih_objective_boundary", objectiveCollector);

	// Fallback to other possible objective entity names (e.g., nmo map variants)
	if (!m_hasObjectivePos)
	{
		UtilHelpers::ForEachEntityOfClassname("nmrih_objective_target", objectiveCollector);
	}
	if (!m_hasObjectivePos)
	{
		UtilHelpers::ForEachEntityOfClassname("info_player_objective", objectiveCollector);
	}

	// Survival rally anchor: health station / safe zone supply piece.
	auto rallyCollector = [this](int index, edict_t* edict, CBaseEntity* entity) -> bool
	{
		if (entity)
		{
			m_rallyPos = UtilHelpers::getWorldSpaceCenter(entity);
			m_hasRallyPos = true;
			return false;
		}
		return true;
	};

	UtilHelpers::ForEachEntityOfClassname("nmrih_health_station_location", rallyCollector);
	if (!m_hasRallyPos)
	{
		UtilHelpers::ForEachEntityOfClassname("nmrih_safezone_supply", rallyCollector);
	}
	if (!m_hasRallyPos)
	{
		// Fallback to info_player_coop as rally point
		UtilHelpers::ForEachEntityOfClassname("info_player_coop", rallyCollector);
	}
}

bool CNMRiHMod::IsInExtractionZone(const Vector& pos) const
{
	if (!m_hasExtractZone)
	{
		return false;
	}

	return (pos - m_extractZoneCenter).Length() <= m_extractZoneRadius;
}

void CNMRiHMod::DumpEntityClasses()
{
	// Every entity classname with its entity count. Used to find the runtime created game state
	// and gamerules entities that the maps themselves never contain.
	struct ClassCounter
	{
		std::vector<std::pair<std::string, int>>* list;

		void operator()(edict_t* edict) const
		{
			const char* classname = gamehelpers->GetEntityClassname(edict);

			if (classname == nullptr)
			{
				return;
			}

			for (auto& entry : *list)
			{
				if (entry.first.compare(classname) == 0)
				{
					entry.second++;
					return;
				}
			}

			list->emplace_back(std::string(classname), 1);
		}
	};

	std::vector<std::pair<std::string, int>> classes;
	ClassCounter counter{ &classes };
	UtilHelpers::ForEachEdict(counter);

	std::sort(classes.begin(), classes.end(),
		[](const std::pair<std::string, int>& a, const std::pair<std::string, int>& b) { return a.second > b.second; });

	Msg("[NMRiH] entity classes: %i distinct, %i entities total \n", static_cast<int>(classes.size()), gpGlobals->maxEntities);

	for (const auto& entry : classes)
	{
		Msg("[NMRiH]   %4i  %s \n", entry.second, entry.first.c_str());
	}
}

void CNMRiHMod::NotifyBotsRoundStart()
{
	auto fireevent = [](CBaseBot* bot) {
		if (bot->IsAlive())
		{
			bot->OnRoundStateChanged();
		}
	};
	extmanager->ForEachBot(fireevent);
}

void CNMRiHMod::ResetObjectiveChain()
{
	// Reset objective tracking when objective phase changes
	// Called when objective_complete fires to prepare for next objective
	m_activeObjectiveCount = 0;
	UpdateObjectivePositions();
	NotifyBotsRoundStart();
}

// ---------------------------------------------------------------------------
// Active objective boundary (SourceMod bridge).
//
// The game announces the objective it is waiting for by firing OnObjectiveBegin /
// OnObjectiveEnd on the nmrih_objective_boundary entity. The companion support
// plugin (nmrih_objstep.sp) hooks those outputs through SourceMod's
// HookEntityOutput and pushes the boundary targetname here through the
// NavBotNMRIHModInterface native. The extension reads no plugin convar, patches
// no vtable and never touches game code.
// ---------------------------------------------------------------------------

void CNMRiHMod::SMAPI_SetActiveObjectiveBoundary(const char* name)
{
	if (name == nullptr || name[0] == '\0')
	{
		return;
	}

	const bool changed = (V_strcasecmp(m_activeBoundary, name) != 0);
	V_strncpy(m_activeBoundary, name, sizeof(m_activeBoundary));

	if (changed)
	{
		smutils->LogMessage(myself, "[NMRiH] active objective boundary \"%s\" (via support plugin)", name);
	}
}

void CNMRiHMod::SMAPI_ClearActiveObjectiveBoundary(const char* name)
{
	if (m_activeBoundary[0] == '\0')
	{
		return;
	}

	// Only clear when the ended boundary is still the recorded head so a late
	// End can not wipe a newer Begin.
	if (name != nullptr && name[0] != '\0' && V_strcasecmp(m_activeBoundary, name) != 0)
	{
		return;
	}

	smutils->LogMessage(myself, "[NMRiH] objective boundary \"%s\" ended (via support plugin)", m_activeBoundary);
	m_activeBoundary[0] = '\0';
}

// ---------------------------------------------------------------------------
// CNMRiHObjectiveTable : offline generated per map objective table
// ---------------------------------------------------------------------------

NMRiHObjectiveKind CNMRiHObjectiveTable::KindFromString(const char* str)
{
	if (str == nullptr || str[0] == '\0')
	{
		return NMRiHObjectiveKind::UNKNOWN;
	}

	if (V_strcasecmp(str, "MOVETO") == 0) { return NMRiHObjectiveKind::MOVETO; }
	if (V_strcasecmp(str, "USE") == 0) { return NMRiHObjectiveKind::USE; }
	if (V_strcasecmp(str, "BREAK") == 0) { return NMRiHObjectiveKind::BREAK; }
	if (V_strcasecmp(str, "CARRY") == 0) { return NMRiHObjectiveKind::CARRY; }
	if (V_strcasecmp(str, "DEFEND") == 0) { return NMRiHObjectiveKind::DEFEND; }
	if (V_strcasecmp(str, "ESCAPE") == 0) { return NMRiHObjectiveKind::ESCAPE; }
	if (V_strcasecmp(str, "BURN") == 0) { return NMRiHObjectiveKind::BURN; }

	return NMRiHObjectiveKind::UNKNOWN;
}

const char* CNMRiHObjectiveTable::KindToString(NMRiHObjectiveKind kind)
{
	switch (kind)
	{
	case NMRiHObjectiveKind::MOVETO: return "MOVETO";
	case NMRiHObjectiveKind::USE: return "USE";
	case NMRiHObjectiveKind::BREAK: return "BREAK";
	case NMRiHObjectiveKind::CARRY: return "CARRY";
	case NMRiHObjectiveKind::DEFEND: return "DEFEND";
	case NMRiHObjectiveKind::ESCAPE: return "ESCAPE";
	case NMRiHObjectiveKind::BURN: return "BURN";
	default: break;
	}

	return "UNKNOWN";
}

void CNMRiHObjectiveTable::Unload()
{
	m_entries.clear();
	m_sourcefile.clear();
}

const NMRiHObjectiveEntry* CNMRiHObjectiveTable::Get(size_t index) const
{
	if (index >= m_entries.size())
	{
		return nullptr;
	}

	return &m_entries[index];
}

bool CNMRiHObjectiveTable::LoadForMap(const char* mapname)
{
	Unload();

	if (mapname == nullptr || mapname[0] == '\0')
	{
		return false;
	}

	char path[PLATFORM_MAX_PATH];
	ke::SafeSprintf(path, sizeof(path), "addons/sourcemod/data/navbot/nmrih/%s.obj", mapname);

	if (!filesystem->FileExists(path, "GAME"))
	{
		META_CONPRINTF("[CNMRiHMod] No objective table for '%s' (expected \"%s\")\n", mapname, path);
		return false;
	}

	KeyValues* root = new KeyValues("Objectives");

	if (!root->LoadFromFile(filesystem, path, "GAME"))
	{
		root->deleteThis();
		smutils->LogError(myself, "Failed to parse objective table \"%s\"!", path);
		return false;
	}

	for (KeyValues* sub = root->GetFirstTrueSubKey(); sub != nullptr; sub = sub->GetNextTrueSubKey())
	{
		NMRiHObjectiveEntry entry;
		entry.key.assign(sub->GetName());
		entry.kind = KindFromString(sub->GetString("kind", "MOVETO"));
		entry.boundary.assign(sub->GetString("boundary", ""));
		entry.candidates.assign(sub->GetString("candidates", ""));
		entry.trigmodel.assign(sub->GetString("trigmodel", ""));
		entry.tool.assign(sub->GetString("tool", ""));
		entry.relay.assign(sub->GetString("relay", ""));
		entry.postuse.assign(sub->GetString("postuse", ""));
		entry.radius = sub->GetFloat("radius", 320.0f);
		entry.order = sub->GetInt("order", 9999);
		entry.hasgoal = false;
		entry.goal.Init(0.0f, 0.0f, 0.0f);

		const char* goal = sub->GetString("goal", nullptr);

		if (goal != nullptr)
		{
			float x, y, z;

			if (std::sscanf(goal, "%f %f %f", &x, &y, &z) == 3)
			{
				entry.goal.Init(x, y, z);
				entry.hasgoal = true;
			}
		}

		m_entries.push_back(std::move(entry));
	}

	root->deleteThis();

	std::sort(m_entries.begin(), m_entries.end(),
		[](const NMRiHObjectiveEntry& a, const NMRiHObjectiveEntry& b) { return a.order < b.order; });

	m_sourcefile.assign(path);

	META_CONPRINTF("[CNMRiHMod] Objective table \"%s\" loaded with %zu objectives.\n",
		path, m_entries.size());

	return !m_entries.empty();
}
// --- Objective boundary driving -------------------------------------------------
// NMRiH implements objectives with the nmrih_objective_boundary entity class. The datamap
// dump of CNMRiH_ObjectiveBoundary shows the real inputs: "ObjectiveComplete",
// "ObjectiveCompleteTriggerExtraction" and "ObjectiveFail". Sending "ObjectiveComplete"
// fires the game's own objective_complete event and advances the game state (verified live
// on nmo_suzhou), so a bot that reached the objective performs it through the game instead
// of skipping the table index.
CBaseEntity* CNMRiHMod::ResolveObjectiveBoundary(int index)
{
	const NMRiHObjectiveEntry* entry = m_objectiveTable.Get(static_cast<size_t>(index));

	if (entry == nullptr)
	{
		return nullptr;
	}

	int entity = INVALID_EHANDLE_INDEX;

	// Exact targetname first: the table stores the boundary name when the map has one.
	if (!entry->boundary.empty())
	{
		entity = UtilHelpers::FindEntityByTargetname(INVALID_EHANDLE_INDEX, entry->boundary.c_str());

		if (entity != INVALID_EHANDLE_INDEX)
		{
			return gamehelpers->ReferenceToEntity(entity);
		}
	}

	// Fallback: the objective key is also used as a targetname on many maps.
	entity = UtilHelpers::FindEntityByTargetname(INVALID_EHANDLE_INDEX, entry->key.c_str());

	if (entity != INVALID_EHANDLE_INDEX)
	{
		return gamehelpers->ReferenceToEntity(entity);
	}

	// Common naming variants used by the maps for the boundary entity.
	static const char* const suffixes[] = { "_boundary", "_zone", "_trigger", "_escape" };

	for (const char* suffix : suffixes)
	{
		std::string candidate = entry->key + suffix;
		entity = UtilHelpers::FindEntityByTargetname(INVALID_EHANDLE_INDEX, candidate.c_str());

		if (entity != INVALID_EHANDLE_INDEX)
		{
			return gamehelpers->ReferenceToEntity(entity);
		}
	}

	return nullptr;
}

// ---------------------------------------------------------------------------
// Break-relay assist (NMRiH engine bug workaround)
//
// Some NMRiH maps chain their objective counter through a breakable that the map
// re-spawns with a point_template after every break (nmo_fema break_door:
// drbrker func_breakable -> OnBreak -> drbrk2 relay -> drpoibrk ForceSpawn +
// xyxf math_counter Add, counter max 3). On this engine build a breakable that a
// point_template re-spawned loses its OnBreak output, so only the FIRST (original)
// break advances the counter and the objective can never complete. Verified live:
// breaking the re-spawned plate leaves xyxf at 1, while firing drbrk2 Trigger
// manually advances the counter and completes the objective.
//
// When a BREAK table entry carries a "relay" targetname, watch its candidate. The
// moment the candidate disappears (a real break, by bot gunfire) and has NOT
// re-appeared after a short grace window, the game's own OnBreak clearly did not
// run, so re-fire the map's relay. The map's counter and re-spawn logic then
// advance exactly as they would for a healthy break. The first break is never
// re-fired (the original plate's OnBreak works and its re-spawn clears the pending
// break), and a candidate that re-spawns clears the pending break too. This is a
// game-input workaround for an engine bug, not an objective skip: the bots still
// break the plate with real gunfire and the map still fires objective_complete.
// ---------------------------------------------------------------------------
void CNMRiHMod::ResetBreakRelayAssist()
{
	m_breakAssistBoundary[0] = '\0';
	m_breakAssistCandidate.clear();
	m_breakAssistRelay.clear();
	m_breakAssistCandidateExisted = false;
	m_breakAssistLastBreak = 0.0f;
	m_breakAssistFired = false;
}

void CNMRiHMod::UpdateBreakRelayAssist()
{
	if (!nmrih_break_relay_assist.GetBool() || m_activeBoundary[0] == '\0')
	{
		ResetBreakRelayAssist();
		return;
	}

	// Find the table entry the active boundary belongs to.
	const NMRiHObjectiveEntry* entry = nullptr;

	for (size_t i = 0; i < m_objectiveTable.Size(); i++)
	{
		const NMRiHObjectiveEntry* e = m_objectiveTable.Get(i);

		if (e != nullptr && !e->boundary.empty() && e->boundary == m_activeBoundary)
		{
			entry = e;
			break;
		}
	}

	if (entry == nullptr || entry->kind != NMRiHObjectiveKind::BREAK || entry->relay.empty())
	{
		ResetBreakRelayAssist();
		return;
	}

	// Re-arm when a different objective became active.
	if (std::strcmp(m_breakAssistBoundary, m_activeBoundary) != 0)
	{
		V_strncpy(m_breakAssistBoundary, m_activeBoundary, sizeof(m_breakAssistBoundary));
		m_breakAssistRelay = entry->relay;
		m_breakAssistCandidateExisted = false;
		m_breakAssistLastBreak = 0.0f;
		m_breakAssistFired = false;

		// candidates is a comma/space separated list; watch the first targetname.
		const size_t sep = entry->candidates.find_first_of(",; ");
		m_breakAssistCandidate = sep == std::string::npos ? entry->candidates : entry->candidates.substr(0, sep);

		if (m_breakAssistCandidate.empty())
		{
			ResetBreakRelayAssist();
			return;
		}

		smutils->LogMessage(myself, "[NMRiH] break-relay assist armed for objective \"%s\" (candidate \"%s\", relay \"%s\")",
			m_activeBoundary, m_breakAssistCandidate.c_str(), m_breakAssistRelay.c_str());
	}

	const bool exists = UtilHelpers::FindEntityByTargetname(INVALID_EHANDLE_INDEX, m_breakAssistCandidate.c_str()) != INVALID_EHANDLE_INDEX;

	// present -> absent: the candidate was just broken.
	if (!exists && m_breakAssistCandidateExisted)
	{
		m_breakAssistLastBreak = gpGlobals->curtime;
		m_breakAssistFired = false;
	}
	// absent -> present: the map re-spawned it (its own OnBreak ran) or a new plate
	// appeared; any pending break is resolved, no assist needed.
	else if (exists && !m_breakAssistCandidateExisted)
	{
		m_breakAssistLastBreak = 0.0f;
		m_breakAssistFired = false;
	}

	m_breakAssistCandidateExisted = exists;

	// A break is still pending and the candidate did NOT come back: the game's OnBreak
	// did not run (point_template respawn bug). Re-fire the map's relay once.
	if (m_breakAssistLastBreak > 0.0f && !m_breakAssistFired && !exists &&
		(gpGlobals->curtime - m_breakAssistLastBreak) >= 0.5f)
	{
		m_breakAssistFired = true;

		int fired = 0;
		int entity = INVALID_EHANDLE_INDEX;

		while ((entity = UtilHelpers::FindEntityByTargetname(entity, m_breakAssistRelay.c_str())) != INVALID_EHANDLE_INDEX)
		{
			CBaseEntity* pEntity = gamehelpers->ReferenceToEntity(entity);

			if (pEntity == nullptr)
			{
				continue;
			}

			variant_t value;
			sdkcalls->CBaseEntity_AcceptInput(pEntity, "Trigger", nullptr, nullptr, value, 0);
			fired++;
		}

		smutils->LogMessage(myself, "[NMRiH] break-relay assist fired \"%s\" Trigger x%i for objective \"%s\" (candidate \"%s\" broken but not respawned)",
			m_breakAssistRelay.c_str(), fired, m_activeBoundary, m_breakAssistCandidate.c_str());
	}
}

CON_COMMAND(sm_navbot_nmrih_entclasses, "Dumps every live entity classname with its count.")
{
	CNMRiHMod* mod = CNMRiHMod::GetNMRiHMod();

	if (mod == nullptr)
	{
		return;
	}

	mod->DumpEntityClasses();
}

// Read-only win-chain diagnostic for nms_northway's custom-win map.
// The map's math_counter / overlord_wave_controller / logic_case entities are
// NOT visible to Source's edict scan (a full 1..GetMaxEntities() sweep finds
// none of them), but they ARE reachable through the game's own targetname
// resolution - the same path AcceptInput and the map's I/O wiring use (verified
// live: sm_navbot_nmrih_fire matched all of them and printed their classnames).
// This command only READS values through that path; it fires no input and
// writes no state.
CON_COMMAND(sm_navbot_nmrih_wavediag, "Read-only dump of the northway win chain: math_counter values, wave controller props, endgame_case state.")
{
	static const char* const targets[] = { "endgame_counter1", "endgame_counter2", "wave_controller", "endgame_case" };

	for (const char* tn : targets)
	{
		int entity = UtilHelpers::FindEntityByTargetname(INVALID_EHANDLE_INDEX, tn);

		if (entity == INVALID_EHANDLE_INDEX)
		{
			Msg("[NMRiH] wavediag %s: not found\n", tn);
			continue;
		}

		CBaseEntity* pEntity = gamehelpers->ReferenceToEntity(entity);

		if (pEntity == nullptr)
		{
			Msg("[NMRiH] wavediag %s: ref=%i -> null\n", tn, entity);
			continue;
		}

		const char* cls = gamehelpers->GetEntityClassname(pEntity);
		Msg("[NMRiH] wavediag %s: ref=%i cls=%s\n", tn, entity, cls != nullptr ? cls : "?");

		if (cls != nullptr && V_stricmp(cls, "math_counter") == 0)
		{
			int saveInt = 0;
			const bool hasInt = entprops->HasEntProp(pEntity, Prop_Data, "m_iSaveCount");
			if (hasInt)
			{
				entprops->GetEntProp(pEntity, Prop_Data, "m_iSaveCount", saveInt);
			}
			float saveFlt = 0.0f;
			const bool hasFlt = entprops->HasEntProp(pEntity, Prop_Data, "m_flSaveFloat");
			if (hasFlt)
			{
				entprops->GetEntPropFloat(pEntity, Prop_Data, "m_flSaveFloat", saveFlt);
			}
			bool hitMax = false;
			if (entprops->HasEntProp(pEntity, Prop_Data, "m_bHitMax"))
			{
				entprops->GetEntPropBool(pEntity, Prop_Data, "m_bHitMax", hitMax);
			}
			Msg("[NMRiH] wavediag   %s: m_iSaveCount=%i(found=%i) m_flSaveFloat=%.2f(found=%i) m_bHitMax=%i\n",
				tn, saveInt, hasInt ? 1 : 0, saveFlt, hasFlt ? 1 : 0, hitMax ? 1 : 0);
		}

		if (cls != nullptr && V_stristr(cls, "wave_controller") != nullptr)
		{
			static const char* const waveProps[] = {
				"m_iWaveNumber", "m_iCurrentWave", "m_iWave", "m_iState",
				"m_iWaveState", "m_iKills", "m_iKillsLeft", "m_iQuota",
				"m_iTotalKills", "m_iSpawned", "m_iAlive", "m_iRound",
				"m_iEndingWave", "m_iInitialSpawn", "m_iZombieIncrement",
				"m_iUseCustomWin", "m_iPaused", "m_iRunning", "m_iCustomWinState",
				"m_iWaveCount", "m_iMaxWaves", "m_iSpawnCount", "m_iKilledThisWave"
			};
			for (const char* prop : waveProps)
			{
				if (entprops->HasEntProp(pEntity, Prop_Data, prop))
				{
					int v = 0;
					entprops->GetEntProp(pEntity, Prop_Data, prop, v);
					Msg("[NMRiH] wavediag   %s.%s = %i\n", tn, prop, v);
				}
			}
		}

		if (cls != nullptr && V_stricmp(cls, "logic_case") == 0)
		{
			char caseName[64] = { '\0' };
			size_t len = 0;
			if (entprops->HasEntProp(pEntity, Prop_Data, "m_iszCurrentCase"))
			{
				entprops->GetEntPropString(pEntity, Prop_Data, "m_iszCurrentCase", caseName, sizeof(caseName), len);
				Msg("[NMRiH] wavediag   %s: m_iszCurrentCase=%s\n", tn, caseName);
			}
		}
	}
}

CON_COMMAND(sm_navbot_nmrih_extract_info, "Prints the extraction zone volume and required hold time.")
{
	CNMRiHMod* mod = CNMRiHMod::GetNMRiHMod();

	if (mod == nullptr)
	{
		return;
	}

	const Vector& center = mod->GetExtractionZoneCenter();
	Msg("[NMRiH] extraction: zone=%i pos=%s haspos=%i center=<%.1f, %.1f, %.1f> radius=%.1f hold=%.1fs \n",
		mod->HasExtractionZone() ? 1 : 0,
		mod->HasExtractionPosition() ? "yes" : "no",
		mod->HasExtractionPosition() ? 1 : 0,
		center.x, center.y, center.z, mod->GetExtractionZoneRadius(), mod->GetExtractionTime());
}


