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

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

// MSVC x86 passes `this` in ECX (__thiscall / __fastcall hook entry).
// Linux x86/x64 and Windows x64 pass the explicit void* first argument via
// their native C++ ABI, so no calling-convention keyword is used there.
#if defined(_WIN32) && !defined(_WIN64)
#define NMRIH_WIN32_X86 1
#define NMRIH_THISCALL __thiscall
#else
#define NMRIH_THISCALL
#endif

// Temporarily make a code/vtable region writable across platforms.
static bool NMRiHMakeWritable(void* addr, size_t len, unsigned long& oldprotect)
{
#ifdef _WIN32
	DWORD old = 0;
	if (!VirtualProtect(addr, len, PAGE_EXECUTE_READWRITE, &old))
	{
		return false;
	}
	oldprotect = old;
	return true;
#else
	oldprotect = PROT_READ | PROT_WRITE | PROT_EXEC;
	const long pageSize = sysconf(_SC_PAGESIZE);
	const uintptr_t page = reinterpret_cast<uintptr_t>(addr) & ~(static_cast<uintptr_t>(pageSize) - 1);
	const size_t span = (reinterpret_cast<uintptr_t>(addr) + len) - page;
	return mprotect(reinterpret_cast<void*>(page), span, PROT_READ | PROT_WRITE | PROT_EXEC) == 0;
#endif
}

static void NMRiHRestoreProtection(void* addr, size_t len, unsigned long oldprotect)
{
#ifdef _WIN32
	DWORD old = 0;
	VirtualProtect(addr, len, static_cast<DWORD>(oldprotect), &old);
#else
	(void)oldprotect;
	// NMRiH vtables live in .data.rel.ro, which is read-only after relocation.
	const long pageSize = sysconf(_SC_PAGESIZE);
	const uintptr_t page = reinterpret_cast<uintptr_t>(addr) & ~(static_cast<uintptr_t>(pageSize) - 1);
	const size_t span = (reinterpret_cast<uintptr_t>(addr) + len) - page;
	mprotect(reinterpret_cast<void*>(page), span, PROT_READ);
	__builtin___clear_cache(static_cast<char*>(addr), static_cast<char*>(addr) + len);
#endif
}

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

static ConVar nmrih_acceptinput_slot("sm_navbot_nmrih_acceptinput_slot", "-1", FCVAR_GAMEDLL,
	"NMRiH CBaseEntity::AcceptInput vtable slot override (-1 = gamedata 'AcceptInput').");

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
	// Fires during round initialization right BEFORE the objective boundary burst
	// (ObjectiveBegin/ObjectiveEnd on every nmrih_objective_boundary). Installing the
	// AcceptInput hook from this event beats the burst even when the extension's
	// game-frame Update() does not get a tick during level init (observed: burst and
	// hook install in the same second, install 15s late).
	ListenForGameEvent("nmrih_round_begin");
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

	if (std::strcmp(name, "nmrih_round_begin") == 0)
	{
		// One-shot (guarded inside): the boundary vtable must be patched before the
		// ObjectiveBegin burst that follows this event within the same frame.
		if (m_gamemode == NMRiHGamemodes::GAMEMODE_OBJECTIVE)
		{
			InstallBoundaryInputHook();
			InstallObjectiveOutputHook();
		}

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

	// Patch the boundary AcceptInput vtable as soon as the map has spawned a
	// boundary (one-time: the vtable lives in the game module and survives map
	// changes within the same server process). InstallObjectiveOutputHook()
	// re-verifies each call: if another detour overwrote our jump it re-chains.
	if (m_gamemode == NMRiHGamemodes::GAMEMODE_OBJECTIVE)
	{
		InstallBoundaryInputHook();
		InstallObjectiveOutputHook();
	}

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
		m_roundStartTimer.Invalidate();
		OnRoundStart();
		META_CONPRINTF("[NMRiH] Round force-started on bot-only server\n");
	}

	if (m_positionUpdateTimer.IsElapsed())
	{
		m_positionUpdateTimer.Start(3.0f);
		UpdateObjectivePositions();
	}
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
	m_roundStartTimer.Invalidate();
	ReloadObjectiveTable();
	UpdateObjectivePositions();

	// Earliest possible AcceptInput patch attempt: map entities (including the
	// objective boundaries) are spawned before OnMapStart. If none is reachable
	// yet, the nmrih_round_begin handler and Update() retry.
	// The FireOutput detour needs no entity, so OnMapStart is already early
	// enough to catch the round-start ObjectiveBegin burst.
	if (m_gamemode == NMRiHGamemodes::GAMEMODE_OBJECTIVE)
	{
		InstallBoundaryInputHook();
		InstallObjectiveOutputHook();
	}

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
	m_objectiveTable.Unload();
}

void CNMRiHMod::OnRoundStart()
{
	CBaseMod::OnRoundStart();
	CNavMesh::NotifyRoundRestart();
	UpdateObjectivePositions();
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

	// The extraction volume is a brush, so its center and half extents describe the area the
	// survivor has to hold. Without the volume only the extract point coordinate is known.
	auto extractionCollector = [this](int index, edict_t* edict, CBaseEntity* entity) -> bool
	{
		if (entity)
		{
			m_extractionPos = UtilHelpers::getWorldSpaceCenter(entity);
			m_hasExtractionPos = true;
			m_extractZoneCenter = m_extractionPos;

			// The brush extents are not reachable from here (CBaseEntity is only forward declared
			// in this translation unit), so the hold volume uses a configurable radius around the
			// brush center. 256 units covers the nmo_suzhou extraction brush.
			m_extractZoneRadius = nmrih_extract_radius.GetFloat();

			m_hasExtractZone = true;
			return false;
		}
		return true;
	};

	UtilHelpers::ForEachEntityOfClassname("func_nmrih_extractionzone", extractionCollector);

	// nmrih_extract_point is a separate entity from the brush; use it when the map has no brush
	// volume so the bots still head for the right place.
	if (!m_hasExtractionPos)
	{
		auto extractPointCollector = [this](int index, edict_t* edict, CBaseEntity* entity) -> bool
		{
			if (entity)
			{
				m_extractionPos = UtilHelpers::getWorldSpaceCenter(entity);
				m_hasExtractionPos = true;
				return false;
			}
			return true;
		};

		UtilHelpers::ForEachEntityOfClassname("nmrih_extract_point", extractPointCollector);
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
// Boundary AcceptInput hook.
//
// The game announces the objective it is waiting for by sending ObjectiveBegin /
// ObjectiveEnd to the nmrih_objective_boundary entity (the boundary reacts by
// firing its OnObjectiveBegin output, which the support plugin mirrors into a
// display convar). CBaseEntity::AcceptInput's vtable slot comes from gamedata
// (navbot.games / sdktools.games) - the same offset SDKTools and this extension
// use to CALL it - so patching the boundary class's vtable slot observes every
// input the game routes to a boundary
// without hooking engine code or reading any sm_nmsr_obj_* convar.
// ---------------------------------------------------------------------------

using AcceptInputFn = bool(NMRIH_THISCALL*)(void* pThis, const char* szInputName, CBaseEntity* pActivator, CBaseEntity* pCaller, variant_t value, int outputID);

static AcceptInputFn s_origAcceptInput = nullptr;
static bool s_acceptInputHookDone = false;

static bool BoundaryAcceptInputCore(void* pThis, const char* szInputName, CBaseEntity* pActivator, CBaseEntity* pCaller, variant_t value, int outputID)
{
	if (pThis != nullptr && szInputName != nullptr &&
		(V_strcasecmp(szInputName, "ObjectiveBegin") == 0 || V_strcasecmp(szInputName, "ObjectiveEnd") == 0))
	{
		CNMRiHMod* mod = CNMRiHMod::GetNMRiHMod();

		if (mod != nullptr)
		{
			mod->NotifyBoundaryInput(szInputName, reinterpret_cast<CBaseEntity*>(pThis));
		}
	}

	// Always continue into the real handler: the input must reach the boundary.
	if (s_origAcceptInput != nullptr)
	{
		return s_origAcceptInput(pThis, szInputName, pActivator, pCaller, value, outputID);
	}

	return false;
}

#if defined(NMRIH_WIN32_X86)
// MSVC x86 __thiscall slot: ECX = pThis, first stack arg = szInputName.
// __fastcall with a dummy EDX parameter leaves the stack arguments in place.
static bool __fastcall HookedBoundaryAcceptInput(void* pThis, void* /*edxUnused*/, const char* szInputName, CBaseEntity* pActivator, CBaseEntity* pCaller, variant_t value, int outputID)
{
	return BoundaryAcceptInputCore(pThis, szInputName, pActivator, pCaller, value, outputID);
}
#else
// Linux x86/x64 and Windows x64: explicit pThis is the first ABI argument.
static bool HookedBoundaryAcceptInput(void* pThis, const char* szInputName, CBaseEntity* pActivator, CBaseEntity* pCaller, variant_t value, int outputID)
{
	return BoundaryAcceptInputCore(pThis, szInputName, pActivator, pCaller, value, outputID);
}
#endif

void CNMRiHMod::NotifyBoundaryInput(const char* inputName, CBaseEntity* boundary, const char* source)
{
	if (boundary == nullptr || inputName == nullptr)
	{
		return;
	}

	char targetname[128] = { '\0' };
	size_t len = 0;

	if (!entprops->GetEntPropString(boundary, Prop_Data, "m_iName", targetname, sizeof(targetname), len) ||
		targetname[0] == '\0')
	{
		return;
	}

	const char* via = (source != nullptr) ? source : "AcceptInput";

	if (V_strcasecmp(inputName, "ObjectiveBegin") == 0)
	{
		// The ObjectiveBegin input and the OnObjectiveBegin output it produces
		// both land here for the same objective; only log when the head changes.
		const bool changed = (V_strcasecmp(m_activeBoundary, targetname) != 0);
		V_strncpy(m_activeBoundary, targetname, sizeof(m_activeBoundary));

		if (changed)
		{
			smutils->LogMessage(myself, "[NMRiH] active objective boundary \"%s\" (ObjectiveBegin via %s)", targetname, via);
		}
	}
	else if (V_strcasecmp(inputName, "ObjectiveEnd") == 0)
	{
		// The old boundary ends before the next one begins; only clear when it is
		// still the recorded head so a late End can not wipe a newer Begin.
		if (V_strcasecmp(m_activeBoundary, targetname) == 0)
		{
			m_activeBoundary[0] = '\0';
			smutils->LogMessage(myself, "[NMRiH] objective boundary \"%s\" ended (via %s)", targetname, via);
		}
	}
}

void CNMRiHMod::InstallBoundaryInputHook()
{
	if (s_acceptInputHookDone)
	{
		return;
	}

	const int idx = UtilHelpers::FindEntityByClassname(-1, "nmrih_objective_boundary");

	if (idx == INVALID_EHANDLE_INDEX)
	{
		// No boundary spawned yet: retry on the next update.
		return;
	}

	CBaseEntity* boundary = gamehelpers->ReferenceToEntity(idx);

	if (boundary == nullptr)
	{
		return;
	}

	void** vtable = *reinterpret_cast<void***>(boundary);
	int overrideSlot = nmrih_acceptinput_slot.GetInt();
	int slotIndex = (overrideSlot >= 0 && overrideSlot < 1024)
		? overrideSlot
		: UtilHelpers::gamedata::GetVTableSlot("AcceptInput");

	if (vtable == nullptr || slotIndex < 0 || slotIndex >= 1024 || vtable[slotIndex] == nullptr)
	{
		s_acceptInputHookDone = true;
		smutils->LogError(myself, "[NMRiH] AcceptInput gamedata vtable slot unavailable; boundary input hook disabled.");
		return;
	}

	void* fn = vtable[slotIndex];
	unsigned long oldprotect = 0;

	if (!NMRiHMakeWritable(&vtable[slotIndex], sizeof(void*), oldprotect))
	{
		s_acceptInputHookDone = true;
		smutils->LogError(myself, "[NMRiH] Could not make the boundary vtable writable; boundary input hook disabled.");
		return;
	}

	s_origAcceptInput = reinterpret_cast<AcceptInputFn>(fn);
	vtable[slotIndex] = reinterpret_cast<void*>(&HookedBoundaryAcceptInput);
	NMRiHRestoreProtection(&vtable[slotIndex], sizeof(void*), oldprotect);
	s_acceptInputHookDone = true;

	smutils->LogMessage(myself, "[NMRiH] boundary AcceptInput hooked (entity #%i vtable %p, slot%d %p -> %p).",
		idx, vtable, slotIndex, fn, reinterpret_cast<void*>(&HookedBoundaryAcceptInput));
}

// ---------------------------------------------------------------------------
// CBaseEntityOutput::FireOutput detour (MSVC x86 only)
//
// The naked detour relies on MSVC's __thiscall stack layout and x86 inline
// assembly (five stack dwords for variant_t). On other platforms objective
// outputs are observed through the AcceptInput vtable hook and SourceMod's
// HookEntityOutput; the stub below disables this detour safely.
//
// The AcceptInput vtable patch above needs a live boundary instance, but the
// round-start burst of ObjectiveBegin inputs fires before any vtable can be
// patched (boundaries are (re)created during round init, and the game frame
// Update() does not run until seconds later - observed twice). FireOutput is
// resolved from the sdktools.games signature instead, which needs no entity
// instance, so the hook installs at OnMapStart: before force-start, before the
// burst. The boundary answers ObjectiveBegin by firing its OnObjectiveBegin
// output; that output dispatch goes through FireOutput and is observed here.
//
// SourceMod already detours FireOutput for HookEntityOutput (the support
// plugin's display convar). When that patch is present this hook chains into
// it so those callbacks keep firing; the jump is re-verified on every install
// attempt so an overwrite heals on the next call.
// ---------------------------------------------------------------------------

static bool s_fireOutputHookDone = false;

#if defined(NMRIH_WIN32_X86)

static void* s_fireOutputTrampoline = nullptr;
static unsigned char* s_fireOutputFn = nullptr;

static const unsigned char kFireOutputPristine[17] = {
	0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x40, 0x01, 0x00, 0x00,
	0x53, 0x8B, 0x5D, 0x20, 0x8B, 0xC1, 0x56, 0x57
};

// SourceMod replaces the first 9 bytes (three complete instructions) with a
// 5-byte JMP plus 4 NOPs; this is the untouched tail that follows.
static const unsigned char kFireOutputPatchedTail[8] = {
	0x53, 0x8B, 0x5D, 0x20, 0x8B, 0xC1, 0x56, 0x57
};

// Last-resort address lookup: scan the game module for either the pristine
// prologue or SourceMod's patched form. Used when the gamedata signature was
// resolved after SourceMod already patched the function (the scan then fails
// and GetMemSig hands back NULL).
static unsigned char* FindFireOutputInGameModule()
{
	HMODULE mod = GetModuleHandleA("server.dll");

	if (mod == nullptr)
	{
		return nullptr;
	}

	auto* base = reinterpret_cast<unsigned char*>(mod);
	auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);

	if (dos->e_magic != IMAGE_DOS_SIGNATURE)
	{
		return nullptr;
	}

	auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);

	if (nt->Signature != IMAGE_NT_SIGNATURE)
	{
		return nullptr;
	}

	const size_t size = nt->OptionalHeader.SizeOfImage;

	for (size_t i = 0; i + sizeof(kFireOutputPristine) <= size; i++)
	{
		if (std::memcmp(base + i, kFireOutputPristine, sizeof(kFireOutputPristine)) == 0)
		{
			return base + i;
		}
	}

	for (size_t i = 0; i + 9 + sizeof(kFireOutputPatchedTail) <= size; i++)
	{
		if (base[i] == 0xE9 &&
			base[i + 5] == 0x90 && base[i + 6] == 0x90 &&
			base[i + 7] == 0x90 && base[i + 8] == 0x90 &&
			std::memcmp(base + i + 9, kFireOutputPatchedTail, sizeof(kFireOutputPatchedTail)) == 0)
		{
			return base + i;
		}
	}

	return nullptr;
}

// Called (cdecl) from the naked detour on every entity output in the game, so
// the classname pre-filter keeps the datamap walk off the hot path.
static void __cdecl FireOutputNotifyHelper(void* self, CBaseEntity* pActivator, CBaseEntity* pCaller)
{
	CBaseEntity* entity = nullptr;

	if (pCaller != nullptr)
	{
		const char* cls = gamehelpers->GetEntityClassname(pCaller);

		if (cls != nullptr && V_strcasecmp(cls, "nmrih_objective_boundary") == 0)
		{
			entity = pCaller;
		}
	}

	if (entity == nullptr && pActivator != nullptr)
	{
		const char* cls = gamehelpers->GetEntityClassname(pActivator);

		if (cls != nullptr && V_strcasecmp(cls, "nmrih_objective_boundary") == 0)
		{
			entity = pActivator;
		}
	}

	if (entity == nullptr)
	{
		return;
	}

	// Resolve which output field this CBaseEntityOutput instance is - the same
	// walk SourceMod's FindOutputName does: owner entity + field offset == self.
	const char* outputName = nullptr;
	datamap_t* map = gamehelpers->GetDataMap(entity);

	while (map != nullptr && outputName == nullptr)
	{
		for (int i = 0; i < map->dataNumFields; i++)
		{
			typedescription_t* td = &map->dataDesc[i];

			if ((td->flags & FTYPEDESC_OUTPUT) == 0)
			{
				continue;
			}

			const auto* field = reinterpret_cast<const unsigned char*>(entity) + UtilHelpers::sdkcompat::GetTypeDescOffset(td);

			if (field == reinterpret_cast<const unsigned char*>(self))
			{
				outputName = td->externalName;
				break;
			}
		}

		map = map->baseMap;
	}

	if (outputName == nullptr)
	{
		return;
	}

	CNMRiHMod* mod = CNMRiHMod::GetNMRiHMod();

	if (mod == nullptr)
	{
		return;
	}

	if (V_strcasecmp(outputName, "OnObjectiveBegin") == 0)
	{
		mod->NotifyBoundaryInput("ObjectiveBegin", entity, "FireOutput");
	}
	else if (V_strcasecmp(outputName, "OnObjectiveEnd") == 0)
	{
		mod->NotifyBoundaryInput("ObjectiveEnd", entity, "FireOutput");
	}
}

// x86 thiscall entry: ECX = CBaseEntityOutput*, the variant_t value arrives as
// five stack dwords (MSVC splits the by-value struct that way - see SDKTools'
// DETOUR_DECL_MEMBER8), then pActivator, pCaller and fDelay. Preserve the
// registers the real prologue reads (ECX for `mov eax,ecx`), notify, then
// continue into the trampoline with the stack exactly as on entry.
void __declspec(naked) HookedFireOutput()
{
	__asm
	{
		push eax
		push ecx
		push edx

		// pCaller: [esp0+0x1C]; 12 bytes pushed -> [esp+0x28]
		mov eax, dword ptr [esp + 0x28]
		push eax
		// pActivator: [esp0+0x18]; 16 bytes pushed -> [esp+0x28]
		mov eax, dword ptr [esp + 0x28]
		push eax
		// saved this: [esp0-8]; 20 bytes pushed -> [esp+12]
		push dword ptr [esp + 12]
		call FireOutputNotifyHelper
		add esp, 12

		pop edx
		pop ecx
		pop eax

		jmp dword ptr [s_fireOutputTrampoline]
	}
}

void CNMRiHMod::InstallObjectiveOutputHook()
{
	unsigned char* fn = nullptr;

	// Primary: the official gamedata signature (resolved when this extension
	// loaded the sdktools.games file). May be NULL if SourceMod had already
	// patched FireOutput by then - the scan below covers that case.
	SourceMod::IGameConfig* gamedata = extension->GetSDKToolsGameData();
	void* sigAddr = nullptr;

	if (gamedata != nullptr && gamedata->GetMemSig("FireOutput", &sigAddr) && sigAddr != nullptr)
	{
		auto* p = static_cast<unsigned char*>(sigAddr);

		if (p[0] == 0x55 || p[0] == 0xE9)
		{
			fn = p;
		}
	}

	if (fn == nullptr)
	{
		fn = FindFireOutputInGameModule();
	}

	if (fn == nullptr)
	{
		s_fireOutputHookDone = true;
		smutils->LogError(myself, "[NMRiH] FireOutput address not found; objective output hook disabled.");
		return;
	}

	// Already installed by us? Re-verify: SourceMod may have overwritten our
	// jump after the fact; if so, re-chain below.
	if (s_fireOutputHookDone && s_fireOutputFn == fn && fn[0] == 0xE9)
	{
		const int32_t rel = *reinterpret_cast<int32_t*>(fn + 1);

		if (reinterpret_cast<intptr_t>(fn) + 5 + rel == reinterpret_cast<intptr_t>(&HookedFireOutput))
		{
			return;
		}
	}

	void* tramp = VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);

	if (tramp == nullptr)
	{
		s_fireOutputHookDone = true;
		smutils->LogError(myself, "[NMRiH] Could not allocate the FireOutput trampoline; objective output hook disabled.");
		return;
	}

	bool chainedToSm = false;

	if (fn[0] == 0xE9)
	{
		// SourceMod's output detour owns the prologue: chain into it so its
		// HookEntityOutput callbacks (support plugin display) keep firing.
		const int32_t rel = *reinterpret_cast<int32_t*>(fn + 1);
		const auto target = reinterpret_cast<intptr_t>(fn) + 5 + rel;
		auto* t = static_cast<unsigned char*>(tramp);
		t[0] = 0xE9;
		*reinterpret_cast<int32_t*>(t + 1) = static_cast<int32_t>(target - (reinterpret_cast<intptr_t>(tramp) + 5));
		chainedToSm = true;
	}
	else
	{
		// Pristine prologue: reproduce the first instructions (push ebp;
		// mov ebp,esp; sub esp,0x140 - 9 bytes, the same window SourceMod
		// itself consumes) and continue at fn+9.
		std::memcpy(tramp, fn, 9);
		auto* t = static_cast<unsigned char*>(tramp);
		t[9] = 0xE9;
		*reinterpret_cast<int32_t*>(t + 10) = static_cast<int32_t>((reinterpret_cast<intptr_t>(fn) + 9) - (reinterpret_cast<intptr_t>(tramp) + 14));
	}

	DWORD oldprotect = 0;

	if (!VirtualProtect(fn, 16, PAGE_EXECUTE_READWRITE, &oldprotect))
	{
		VirtualFree(tramp, 0, MEM_RELEASE);
		s_fireOutputHookDone = true;
		smutils->LogError(myself, "[NMRiH] Could not make FireOutput writable; objective output hook disabled.");
		return;
	}

	fn[0] = 0xE9;
	*reinterpret_cast<int32_t*>(fn + 1) = static_cast<int32_t>(reinterpret_cast<intptr_t>(&HookedFireOutput) - (reinterpret_cast<intptr_t>(fn) + 5));
	VirtualProtect(fn, 16, oldprotect, &oldprotect);
	FlushInstructionCache(GetCurrentProcess(), fn, 16);

	s_fireOutputFn = fn;
	s_fireOutputTrampoline = tramp;
	s_fireOutputHookDone = true;

	smutils->LogMessage(myself, "[NMRiH] FireOutput hooked at %p (trampoline %p, %s).",
		reinterpret_cast<void*>(fn), tramp,
		chainedToSm ? "chained to SourceMod output detour" : "direct");
}

#else

void CNMRiHMod::InstallObjectiveOutputHook()
{
	// The x86 MSVC naked FireOutput detour is unavailable on this platform.
	// ObjectiveBegin / ObjectiveEnd are still observed via the AcceptInput
	// vtable hook and SourceMod's HookEntityOutput callbacks.
	if (!s_fireOutputHookDone)
	{
		s_fireOutputHookDone = true;
		smutils->LogMessage(myself, "[NMRiH] x86-only FireOutput detour disabled on this platform; using AcceptInput and SourceMod output hooks.");
	}
}

#endif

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


