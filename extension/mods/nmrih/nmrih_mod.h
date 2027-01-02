#ifndef __NAVBOT_NMRIH_MOD_H_
#define __NAVBOT_NMRIH_MOD_H_

#include <mods/basemod.h>
#include <string>
#include <vector>

// Action kind of a single NMRiH objective, derived offline from the map's
// objective boundary entities (see tools/navgen/bsp_objectives_v2.py).
enum class NMRiHObjectiveKind
{
	UNKNOWN = 0,
	MOVETO,   // just walk somewhere
	USE,      // press +use on a door / button / valve
	BREAK,    // destroy a breakable / barricade
	CARRY,    // pick up an item and bring it somewhere
	DEFEND,   // hold a position for a while
	ESCAPE,   // reach the extraction zone
	BURN      // ignite / extinguish something
};

struct NMRiHObjectiveEntry
{
	std::string key;         // objective key, e.g. "objective06_findgas"
	std::string boundary;    // targetname of the nmrih_objective_boundary entity
	std::string candidates;  // comma separated alternative targetnames (spawners, items, props)
	// Brush model name(s) of the map's completion trigger(s), comma separated when an
	// objective completes through more than one volume (e.g. "*439" or "*32,*185").
	std::string trigmodel;
	// Hand tool classname (tool_welder / tool_extinguisher) that a trigger_progress_weapon
	// brush requires as the active weapon before its bar fills. Empty = no tool needed.
	std::string tool;
	// Optional logic_relay targetname re-fired after a BREAK candidate is destroyed but
	// did NOT respawn (see CNMRiHMod::UpdateBreakRelayAssist). Workaround for the NMRiH
	// engine bug where a point_template-respawned func_breakable loses its OnBreak output,
	// stalling maps whose objective needs the breakable broken several times (nmo_fema
	// break_door: drbrker -> drbrk2 -> xyxf counter max=3). Empty = no assist.
	std::string relay;
	// Optional follow-up USE targetname for a compound CARRY objective: delivering the
	// prop is only the first half, the map's real completer is a separate entity the bot
	// must use afterwards (nmo_toxtethdark objd: the TNT prop unlocks func_button
	// toxteth_tnt_flame, whose OnPressed is the ONLY ObjectiveComplete output - the wall
	// it blows up has no OnBreak at all). The follow-up runs once the carried prop has
	// been delivered: dropped into the completion volume or consumed by the unlock
	// trigger. Empty = plain CARRY.
	std::string postuse;
	NMRiHObjectiveKind kind;
	Vector goal;             // fallback position when the boundary entity is missing
	float radius;            // how close the bot must be to count as "at the objective"
	int order;
	bool hasgoal;
};

// Per map objective table, loaded from
// addons/sourcemod/data/navbot/nmrih/<map>.obj (KeyValues).
class CNMRiHObjectiveTable
{
public:
	bool LoadForMap(const char* mapname);
	void Unload();

	bool IsLoaded() const { return !m_entries.empty(); }
	size_t Size() const { return m_entries.size(); }
	const NMRiHObjectiveEntry* Get(size_t index) const;
	const char* GetSourceFile() const { return m_sourcefile.c_str(); }

	static NMRiHObjectiveKind KindFromString(const char* str);
	static const char* KindToString(NMRiHObjectiveKind kind);

private:
	std::vector<NMRiHObjectiveEntry> m_entries;
	std::string m_sourcefile;
};

class CNMRiHMod : public CBaseMod
{
public:
	enum class NMRiHGamemodes
	{
		GAMEMODE_OBJECTIVE = 0, // nmo_* maps: objective chain + extraction
		GAMEMODE_SURVIVAL,      // nms_* maps: survival waves
		GAMEMODE_OTHER
	};

	CNMRiHMod();

	static CNMRiHMod* GetNMRiHMod();

	void FireGameEvent(IGameEvent* event) override;
	void Update() override;

	CBaseBot* AllocateBot(edict_t* edict) override;
	void OnMapStart() override;
	void OnMapEnd() override;
	void OnRoundStart() override;
	void OnRoundEnd() override;

	bool IsTeamBasedGame() const override { return true; }
	IModHelpers* AllocModHelpers() const override;

	NMRiHGamemodes GetGameMode() const { return m_gamemode; }
	bool IsRoundActive() const { return m_roundactive; }
	bool IsExtractionAvailable() const { return m_extractionAvailable; }

	// Extraction state straight from the game events (extraction_begin /
	// extraction_complete / extraction_expire); the extension never reads the
	// sm_nmsr_extract_state display convar.
	bool IsExtractionComplete() const { return m_extractionComplete; }
	bool IsExtractionExpired() const { return m_extractionExpired; }

	// World positions refreshed from level entities on map start / round start.
	const Vector& GetObjectivePosition() const { return m_objectivePos; }
	bool HasObjectivePosition() const { return m_hasObjectivePos; }
	const Vector& GetExtractionPosition() const { return m_extractionPos; }
	bool HasExtractionPosition() const { return m_hasExtractionPos; }

	// The extraction volume itself. nmo_* maps place a func_nmrih_extractionzone brush plus a
	// nmrih_extract_point entity that carries the extract time (80s on nmo_suzhou); a survivor is
	// only extracted after standing inside the brush for that long, so bots must hold the volume
	// instead of touching the coordinate once.
	bool HasExtractionZone() const { return m_hasExtractZone; }
	const Vector& GetExtractionZoneCenter() const { return m_extractZoneCenter; }
	float GetExtractionZoneRadius() const { return m_extractZoneRadius; }
	bool IsInExtractionZone(const Vector& pos) const;
	float GetExtractionTime() const { return m_extractTime; }

	// Dumps every live entity classname with its count (map/game state debugging).
	void DumpEntityClasses();

	// Additional positions for objective chain maps
	const Vector& GetRallyPosition() const { return m_rallyPos; }
	bool HasRallyPosition() const { return m_hasRallyPos; }

	// Check if there are any active objectives (for multi-objective maps)
	bool HasActiveObjective() const { return m_activeObjectiveCount > 0; }
	int GetActiveObjectiveCount() const { return m_activeObjectiveCount; }

	// Offline generated per map objective table (may be empty).
	CNMRiHObjectiveTable* GetObjectiveTable() { return &m_objectiveTable; }
	bool ReloadObjectiveTable();

	// Resolves the boundary entity of a table entry (nullptr when the map has none).
	CBaseEntity* ResolveObjectiveBoundary(int index);

	// Objective chain state tracked directly from the game: the done count and last
	// completed name come from the extension's own objective_complete event listener,
	// the active objective from the boundary's OnObjectiveBegin / OnObjectiveEnd
	// outputs, pushed by the companion support plugin (nmrih_objstep.sp) through the
	// NavBotNMRIHModInterface native. No sm_nmsr_obj_* convar is read anywhere in
	// the extension, and no game code or vtable is patched.
	int GetObjectiveDoneCount() const { return m_objDoneCount; }
	const char* GetLastCompletedObjectiveName() const { return m_objLastName; }
	const char* GetActiveBoundaryName() const { return m_activeBoundary; }

	// SourceMod bridge: the support plugin pushes the boundary targetname when the
	// game fires OnObjectiveBegin (set) / OnObjectiveEnd (clear) on an
	// nmrih_objective_boundary entity.
	void SMAPI_SetActiveObjectiveBoundary(const char* name);
	void SMAPI_ClearActiveObjectiveBoundary(const char* name);

	// True when a bot without a body is allowed to spawn itself through the engine.
	bool IsAutoSpawnEnabled() const;

	void UpdateObjectivePositions();
	void ResetObjectiveChain(); // Reset for next objective phase

	// Break-relay assist (NMRiHObjectiveEntry::relay): re-fires a BREAK objective's map
	// relay after a candidate break that did not respawn the candidate. See the .cpp.
	void UpdateBreakRelayAssist();
	void ResetBreakRelayAssist();

private:
	NMRiHGamemodes m_gamemode;
	bool m_roundactive;
	bool m_extractionAvailable;
	CountdownTimer m_roundStartTimer;
	CountdownTimer m_positionUpdateTimer;
	// Pacing for the forced spawn of bodiless bots (see CNMRiHMod::Update).
	CountdownTimer m_bodyspawnTimer;
	int m_activeObjectiveCount;
	// Direct game state for the objective chain (see the getters above).
	int m_objDoneCount;
	bool m_extractionComplete;
	bool m_extractionExpired;
	char m_objLastName[128];
	char m_activeBoundary[128];

	// Break-relay assist state (UpdateBreakRelayAssist). Tracks the BREAK objective whose
	// candidate is being watched, the last frame's candidate presence, and the pending
	// break that may need the map relay re-fired.
	char m_breakAssistBoundary[128];
	std::string m_breakAssistCandidate;
	std::string m_breakAssistRelay;
	bool m_breakAssistCandidateExisted;
	float m_breakAssistLastBreak;
	bool m_breakAssistFired;

	Vector m_objectivePos;
	bool m_hasObjectivePos;
	Vector m_rallyPos;
	bool m_hasRallyPos;
	Vector m_extractionPos;
	bool m_hasExtractionPos;
	Vector m_extractZoneCenter;
	float m_extractZoneRadius;
	bool m_hasExtractZone;
	float m_extractTime;

	CNMRiHObjectiveTable m_objectiveTable;

	void DetectGameMode();
	void NotifyBotsRoundStart();
};

#endif // !__NAVBOT_NMRIH_MOD_H_
