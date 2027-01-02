#include NAVBOT_PCH_FILE
#include <extension.h>
#include <manager.h>
#include <util/helpers.h>
#include <util/entprops.h>
#include <entities/baseentity.h>
#include <mods/nmrih/nmrih_mod.h>
#include <bot/basebot_pathcost.h>
#include <bot/bot_shared_utils.h>
#include <bot/tasks_shared/bot_shared_default_combat_tasks.h>
#include <bot/tasks_shared/bot_shared_go_to_position.h>
#include <bot/tasks_shared/bot_shared_roam.h>
#include <bot/tasks_shared/bot_shared_use_entity.h>
#include <bot/tasks_shared/bot_shared_break_entity.h>
#include <bot/nmrih/nmrihbot.h>
#include <util/sdkcalls.h>
#include <sdkports/sdk_traces.h>
#include <sdkports/sdk_entityoutput.h>
#include "nmrihbot_main_task.h"

static ConVar nmrih_station_spread("sm_navbot_nmrih_station_spread", "1", FCVAR_GAMEDLL,
	"Give every bot except the leader its own holding point around an objective so fake clients stop colliding.");

// How long a bot keeps trying an objective before falling back to the next table entry when the
// game never reports objective_complete for it.
static constexpr float NMRiH_OBJ_DONE_WAIT = 30.0f;

// Combat engage bubble: a zombie farther away than this never preempts the objective
// chain. The old unconditional PauseFor/return-Continue on any known or visible zombie
// let bots chase threats 2500 units across the map, which froze the table walk (the
// objective block at the bottom of OnTaskUpdate was simply never reached).
static constexpr float NMRiH_COMBAT_ENGAGE_RANGE = 1000.0f;

// Per-bot chain position behind sm_navbot_nmrih_objstatus: refreshed whenever the main
// task evaluates the table so the console command can show where every bot actually
// sits without reaching into the private task state. Indexed by the bot's entity index;
// a stale timestamp means the bot is dead or paused in another task (combat / roam) and
// has not touched the chain recently.
struct NMRiHChainBotDebug
{
	int index;    // 0-based table index this bot is driving
	int trigidx;  // completion volume slot currently worked (multi-volume objectives)
	int trigrots; // volume rotations already spent
	bool arrived; // volume hold armed (m_objtrigarrived) at the last table think
	float time;   // gpGlobals->curtime of the last refresh (0 = never)
	// Arrival diagnostics for sm_navbot_nmrih_objstatus: how the last table think
	// resolved for this bot, so a stall is readable from the console (leader role,
	// trigger brush test, the exact point the bot is walking to).
	bool leader;        // lowest indexed living bot walks the exact spot
	bool inside;        // body center inside the current trigger brush
	bool progressweld;  // completion brush is a trigger_progress_weapon (welded from outside)
	bool weldlos;       // line of sight from the bot's eyes to that brush at the last think
	bool trigfound;     // trigmodel slot resolved to a live entity
	bool boundaryfound; // objective boundary entity found
	bool targetfound;   // separate interactable selected (USE/BREAK target)
	Vector standpos;    // the point this bot walks to (volume center, target or ring)
	float standradius;  // arrival radius around standpos
	Vector trigcenter;  // center of the resolved trigger brush (zero if none)
};

static constexpr int NMRiH_CHAIN_DEBUG_SLOTS = 65;
static NMRiHChainBotDebug s_chaindebug[NMRiH_CHAIN_DEBUG_SLOTS] = {};

// NMRiH objectives live in nmrih_objective_boundary entities. The datamap dump of
// CNMRiH_ObjectiveBoundary shows the input names "ObjectiveComplete",
// "ObjectiveCompleteTriggerExtraction" and "ObjectiveFail" (there is NO "Complete" input).
// The extension does NOT send those inputs: each objective has a genuine map-side completion
// source (a touch trigger, a progress trigger, a door OnOpen, a counter) and the game fires
// objective_complete itself once the bot physically performs it. sm_navbot_nmrih_obj_complete
// used to force the input out; it is gone so the chain only advances on real completions.

// Picks a nav area on a ring around the objective. Eight fake clients walked to the exact same
// coordinate jam each other on the narrow NMRiH ledges, so the followers hold a ring instead.
static Vector NMRiHStationPoint(CNMRiHBot* bot, const Vector& goal, float radius)
{
	if (TheNavMesh == nullptr)
	{
		return goal;
	}

	const int slot = bot->GetIndex() % 8;

	if (slot == 0)
	{
		return goal;
	}

	const float angle = static_cast<float>(slot) * 45.0f * (M_PI_F / 180.0f);
	const Vector probe = goal + Vector(cosf(angle) * radius, sinf(angle) * radius, 0.0f);
	CNavArea* area = TheNavMesh->GetNearestNavArea(probe, 256.0f);

	if (area == nullptr)
	{
		return goal;
	}

	const Vector center = area->GetCenter();

	if ((center - goal).IsLengthGreaterThan(radius + 224.0f))
	{
		return goal;
	}

	return center;
}

AITask<CNMRiHBot>* CNMRiHBotMainTask::InitialNextTask(CNMRiHBot* bot)
{
	return nullptr;
}

CBaseEntity* CNMRiHBotMainTask::FindEntityByTarget(const char* targetname)
{
	if (targetname == nullptr || targetname[0] == '\0')
	{
		return nullptr;
	}

	int entity = UtilHelpers::FindEntityByTargetname(INVALID_EHANDLE_INDEX, targetname);

	if (entity == INVALID_EHANDLE_INDEX)
	{
		return nullptr;
	}

	return UtilHelpers::GetEntity(entity);
}

// Resolves a brush model name such as "*439" back to the map entity that uses it. The offline
// BSP analysis knows which completion trigger belongs to every objective but many of those
// triggers are unnamed, so the model name is the only stable handle on them.
CBaseEntity* CNMRiHBotMainTask::FindEntityByModel(const char* modelname)
{
	if (modelname == nullptr || modelname[0] == '\0')
	{
		return nullptr;
	}

	CBaseEntity* best = nullptr;

	auto func = [&](int index, edict_t* edict, CBaseEntity* entity) -> bool
	{
		if (entity == nullptr)
		{
			return true;
		}

		ICollideable* collide = reinterpret_cast<IServerUnknown*>(entity)->GetCollideable();

		if (collide == nullptr)
		{
			return true;
		}

		const model_t* model = collide->GetCollisionModel();

		if (model == nullptr)
		{
			return true;
		}

		const char* name = modelinfo->GetModelName(model);

		if (name == nullptr || std::strcmp(name, modelname) != 0)
		{
			return true;
		}

		best = entity;
		return false;
	};

	UtilHelpers::ForEveryEdict(func);

	return best;
}

CBaseEntity* CNMRiHBotMainTask::FindFirstCandidate(const std::string& candidates, const Vector& nearpos, Vector* origin)
{
	if (candidates.empty())
	{
		return nullptr;
	}

	// Candidates are comma separated targetnames (random spawners, item relays, props).
	// Several maps keep more than one entity of the same name (the five finale gas cans,
	// the randomized battery), so the NEAREST one to the current volume wins: that is
	// always the one worth walking to first.
	std::string token;
	std::string list = candidates;
	list.push_back(',');
	CBaseEntity* best = nullptr;
	float bestdistsqr = 1.0e12f;

	for (char c : list)
	{
		if (c == ',' || c == ';' || c == ' ')
		{
			if (!token.empty())
			{
				CBaseEntity* entity = FindEntityByTarget(token.c_str());

				if (entity != nullptr)
				{
					const float distsqr = (UtilHelpers::getWorldSpaceCenter(entity) - nearpos).LengthSqr();

					if (distsqr < bestdistsqr)
					{
						bestdistsqr = distsqr;
						best = entity;
					}
				}

				token.clear();
			}

			continue;
		}

		token.push_back(c);
	}

	if (best != nullptr && origin != nullptr)
	{
		*origin = UtilHelpers::getWorldSpaceCenter(best);
	}

	return best;
}

// The break subtask runs while the main task is paused, so the re-pin logic that
// follows the game's active boundary never runs inside it. When the map completes
// the objective through another route (nmo_toxtethdark objB: the phone fired
// ObjectiveComplete while the squad was still shooting a scanned door), an endless
// break task strands the leader in a dead subtask and the chain stalls on the next
// objective. The abort check yields the subtask the instant the announced boundary
// changes, so the main task resumes and re-pins to whatever the game waits for now.
TaskResult<CNMRiHBot> CNMRiHBotMainTask::PauseForBreakTarget(CBaseEntity* target, const char* reason)
{
	auto* breaktask = new CBotSharedBreakEntityTask<CNMRiHBot, CBaseBotPathCost>(target);

	const char* active0 = CNMRiHMod::GetNMRiHMod()->GetActiveBoundaryName();
	const std::string activeAtSpawn = active0 != nullptr ? active0 : "";

	breaktask->SetAbortCheck([activeAtSpawn]()
	{
		const char* active = CNMRiHMod::GetNMRiHMod()->GetActiveBoundaryName();

		return active != nullptr && active[0] != '\0' &&
			strcasecmp(active, activeAtSpawn.c_str()) != 0;
	});

	return AITask<CNMRiHBot>::PauseFor(breaktask, reason);
}

// Real interaction targets per objective kind, discovered from the NMRiH server.dll
// entity classes: BREAK touches func_physbox/func_breakable, USE drives
// trigger_progress_use/func_button/trigger_keypad, CARRY picks item_*/tool_* up,
// BURN welds through trigger_progress_weapon or burns func_breakable planks.
// Kinds that are just "be somewhere" (MOVETO / ESCAPE / DEFEND) have no interactable.
CBaseEntity* CNMRiHBotMainTask::FindObjectiveInteractable(NMRiHObjectiveKind kind, const Vector& around, float range, Vector* origin)
{
	static const char* breakclasses[] = { "func_physbox", "func_breakable", "func_door_rotating", "func_door" };
	static const char* useclasses[] = { "trigger_progress_use", "trigger_keypad", "func_button", "func_door", "func_door_rotating" };
	static const char* carryclasses[] = { "item_", "tool_", "prop_physics_", "prop_physics" };
	static const char* burnclasses[] = { "trigger_progress_weapon", "func_breakable", "env_fire", "func_physbox" };
	static const char* defendclasses[] = { "func_button", "trigger_progress_use", "func_door" };

	const char** classes = nullptr;
	int classcount = 0;

	switch (kind)
	{
	case NMRiHObjectiveKind::USE:      classes = useclasses;   classcount = static_cast<int>(sizeof(useclasses) / sizeof(useclasses[0])); break;
	case NMRiHObjectiveKind::BREAK:    classes = breakclasses; classcount = static_cast<int>(sizeof(breakclasses) / sizeof(breakclasses[0])); break;
	case NMRiHObjectiveKind::CARRY:    classes = carryclasses; classcount = static_cast<int>(sizeof(carryclasses) / sizeof(carryclasses[0])); break;
	case NMRiHObjectiveKind::BURN:     classes = burnclasses;  classcount = static_cast<int>(sizeof(burnclasses) / sizeof(burnclasses[0])); break;
	case NMRiHObjectiveKind::DEFEND:   classes = defendclasses; classcount = static_cast<int>(sizeof(defendclasses) / sizeof(defendclasses[0])); break;
	default: return nullptr; // MOVETO / ESCAPE / UNKNOWN: nothing to interact with.
	}

	CBaseEntity* best = nullptr;
	float bestdistsqr = range * range;

	auto func = [&](int index, edict_t* edict, CBaseEntity* entity) -> bool {
		if (entity == nullptr)
		{
			return true;
		}

		const char* cls = gamehelpers->GetEntityClassname(entity);

		if (cls == nullptr)
		{
			return true;
		}

		bool match = false;

		for (int i = 0; i < classcount; i++)
		{
			const size_t namelen = std::strlen(classes[i]);

			// item_/tool_ are prefixes, the rest are exact classnames.
			if (namelen > 0 && classes[i][namelen - 1] == '_')
			{
				if (std::strncmp(cls, classes[i], namelen) == 0)
				{
					match = true;
					break;
				}
			}
			else if (std::strcmp(cls, classes[i]) == 0)
			{
				match = true;
				break;
			}
		}

		if (!match)
		{
			return true;
		}

		// Never target players or their owned entities.
		if (extmanager->GetPlayerOfEntity(entity) != nullptr)
		{
			return true;
		}

		const float distsqr = (UtilHelpers::getWorldSpaceCenter(entity) - around).LengthSqr();

		if (distsqr < bestdistsqr)
		{
			bestdistsqr = distsqr;
			best = entity;
		}

		return true;
	};

	UtilHelpers::ForEveryEdict(func);

	if (best != nullptr && origin != nullptr)
	{
		*origin = UtilHelpers::getWorldSpaceCenter(best);
	}

	return best;
}

// Nearest unowned hand tool of the exact class (tool_welder / tool_extinguisher) to a
// point. The maps scatter these tools as randomizable pickups and the progress-weapon
// brushes refuse to fill without one, so a tool objective fetches it before welding.
CBaseEntity* CNMRiHBotMainTask::FindGroundTool(const char* toolclass, const Vector& around, Vector* origin)
{
	if (toolclass == nullptr || toolclass[0] == '\0')
	{
		return nullptr;
	}

	CBaseEntity* best = nullptr;
	float bestdistsqr = 1.0e12f;

	auto func = [&](int index, edict_t* edict, CBaseEntity* entity) -> bool {
		if (entity == nullptr)
		{
			return true;
		}

		const char* cls = gamehelpers->GetEntityClassname(entity);

		if (cls == nullptr || std::strcmp(cls, toolclass) != 0)
		{
			return true;
		}

		// A tool somebody already carries (this bot included - the inventory scan runs
		// first) is not lying on the ground.
		const int entindex = gamehelpers->EntityToBCompatRef(entity);

		if (entindex > 0 && UtilHelpers::GetOwnerEntity(entindex).has_value())
		{
			return true;
		}

		const float distsqr = (UtilHelpers::getWorldSpaceCenter(entity) - around).LengthSqr();

		if (distsqr < bestdistsqr)
		{
			bestdistsqr = distsqr;
			best = entity;
		}

		return true;
	};

	UtilHelpers::ForEveryEdict(func);

	if (best != nullptr && origin != nullptr)
	{
		*origin = UtilHelpers::getWorldSpaceCenter(best);
	}

	return best;
}

// NMRiH 1.11 fire extinguisher overhaul: with the extinguisher in hand the hose is a
// separate mode. Attack2 equips the hose (m_bHoseEquipped on DT_NMRiH_Extinguisher)
// and only a held Attack1 THEN sprays (m_bHoseFiring) - the spray is what a
// trigger_progress_weapon with valid_weapon1=tool_extinguisher actually counts, and
// m_bUsingProgressTrigger only ever sets while the stream runs. A bot that only holds
// Attack1 on the stowed extinguisher never produces a stream, so the bar stays at
// zero no matter how long it stands in the brush (observed: atk=1 held for 40s with
// hose=0 firing=0 usingprog=0). Welders cut with +attack2 (see WelderHeld).
static bool ExtinguisherHoseStowed(CNMRiHBot* bot)
{
	CBaseEntity* weapon = bot->GetActiveWeapon();

	if (weapon == nullptr)
	{
		return false;
	}

	const char* cls = gamehelpers->GetEntityClassname(weapon);

	if (cls == nullptr || std::strcmp(cls, "tool_extinguisher") != 0)
	{
		return false;
	}

	int stowed = 1;

	if (!entprops->GetEntProp(weapon, Prop_Send, "m_bHoseEquipped", stowed))
	{
		return false;
	}

	return stowed == 0;
}

// True while the welder is the active weapon. NMRiH's tool_welder fills a
// trigger_progress_weapon by holding RIGHT click (+attack2) while targeting the
// brush (VDC: "holding Right Click when targeting the trigger_progress_weapon will
// begin the cutting action, filling a progress bar") - pressing +attack never moves
// the bar, so the objective used to stall with user=-1/elapsed=0 no matter how long
// the bot stood in the brush.
static bool WelderHeld(CNMRiHBot* bot)
{
	CBaseEntity* weapon = bot->GetActiveWeapon();

	if (weapon == nullptr)
	{
		return false;
	}

	const char* cls = gamehelpers->GetEntityClassname(weapon);

	return cls != nullptr && std::strcmp(cls, "tool_welder") == 0;
}

// NMRiH carries a picked-up prop with player_pickup: the prop moves with its holder.
// How high it rides depends on the prop - the obj06 gas can / obj10 IED were carried at
// roughly eye height (~+65u, ground can z~636 with the bot at z~632, carried can z~694
// with the bot at z~629), but the obj19 car battery is gripped low in front of the body
// and measured only ~+31u above the carrier's origin. A single fixed lift test therefore
// cannot cover every prop: the old +35u threshold passed the gas can but read a real
// battery carry as "not carried", so the chain never advanced. Proximity alone is NOT a
// grab either - a bot standing over its own ungrabbed prop is also within ~192u, which
// used to arm a false carry belief. Parenting is checked first for engines that attach
// the prop directly; otherwise a low lift that still stays right in front of the holder
// counts, gated on flat range so a loose prop knocked upright a few metres away does not.
static bool IsCarriedProp(CNMRiHBot* bot, CBaseEntity* prop, const Vector& propcenter,
	Vector& trackprop, Vector& trackbot, float& trackstamp)
{
	if (prop == nullptr)
	{
		return false;
	}

	if (entities::HBaseEntity(prop).GetMoveParent() == bot->GetEntity())
	{
		return true;
	}

	// The game's own ground truth: NMRiH carries props through the HL2 player_pickup
	// controller, so while a survivor really holds an item the world contains a
	// player_pickup entity owned by that survivor and sitting at the held position
	// (verified live on nmo_suzhou obj19: entity 14 = player_pickup, owner = the
	// carrying bot, co-located with the battery while +use was held). This check must
	// win over the geometry below because the held position FOLLOWS THE VIEW: a
	// carrier aiming down at the item it just grabbed pins the prop at its own feet
	// (+5..12u above the origin), so the lift test used to read a real carry as "not
	// carried" and the retry loop released the hold every few seconds. The owner
	// handle is read by name (m_hOwnerEntity), Send path first because that is the
	// one the game replicates for this class - no fixed offsets anywhere.
	{
		struct PickupScan
		{
			CBaseEntity* owner;
			const Vector* center;
			bool found;

			bool operator()(int index, edict_t* edict, CBaseEntity* entity)
			{
				if (entity == nullptr)
				{
					return true;
				}

				// The entprops wrapper resolves its entity argument as a reference
				// (ReferenceToEntity), so pass the B-compat ref of the scanned
				// entity, not the raw entindex: a bare index does not carry the
				// serial bits and the lookup fails, which would silently make this
				// ground-truth scan match nothing even during a real carry.
				const int self = gamehelpers->EntityToBCompatRef(entity);
				int ref = INVALID_EHANDLE_INDEX;

				if (!entprops->GetEntPropEnt(self, Prop_Send, "m_hOwnerEntity", &ref) ||
					ref == INVALID_EHANDLE_INDEX)
				{
					ref = INVALID_EHANDLE_INDEX;
					entprops->GetEntPropEnt(self, Prop_Data, "m_hOwnerEntity", &ref);
				}

				if (ref == INVALID_EHANDLE_INDEX)
				{
					return true;
				}

				if (gamehelpers->ReferenceToEntity(ref) == owner &&
					(UtilHelpers::getEntityOrigin(entity) - *center).Length() < 96.0f)
				{
					found = true;
					return false;
				}

				return true;
			}
		};

		PickupScan scan{ bot->GetEntity(), &propcenter, false };
		UtilHelpers::ForEachEntityOfClassname("player_pickup", scan);

		if (scan.found)
		{
			return true;
		}
	}

	// Geometry fallback for engines that carry without a player_pickup controller:
	// only a prop held at grip height counts, measured from the prop's ORIGIN and
	// never from its bbox center. The caller passes WorldSpaceCenter as propcenter,
	// and a tall prop lying untouched on the floor in front of the bot has a center
	// 16..30u above its origin - the old "center > origin + 16" test therefore armed
	// a carry belief on an un-grabbed item (observed live on nmo_suzhou obj19: the
	// battery sat at the bot's feet, the bot stood wedged next to it for the whole
	// round and the belief never cleared, so no re-fetch ever ran). Aim-down carries
	// (prop pinned +5..12u at the carrier's feet) overlap the ground-prop band and
	// are covered by the player_pickup scan above; this fallback only accepts the
	// forward grip height (+25..64u) that a scan miss could otherwise lose. False
	// negatives only cost a re-grab; false positives walk the bot to the drop-off
	// empty handed forever, so err on the strict side.
	const Vector proporg = UtilHelpers::getEntityOrigin(prop);
	const Vector botorg = bot->GetAbsOrigin();
	Vector flat = proporg - botorg;
	flat.z = 0.0f;
	const float dz = proporg.z - botorg.z;

	// A prop that RESTS on a surface right below its origin is not held: map props
	// park on ledges and shelves at exactly the grip-band height above the floor the
	// bot stands on (observed live on nmo_suzhou obj10: the IED sat on a niche ledge
	// +38u over the bot's feet, right inside the grip band, and the fallback armed a
	// false carry that walked the bot to the drop-off empty handed). A genuinely held
	// prop floats: whatever solid lies below it is a full grip distance away.
	trace_t ground;
	trace::line(proporg, proporg - Vector(0.0f, 0.0f, 20.0f), MASK_SOLID, prop, COLLISION_GROUP_NONE, ground);
	const bool resting = ground.fraction < 1.0f && (proporg - ground.endpos).Length() < 16.0f;

	// Ground truth: while NMRiH's player_pickup controller really holds an item the
	// carrier's m_hUseEntity - the HL2 +use latch, read by NAME through the datamap,
	// no offsets anywhere - points straight at the held prop. It is the same channel
	// sm_nmsr_carry reports as "useent". The latch alone is not proof though: it also
	// engages while a pickup press is still aimed at a prop that never left the
	// ground. A genuinely held prop either MOVES WITH ITS CARRIER (the game only ever
	// translates a held prop with the player) or floats while the carrier stands
	// still. Movement correlation is the robust signal on stairs and sharp turns,
	// where the old grip-height band flickered in and out of range mid-walk and the
	// resulting "carry lost" clear released the very +use that was holding the prop -
	// a self-inflicted drop (observed live on nmo_suzhou obj10: grab, walk, turn,
	// flap, drop, re-fetch, forever).
	{
		const int self = gamehelpers->EntityToBCompatRef(bot->GetEntity());
		int useidx = INVALID_EHANDLE_INDEX;
		bool hasuse = entprops->GetEntPropEnt(self, Prop_Data, "m_hUseEntity", &useidx);

		if (!hasuse || useidx == INVALID_EHANDLE_INDEX)
		{
			useidx = INVALID_EHANDLE_INDEX;
			hasuse = entprops->GetEntPropEnt(self, Prop_Send, "m_hUseEntity", &useidx);
		}

		if (hasuse && useidx != INVALID_EHANDLE_INDEX && gamehelpers->ReferenceToEntity(useidx) == prop)
		{
			const Vector dprop = proporg - trackprop;
			const Vector dbot = botorg - trackbot;

			if (trackstamp > -999.0f && dprop.Length() >= 1.0f && (dprop - dbot).Length() <= 32.0f)
			{
				trackstamp = gpGlobals->curtime;
			}

			trackprop = proporg;
			trackbot = botorg;

			if (trackstamp > -999.0f)
			{
				const float age = gpGlobals->curtime - trackstamp;

				if (age <= 2.0f)
				{
					return true;
				}

				// A stationary carrier keeps its hold even when the held prop settles
				// into the ground band (the game pins an aim-down hold at the carrier's
				// feet, +5..12u): a held item never re-attaches to the floor, so while
				// nobody is walking away the recent-move hold stands.
				if (age <= 6.0f && dbot.Length() < 1.0f)
				{
					return true;
				}
			}

			// Latched and floating: held in front of a stationary carrier.
			if (!resting)
			{
				trackstamp = gpGlobals->curtime;
				return true;
			}

			// Latched but resting and never observed moving with the bot: a pickup
			// press aimed at a prop that never left the ground. Not a carry.
			return false;
		}
	}

	// No latch on this prop: reset the tracker so the next real carry re-arms cleanly.
	trackstamp = -1000.0f;
	trackprop = proporg;
	trackbot = botorg;

	// Geometry fallback for engines that carry without a player_pickup controller:
	// only a prop held at grip height counts, measured from the prop's ORIGIN and
	// never from its bbox center. The caller passes WorldSpaceCenter as propcenter,
	// and a tall prop lying untouched on the floor in front of the bot has a center
	// 16..30u above its origin - the old "center > origin + 16" test therefore armed
	// a carry belief on an un-grabbed item (observed live on nmo_suzhou obj19: the
	// battery sat at the bot's feet, the bot stood wedged next to it for the whole
	// round and the belief never cleared, so no re-fetch ever ran). Aim-down carries
	// (prop pinned +5..12u at the carrier's feet) overlap the ground-prop band and
	// are covered by the player_pickup scan above; this fallback only accepts the
	// forward grip height (+25..64u) that a scan miss could otherwise lose. False
	// negatives only cost a re-grab; false positives walk the bot to the drop-off
	// empty handed forever, so err on the strict side.
	if (flat.Length() >= 48.0f || dz <= 25.0f || dz >= 64.0f)
	{
		return false;
	}

	return !resting;
}

// Objective-hold priority gate: the combat branch in OnTaskUpdate must yield so the
// objective block can run while either of these holds is active -
// 1) the chain's current entry is a tool objective (BURN/USE) whose completion brush is
//    a trigger_progress_weapon or trigger_progress_use and this bot stands within work
//    range with line of sight to it (the sustained +attack weld / +use press), or
// 2) the entry is a CARRY objective whose pickup prop is within use range and not yet
//    picked up (the ForcePlayerUse pickup).
// On nmo_suzhou both the obj11 alley welder point and the obj06 gas can lie in zombie
// hotspots: any visible zombie inside the engage bubble used to keep the bot fighting
// forever, the objective block at the bottom of OnTaskUpdate was never reached, and the
// weld bar / pickup never happened. This only decides which behaviour gets the update -
// the game still fires objective_complete from the real weld / delivery, nothing forced.
bool CNMRiHBotMainTask::ShouldHoldWeldSpot(CNMRiHBot* bot)
{
	CNMRiHMod* nmrimod = CNMRiHMod::GetNMRiHMod();

	if (nmrimod == nullptr)
	{
		return false;
	}

	CNMRiHObjectiveTable* table = nmrimod->GetObjectiveTable();

	if (table == nullptr || !table->IsLoaded() || m_objindex < 0 ||
		m_objindex >= static_cast<int>(table->Size()))
	{
		return false;
	}

	const NMRiHObjectiveEntry* entry = table->Get(static_cast<size_t>(m_objindex));

	if (entry == nullptr ||
		(entry->kind != NMRiHObjectiveKind::BURN && entry->kind != NMRiHObjectiveKind::USE &&
		 entry->kind != NMRiHObjectiveKind::CARRY))
	{
		return false;
	}

	// A carrier in transit must not fight. Engaging swings the view onto the zombie,
	// can switch weapons and presses +attack, and the game's player_pickup releases
	// the held prop on those inputs - the item then drops mid-route and the fetch
	// loop restarts (observed live on nmo_suzhou obj21: grab the can, walk ~200u,
	// meet a zombie, drop the can, re-fetch, repeat forever). The escort clears the
	// zombies; the carrier's only job is to keep the +use hold and walk the item to
	// the completion volume, exactly like the CARRY pickup hold below.
	if (entry->kind == NMRiHObjectiveKind::CARRY && m_objinteractset)
	{
		return true;
	}

	// Same trigmodel resolution as RunTableObjective: the comma separated list is split
	// into entity model names, the current slot is worked first and the search falls
	// forward to the first slot that resolves to a live entity.
	char trigbuf[8][64];
	int trigcount = 0;

	{
		const char* p = entry->trigmodel.c_str();

		while (*p != '\0' && trigcount < 8)
		{
			while (*p == ' ' || *p == ',')
			{
				++p;
			}

			if (*p == '\0')
			{
				break;
			}

			size_t n = 0;

			while (p[n] != '\0' && p[n] != ',' && n < 63)
			{
				++n;
			}

			size_t m = n;

			while (m > 0 && (p[m - 1] == ' ' || p[m - 1] == '\t'))
			{
				--m;
			}

			if (m > 0)
			{
				std::memcpy(trigbuf[trigcount], p, m);
				trigbuf[trigcount][m] = '\0';
				++trigcount;
			}

			p += n;
		}
	}

	if (trigcount == 0)
	{
		return false;
	}

	int slot = m_objtrigidx;

	if (slot < 0 || slot >= trigcount)
	{
		slot = 0;
	}

	CBaseEntity* trig = nullptr;

	for (int i = 0; i < trigcount; ++i)
	{
		trig = FindEntityByModel(trigbuf[(slot + i) % trigcount]);

		if (trig != nullptr)
		{
			break;
		}
	}

	if (trig == nullptr)
	{
		return false;
	}

	// CARRY pickup hold: the props (gas cans, IEDs, batteries) lie in zombie hotspots,
	// and a preempting combat branch stops RunTableObjective from ever reaching the
	// ForcePlayerUse pickup - the item then stays on the ground for the whole round
	// (observed on nmo_suzhou obj06: the leader stood 16u from the gas can inside a
	// Combat(AttackMove) task while the chain sat still). Hold only while the bot is at
	// the pickup point and has not picked up yet; after the pickup normal combat resumes
	// (the carried prop follows the bot anyway). Resolve exactly like RunTableObjective:
	// the locked target index first, then the candidate nearest the completion volume.
	if (entry->kind == NMRiHObjectiveKind::CARRY && !m_objinteractset)
	{
		CBaseEntity* carrytarget = nullptr;
		Vector carryorigin(0.0f, 0.0f, 0.0f);

		if (m_objtargetidx > 0)
		{
			carrytarget = UtilHelpers::GetEntity(m_objtargetidx);

			if (carrytarget != nullptr)
			{
				carryorigin = UtilHelpers::getWorldSpaceCenter(carrytarget);
			}
		}

		if (carrytarget == nullptr)
		{
			carrytarget = FindFirstCandidate(entry->candidates, UtilHelpers::getWorldSpaceCenter(trig), &carryorigin);
		}

		return carrytarget != nullptr && bot->GetRangeTo(carryorigin) <= 150.0f;
	}

	const char* wcls = gamehelpers->GetEntityClassname(trig);

	// Both progress-brush flavours count: the weapon weld (+attack) and the use valve /
	// rope / radio button (+use) each need their sustained press to run uninterrupted.
	if (wcls == nullptr ||
		(std::strcmp(wcls, "trigger_progress_weapon") != 0 &&
		 std::strcmp(wcls, "trigger_progress_use") != 0))
	{
		return false;
	}

	const Vector trigcenter = UtilHelpers::getWorldSpaceCenter(trig);

	// Same arrival test as RunTableObjective: weld range plus a clear shot - or, since
	// the door plate hides the shot the moment the bot stands under the brush, body
	// overlap with the brush. Without the overlap arm the combat scan below stole the
	// bot (glock out, welding abandoned) exactly while it stood in the brush.
	if (bot->GetRangeTo(trigcenter) > 128.0f)
	{
		return false;
	}

	trace_t tr;
	trace::line(bot->GetEyeOrigin(), trigcenter, MASK_SHOT, bot->GetEntity(), COLLISION_GROUP_NONE, tr);

	const CBaseEntity* hit = tr.m_pEnt;
	const bool weldlos = !tr.DidHit() || hit == trig || tr.fraction >= 0.75f;

	const bool weldoverlap = UtilHelpers::pointIsWithinTrigger(trig, bot->GetEyeOrigin()) ||
		UtilHelpers::pointIsWithinTrigger(trig, UtilHelpers::getWorldSpaceCenter(bot->GetEntity())) ||
		UtilHelpers::pointIsWithinTrigger(trig, bot->GetAbsOrigin());

	return weldlos || weldoverlap;
}

TaskResult<CNMRiHBot> CNMRiHBotMainTask::RunTableObjective(CNMRiHBot* bot, const CNMRiHObjectiveTable* table, const NMRiHObjectiveEntry* entry)
{
	if (entry == nullptr)
	{
		return AITask<CNMRiHBot>::Continue();
	}

	// Tell EnsureArmed whether the chain currently needs the hand tool held: while the
	// flag is set the active welder/extinguisher is protected from the sidearm ->
	// primary upgrade, and the upgrade switches back once the chain moves on.
	bot->SetToolObjectiveActive(!entry->tool.empty());

	// Only a CARRY objective keeps +use held (see CNMRiHBot::SetCarryHold): the chain
	// moving on must release a carry hold that the delivery completed or the round
	// reset walked away from.
	if (entry->kind != NMRiHObjectiveKind::CARRY)
	{
		bot->ClearCarryHold();
	}

	// The lowest indexed living bot walks the exact spot; computed once here because
	// both the target search and the follower ring below depend on it.
	const bool leader = bot->IsObjectiveLeader();

	CBaseEntity* boundary = FindEntityByTarget(entry->boundary.c_str());
	CNMRiHMod* nmrimod = CNMRiHMod::GetNMRiHMod();

	// The table boundary name is often empty or renamed; let the mod resolve the objective entity
	// through the targetname variants the maps actually use.
	if (boundary == nullptr && nmrimod != nullptr)
	{
		boundary = nmrimod->ResolveObjectiveBoundary(m_objindex);
	}
	Vector pos = entry->hasgoal ? entry->goal : bot->GetAbsOrigin();
	bool haspos = entry->hasgoal;
	int objectivecount = static_cast<int>(table->Size());

	if (bot->IsDebugging(BOTDEBUG_TASKS))
	{
		bot->DebugPrintToConsole(255, 180, 0, "[NMRiH] Objective %i/%i: \"%s\" kind=%s\n", m_objindex + 1, objectivecount,
			entry->key.c_str(), CNMRiHObjectiveTable::KindToString(entry->kind));
	}

	if (boundary != nullptr)
	{
		pos = UtilHelpers::getWorldSpaceCenter(boundary);
		haspos = true;
	}

	// The map's own completion trigger(s) for this objective (brush model names taken
	// from the offline BSP analysis, e.g. "*439"). Some objectives complete through
	// more than one volume - nmo_suzhou obj02 has three exit touches, obj21 delivers a
	// gas can to two separate fill points - so trigmodel is a comma separated list that
	// the chain works one volume at a time. Physically standing inside the CURRENT
	// volume is what makes the game fire objective_complete; the extension never sends
	// ObjectiveComplete itself, so the index only moves on a real completion.
	char trigbuf[8][64];
	int trigcount = 0;

	{
		const char* p = entry->trigmodel.c_str();

		while (*p != '\0' && trigcount < 8)
		{
			while (*p == ' ' || *p == ',')
			{
				++p;
			}

			if (*p == '\0')
			{
				break;
			}

			size_t n = 0;

			while (p[n] != '\0' && p[n] != ',' && n < 63)
			{
				++n;
			}

			size_t m = n;

			while (m > 0 && (p[m - 1] == ' ' || p[m - 1] == '\t'))
			{
				--m;
			}

			if (m > 0)
			{
				std::memcpy(trigbuf[trigcount], p, m);
				trigbuf[trigcount][m] = '\0';
				++trigcount;
			}

			p += n;
		}
	}

	if (m_objtrigidx >= trigcount)
	{
		m_objtrigidx = 0;
	}

	CBaseEntity* trig = nullptr;

	// Work the current slot; when its volume does not exist yet (the same objective
	// spawns it later through a point_template), fall forward to the first slot that
	// resolves instead of dropping to the boundary center.
	for (int i = 0; i < trigcount; ++i)
	{
		const int slot = (m_objtrigidx + i) % trigcount;
		trig = FindEntityByModel(trigbuf[slot]);

		if (trig != nullptr)
		{
			break;
		}
	}

	Vector trigcenter(0.0f, 0.0f, 0.0f);
	float trigradius = 0.0f;

	if (trig != nullptr)
	{
		trigcenter = UtilHelpers::getWorldSpaceCenter(trig);
		Vector mins, maxs;
		UtilHelpers::getEntityBounds(trig, mins, maxs);
		const Vector size = maxs - mins;
		float half = size.x;

		if (size.y < half)
		{
			half = size.y;
		}

		if (size.z < half)
		{
			half = size.z;
		}

		half *= 0.5f;
		trigradius = half < 16.0f ? 16.0f : (half > 160.0f ? 160.0f : half);
		pos = trigcenter;
		haspos = true;
	}

	const float radius = entry->radius > 32.0f ? entry->radius : 320.0f;
	const float touchradius = trigradius > 0.0f ? trigradius : radius;

	Vector targetorigin(0.0f, 0.0f, 0.0f);
	CBaseEntity* target = nullptr;

	// One bot carries the prop: eight fake clients chasing the same battery would only
	// juggle it in and out of their hands, so followers hold their ring point instead
	// and leave the pickup to the leader.
	const bool soloPickup = entry->kind == NMRiHObjectiveKind::CARRY && !leader;

	if (!soloPickup)
	{
		// Once an objective starts interacting with an entity it stays locked to that entity:
		// a broken door or a consumed item has to read as "gone", not as "grab whatever
		// breakable happens to be nearest now".
		if (m_objtargetidx > 0)
		{
			target = UtilHelpers::GetEntity(m_objtargetidx);

			if (target != nullptr)
			{
				targetorigin = UtilHelpers::getWorldSpaceCenter(target);
			}
			else
			{
				m_objtargetidx = 0;

				// The locked item is gone - delivered and removed by the map's own
				// !activator Kill output (nmo_suzhou gas cans, flare launcher). Drop the
				// pickup state too so the next delivery fetches a fresh prop instead of
				// standing at the volume empty handed forever.
				if (entry->kind == NMRiHObjectiveKind::CARRY)
				{
					m_objinteractset = false;
					m_objinteracttimer.Invalidate();
					m_objlastcarrypress = -1000.0f;
					m_objcarrypressstart = -1000.0f;
					m_objcarrytruesince = -1.0f;
					// Delivered (or consumed): stop pressing +use for the old prop.
					bot->ClearCarryHold();

					// A compound objective's prop can only vanish through the map's own
					// unlock trigger (a health-0 prop is invulnerable to everything else),
					// so a vanished locked prop means the delivery already landed and the
					// follow-up use is what completes the objective now.
					if (!entry->postuse.empty())
					{
						m_objcarrydelivered = true;
					}
				}
			}
		}

		if (target == nullptr)
		{
			// Nearest candidate to the CURRENT completion volume: multi-volume entries
			// rotate the volume, and each rotation re-aims the fetch at the next prop.
			target = FindFirstCandidate(entry->candidates, pos, &targetorigin);

			// The offline table candidates are sometimes stale (entities renamed or removed by the
			// map author). A CARRY objective still falls back to the nearest prop of the right
			// class near the completion trigger so the bot performs a genuine pickup instead of
			// idling. BREAK does the same for an UNNAMED breakable: nmo_anxiety obj3's
			// func_breakable (health 250, OnBreak -> obj3,ObjectiveComplete) carries no
			// targetname, so the candidates column cannot reference it and the old code let the
			// bot roam the goal forever; the nearest breakable within work range now gets shot
			// instead. USE/BURN never do: their completion brush IS the target (the offline
			// trigmodel column says exactly where to stand), and a nearby door found by class
			// would drag the bot off the volume the progress bar only fills inside.
			// A compound CARRY objective never class-scans: its candidates are exact, and
			// after the prop was consumed by the unlock trigger the nearest stray prop of
			// the right class would only drag the carrier around instead of letting the
			// postuse branch finish the objective at the follow-up control.
			if (target == nullptr && haspos &&
				((entry->kind == NMRiHObjectiveKind::CARRY && entry->postuse.empty()) ||
				 entry->kind == NMRiHObjectiveKind::BREAK))
			{
				target = FindObjectiveInteractable(entry->kind, pos, radius * 2.0f, &targetorigin);
			}
		}
	}

	// Kinds whose game state only advances through a real interaction with an entity: the
	// bot has to use / break / carry / burn something before the map's own logic fires
	// objective_complete for it.
	const bool needinteraction = entry->kind == NMRiHObjectiveKind::USE
		|| entry->kind == NMRiHObjectiveKind::BREAK
		|| entry->kind == NMRiHObjectiveKind::CARRY
		|| entry->kind == NMRiHObjectiveKind::BURN;

	// Followers hold a ring point around the objective; only the leader walks the exact
	// spot. A carry objective is solo work as well: its followers ring up around the
	// volume instead of crowding the drop-off point and shoving the leader out of it.
	// Exception: a MOVETO/ESCAPE objective whose game completer is a small touch
	// trigger (trigger_once) must NOT use a follower ring - the ring sits 128..224u
	// away from a 46x34u brush, so if the leader is across the map nobody ever
	// touches the trigger and the chain stalls forever (observed on nmo_toxteth
	// boundary_objC, trigger *33). Every bot walks the exact volume center instead.
	const bool smalltouch = trig != nullptr &&
		(entry->kind == NMRiHObjectiveKind::MOVETO || entry->kind == NMRiHObjectiveKind::ESCAPE);
	const bool ringfollower = (!needinteraction && !smalltouch) || entry->kind == NMRiHObjectiveKind::CARRY;

	if (haspos && ringfollower && nmrih_station_spread.GetBool() && !leader)
	{
		const float ring = 128.0f + 48.0f * static_cast<float>(bot->GetIndex() % 3);
		pos = NMRiHStationPoint(bot, pos, ring);
	}

	// The interaction counts as performed once the bot has stood at the entity for a few
	// seconds, or as soon as the entity itself is gone (broken door, consumed item). BREAK
	// never times out: the completion trigger behind a barricade only exists after the
	// barricade has actually been destroyed.
	const bool interactiondone = !needinteraction || target == nullptr ||
		(entry->kind != NMRiHObjectiveKind::BREAK && m_objinteractset && m_objinteracttimer.IsElapsed());

	// Where this objective is actually performed: the interactable while the interaction has
	// not run yet, the map's completion trigger volume otherwise. A carried item is walked to
	// the drop-off point once it has been picked up.
	const bool carrypicked = entry->kind == NMRiHObjectiveKind::CARRY && m_objinteractset;
	const bool usestand = needinteraction && target != nullptr && !carrypicked && !interactiondone;
	const Vector standpos = usestand ? targetorigin : pos;
	// Stand inside the volume when the target IS the completion trigger (progress weapons
	// only fill while the player is within the brush), a loose ring around other entities.
	float standradius = usestand ? (target == trig ? touchradius : 200.0f) : touchradius;

	// A wall-mounted device (func_button, keypad) cannot be entered like a floor volume,
	// so acting on one accepts a generous press range instead of the brush half extent;
	// progress brushes keep the strict radius because their bar only fills inside.
	if (usestand && target == trig && target != nullptr && standradius < 128.0f)
	{
		const char* tcls = gamehelpers->GetEntityClassname(target);

		if (tcls != nullptr && std::strstr(tcls, "progress") == nullptr)
		{
			standradius = 128.0f;
		}
	}

	// Not there yet: walk to the objective (or into the completion volume). The leader has to
	// be physically inside the trigger brush - standing next to it never fires it.
	const bool inside = trig != nullptr &&
		UtilHelpers::pointIsWithinTrigger(trig, UtilHelpers::getWorldSpaceCenter(bot->GetEntity()));

	// trigger_progress_weapon brushes (nmo_suzhou obj11 welder point) are welded from the
	// outside: the map seals the brush into a closed door about 60u above the floor, so
	// neither the leader's "body center inside the brush" test nor the follower's tight
	// radius can ever be met from ground level. A real player stands in front of the door,
	// aims at the brush and holds +attack with the welder - the beam hits the brush and the
	// progress bar fills. Mirror exactly that state: arrived once the bot is within weld
	// range AND has line of sight to the brush, which is also all the sustained-attack
	// fallback in the USE/BURN case below needs.
	bool progressweld = false;
	bool weldlos = false;
	bool weldoverlap = false;
	bool progresseuse = false;

	if (trig != nullptr && (target == nullptr || target == trig))
	{
		const char* wcls = gamehelpers->GetEntityClassname(trig);

		if (wcls != nullptr && std::strcmp(wcls, "trigger_progress_weapon") == 0)
		{
			progressweld = true;

			trace_t tr;
			trace::line(bot->GetEyeOrigin(), trigcenter, MASK_SHOT, bot->GetEntity(), COLLISION_GROUP_NONE, tr);

			// Clear when nothing blocks the shot, the brush itself is hit, or the hit sits
			// right at the brush - the door plate carrying the weld point counts as clear.
			CBaseEntity* hit = tr.m_pEnt;
			weldlos = !tr.DidHit() || hit == trig || tr.fraction >= 0.75f;

			// The bar only fills while the player's body is INSIDE the brush: nmo_suzhou
			// hangs it at head height over a reachable stand point, so the door plate
			// hides the shot the moment the bot stands under it. Body overlap (eye,
			// center or feet inside the brush) is therefore what really counts - a bot
			// that welded from 60u back with a clear shot never registered a user.
			weldoverlap = UtilHelpers::pointIsWithinTrigger(trig, bot->GetEyeOrigin()) ||
				UtilHelpers::pointIsWithinTrigger(trig, UtilHelpers::getWorldSpaceCenter(bot->GetEntity())) ||
				UtilHelpers::pointIsWithinTrigger(trig, bot->GetAbsOrigin());
		}
		else if (wcls != nullptr && std::strcmp(wcls, "trigger_progress_use") == 0)
		{
			// Same structural problem as the weld brush (nmo_suzhou obj09 canal valve):
			// a tiny wall-mounted brush the leader's body can never enter, whose progress
			// only fills under a sustained use press. Treat it like the weld: work it from
			// use range with a clear shot instead of demanding the inside test.
			progresseuse = true;

			trace_t tr;
			trace::line(bot->GetEyeOrigin(), trigcenter, MASK_SHOT, bot->GetEntity(), COLLISION_GROUP_NONE, tr);

			CBaseEntity* hit = tr.m_pEnt;
			weldlos = !tr.DidHit() || hit == trig || tr.fraction >= 0.75f;
		}
		else if (wcls != nullptr && (std::strcmp(wcls, "func_button") == 0 ||
			std::strcmp(wcls, "momentary_rot_button") == 0))
		{
			// Wall-mounted button (nmo_suzhou obj18 finale radio button): a 30x50x18
			// brush high on the wall whose bbox the leader's body center only grazes when
			// he happens to crouch at the exact spot - pointIsWithinTrigger then flickers
			// and the arrival gate never opens, so the press code below never runs. Work
			// it from use range with a clear shot, exactly like the progress-use valve.
			progresseuse = true;

			trace_t tr;
			trace::line(bot->GetEyeOrigin(), trigcenter, MASK_SHOT, bot->GetEntity(), COLLISION_GROUP_NONE, tr);

			CBaseEntity* hit = tr.m_pEnt;
			weldlos = !tr.DidHit() || hit == trig || tr.fraction >= 0.75f;
		}
	}

	// A progress-weapon brush is often worked from a safe platform right above it:
	// nmo_suzhou obj13 seals the brush into a fire pit that burns at floor level while
	// a playerclip ledge hangs over the brush - a survivor stands on the ledge and
	// works the tool downward into it. The pure 3D 64u test never accepts that spot
	// (the ledge sits ~185u above the brush center in Z), so the bot walked off the
	// safe ledge toward the brush center, burned in the fire and died before the bar
	// ever started (observed live: weldlos=1 standing on the ledge, arrived=0, three
	// burn deaths in a row at ground level). Accept the ledge spot as arrived when
	// the bot is directly over the brush with clear line of sight down to it.
	const Vector botpos = bot->GetAbsOrigin();
	const bool weldplatform = progressweld && weldlos && trig != nullptr &&
		(botpos - trigcenter).Length2D() <= 96.0f &&
		botpos.z - trigcenter.z >= 24.0f && botpos.z - trigcenter.z <= 220.0f;

	const bool arrived = progressweld
		? (weldoverlap || (weldlos && bot->GetRangeTo(trigcenter) <= 64.0f) || weldplatform)
		: (progresseuse
			? (bot->GetRangeTo(trigcenter) <= 128.0f && weldlos)
			: (usestand ? (bot->GetRangeTo(standpos) <= standradius)
				// A carrier stands OVER the volume, not inside it: a floor-level
				// completion brush (nmo_toxtethdark objC's trigger_once *60 is
				// 46x34x22 at z 76-98) sits below the carrier's body center, so the
				// inside test never passes and the delivery case below would never
				// run - the carrier held the prop at eye height ~80u short of the
				// volume for the whole round (observed live on nmo_toxtethdark
				// run #2: item secured, then 400s of held +use and a stall).
				: ((trig != nullptr && leader)
					? (carrypicked ? (bot->GetRangeTo(trigcenter) <= 48.0f) : inside)
					: (bot->GetRangeTo(standpos) <= standradius))));

	// Multi-volume objectives rotate through the trigmodel list: hold the current volume
	// for a few seconds (long enough for a touch trigger, a prop delivery or a progress
	// bar to fire), then move on to the next one. The hold only arms while the bot is
	// actually standing AT the volume - fetching the next prop must not restart it, or a
	// two-delivery objective would ping-pong between the prop spawn and volume one. When
	// the bot cannot even REACH the current volume, a route timeout rotates as well, but
	// only after the walk stopped making real progress, so a long healthy route is never
	// mistaken for a blocked one. The cap leaves a couple of extra passes so a volume
	// whose first touch fired late still gets another visit.
	if (trigcount > 1 && m_objtrigrots < trigcount + 2)
	{
		int nextslot = -1;

		if (arrived)
		{
			m_objtrigroutedist = 0.0f;
			// At the volume when standing on the completion brush itself, or when no
			// separate interactable pulls the bot away (a prop fetch must not arm the hold).
			const bool atvolume = !usestand || target == trig;

			if (atvolume && !m_objtrigarrived)
			{
				m_objtrigarrived = true;
				m_objtrigwait.Start(6.0f);
			}
			else if (m_objtrigarrived && m_objtrigwait.IsElapsed())
			{
				nextslot = m_objtrigidx;
			}
		}
		else
		{
			m_objtrigarrived = false;
			const float dist = bot->GetRangeTo(standpos);

			if (m_objtrigroutedist <= 0.0f || dist < m_objtrigroutedist - 96.0f)
			{
				m_objtrigroutedist = dist;
				m_objtrigroutetimer.Start(30.0f);
			}
			else if (m_objtrigroutetimer.IsElapsed())
			{
				nextslot = m_objtrigidx;
			}
		}

		if (nextslot >= 0)
		{
			m_objtrigidx = (m_objtrigidx + 1) % trigcount;
			++m_objtrigrots;
			m_objtrigarrived = false;
			m_objtrigwait.Start(6.0f);
			m_objtrigroutetimer.Start(30.0f);
			m_objtrigroutedist = 0.0f;
		}
	}
	else if (trigcount > 1 && boundary != nullptr && !arrived)
	{
		// The cap exists so a reachable volume list cannot ping-pong forever, but
		// it used to freeze the bot on the last slot even when that volume can
		// never be walked to (nmo_suzhou obj02 slot *456 sits behind the sealed
		// station door, so all eight bots idled at the door once rot hit the cap).
		// Past the cap, a stalled walk therefore falls back to the volume the
		// game's own objective boundary points at - that is where the map really
		// expects the objective to be performed - while a bot that is actually
		// standing at its volume keeps holding it as before.
		const float dist = bot->GetRangeTo(standpos);

		if (m_objtrigroutedist <= 0.0f || dist < m_objtrigroutedist - 96.0f)
		{
			m_objtrigroutedist = dist;
			m_objtrigroutetimer.Start(30.0f);
		}
		else if (m_objtrigroutetimer.IsElapsed())
		{
			const Vector bcenter = UtilHelpers::getWorldSpaceCenter(boundary);
			int best = -1;
			float bestdist = 0.0f;

			for (int i = 0; i < trigcount; ++i)
			{
				CBaseEntity* vol = FindEntityByModel(trigbuf[i]);

				if (vol == nullptr)
				{
					continue;
				}

				const float d = (UtilHelpers::getWorldSpaceCenter(vol) - bcenter).Length();

				if (best < 0 || d < bestdist)
				{
					best = i;
					bestdist = d;
				}
			}

			if (best >= 0 && best != m_objtrigidx)
			{
				m_objtrigidx = best;
				m_objtrigarrived = false;
				m_objtrigroutedist = 0.0f;
			}

			// Re-arm regardless: if the boundary itself points at an unreachable
			// volume the bot must keep waiting instead of hot-looping the scan.
			m_objtrigwait.Start(6.0f);
			m_objtrigroutetimer.Start(30.0f);
		}
	}

	// Refresh the snapshot behind sm_navbot_nmrih_objstatus with everything the
	// arrival test just used (leader role, brush test, stand point, volume center).
	{
		const int slot = bot->GetIndex();

		if (slot >= 0 && slot < NMRiH_CHAIN_DEBUG_SLOTS)
		{
			NMRiHChainBotDebug& dbg = s_chaindebug[slot];
			dbg.index = m_objindex;
			dbg.trigidx = m_objtrigidx;
			dbg.trigrots = m_objtrigrots;
			dbg.arrived = m_objtrigarrived;
			dbg.time = gpGlobals->curtime;
			dbg.leader = leader;
			dbg.inside = inside;
			dbg.progressweld = progressweld;
			dbg.weldlos = weldlos;
			dbg.trigfound = (trig != nullptr);
			dbg.boundaryfound = (boundary != nullptr);
			dbg.targetfound = (target != nullptr);
			dbg.standpos = standpos;
			dbg.standradius = standradius;
			dbg.trigcenter = trigcenter;
		}
	}

	// Doors and buttons get a +use both on the way and while holding the volume: several
	// completion rooms only open from a button next to the trigger (nmo_suzhou battery
	// barricade gate) or a door the map never opens by itself (office, crosscanal house).
	// Only door/button/gate classnames are pressed so a walk never scoops up a loose prop.
	if (gpGlobals->curtime - m_objlastenrouteuse >= 1.2f)
	{
		m_objlastenrouteuse = gpGlobals->curtime;

		// Search door/button/gate specifically: a loose ground pickup (walkie-talkie,
		// shovel) closer to the bot would otherwise win FindNearestUseEntity and the
		// class filter below would skip the press entirely, leaving the door that
		// blocks nav to the objective closed forever (observed on nmo_shoreline's
		// wrld_spawn_BasementDoor2_brush at 216u 3D / 146u flat from the spawn).
		if (CBaseEntity* blocker = bot->FindNearestDoorEntity(280.0f))
		{
			bot->ForcePlayerUse(blocker);
		}
	}

	// Tool-gated objectives (welder / extinguisher barricades): the hand tool often lies
	// far from the completion volume, so the fetch runs BEFORE the arrival gate below -
	// otherwise the bot would ping-pong between the volume and the tool and never actually
	// pick it up. Once held, ActivateToolIfHeld keeps it the active weapon every think.
	if (!entry->tool.empty() && !bot->ActivateToolIfHeld(entry->tool.c_str()))
	{
		// Reliable fallback first (rate-limited inside to one grant per 5s): NMRiH hand
		// tools never enter m_hMyWeapons on pickup and carry no m_hOwnerEntity, so the
		// ground-tool path below can hand the bot a welder it can never activate and the
		// objective would chase welders forever. Granting the tool directly puts it where
		// ActivateToolIfHeld can see it. This never fakes the objective - the game still
		// fires objective_complete from the real weld. Running it before the fetch return
		// keeps a far-tool chase from looping when the pickup never activates.
		bot->EnsureToolGranted(entry->tool.c_str());

		// The grant above may have just put the tool in the bot's hands (GiveNamedItem
		// plus activate runs on this same think), and the ground-tool walk below
		// suspends the main task for its whole route: starting it on the granting think
		// dragged a fully equipped bot on a multi-thousand-unit chase past its own
		// objective (observed live on nmo_suzhou obj11: the active weapon was already
		// tool_welder while the task kept restarting "NMRiH ToolFetch" 5166u from the
		// brush). Re-check first. The same guard bounds the chase overall: a loose tool
		// across the map is never worth the detour while the grant can supply one.
		if (!bot->ActivateToolIfHeld(entry->tool.c_str()))
		{
		Vector toolorigin(0.0f, 0.0f, 0.0f);
		CBaseEntity* tool = FindGroundTool(entry->tool.c_str(), pos, &toolorigin);

		if (tool != nullptr && bot->GetRangeTo(toolorigin) <= 2048.0f)
		{
			const bool nearTool = bot->GetRangeTo(toolorigin) <= 120.0f;

			// Only leave the completion volume to fetch a distant tool while we have not
			// arrived yet. Once at the brush, work the volume in place: pick up a nearby
			// tool if one lies within use range, otherwise act on the brush anyway. Walking
			// off to a far welder on every think would ping-pong the bot away from the brush
			// and the progress bar would never fill.
			if (!nearTool && !arrived)
			{
				return AITask<CNMRiHBot>::PauseFor(
					new CBotSharedGoToPositionTask<CNMRiHBot, CBaseBotPathCost>(bot, toolorigin, "NMRiH ToolFetch", false, false),
					"Fetching the objective tool!");
			}

			if (nearTool)
			{
				// Pick the tool up with +use; ActivateToolIfHeld activates it (from the
				// inventory array or from the owned world entity) on a later think.
				bot->ForcePlayerUse(tool);
			}

			// Fall through to the arrival check and the weld/use logic on this same think.
		}
		}

		// No tool anywhere on the map: keep working the objective so the stall stays
		// visible in the diagnostic log instead of vanishing behind a silent return.
	}

	// A CARRY arm is a press timer, not proof of a grab (see the arm block in the
	// CARRY case): if the prop is neither attached to the bot nor lifted to grip
	// height, the pickup never happened or the item was dropped while this task was
	// suspended. Clear the arm here - before the arrival gate walks on to the
	// drop-off point empty handed - so the stand switches back to the prop and the
	// fetch restarts on this same think. A carrier in transit passes this test
	// (the game moves the prop with its holder), so a real delivery is untouched.
	// Same 1.5s loss grace as the CARRY case below: one think of "not carried" is a
	// sample hitch, not a drop, and an instant clear here releases the +use that is
	// the only thing keeping the prop in the carrier's hands.
	if (entry->kind == NMRiHObjectiveKind::CARRY && m_objinteractset && target != nullptr)
	{
		if (IsCarriedProp(bot, target, targetorigin, m_carrytrackprop, m_carrytrackbot, m_carrytrackstamp))
		{
			m_objcarrylostsince = -1.0f;
		}
		else
		{
			if (m_objcarrylostsince < 0.0f)
			{
				m_objcarrylostsince = gpGlobals->curtime;
			}

			if (gpGlobals->curtime - m_objcarrylostsince >= 1.5f)
			{
				m_objinteractset = false;
				m_objinteracttimer.Invalidate();
				m_objlastcarrypress = -1000.0f;
				m_objcarrypressstart = -1000.0f;
				m_objcarrytruesince = -1.0f;
				m_objcarrylostsince = -1.0f;
				bot->ClearCarryHold();

				if (gpGlobals->curtime - m_objcarryfaillog >= 10.0f)
				{
					m_objcarryfaillog = gpGlobals->curtime;
					Msg("[NMRiH] CARRY: the item is no longer with the carrier - fetching it again\n");
				}
			}
		}
	}

	if (!arrived)
	{
		// Weld / progress-use objective: a progress-use brush is mounted on a wall and
		// can never be walked into. Once the bot is already within work range, walking to
		// the brush center only presses it against the geometry (worse line of sight,
		// stalled thinks); hold the current spot with an immediately-completing go-to
		// instead, so the next think re-checks line of sight and starts the sustained use
		// the moment it clears. A progress-WEAPON brush is different: it hangs at head
		// height over walkable ground and the bar only fills inside it, so freezing at
		// work range left the bot welded to a spot 30u short of the brush forever - it
		// walks to the stand point under the brush instead (the branch below).
		if (progresseuse && bot->GetRangeTo(trigcenter) <= 128.0f)
		{
			return AITask<CNMRiHBot>::PauseFor(
				new CBotSharedGoToPositionTask<CNMRiHBot, CBaseBotPathCost>(bot, bot->GetAbsOrigin(), "NMRiH Weld Hold", false, false, false, 4.0f),
				"Holding the weld spot!");
		}

		// Small touch triggers (e.g. nmo_toxteth boundary_objC, trigger_once *33
		// at 46x34x22) require the bot's body to enter the brush. The navigator's
		// default arrival distance stops a bot ~80u short, so pass an explicit tight
		// reach distance whenever the stand point is a completion volume. A carrier
		// gets the same tight reach: the dropped prop lands at its feet, so standing
		// 80u out would drop it far outside the floor-level completion brush.
		const float reachdist = smalltouch ? std::min(24.0f, touchradius * 0.75f)
			: (carrypicked && trig != nullptr ? 24.0f : -1.0f);

		return AITask<CNMRiHBot>::PauseFor(
			new CBotSharedGoToPositionTask<CNMRiHBot, CBaseBotPathCost>(bot, standpos, "NMRiH Objective", false, false, false, reachdist),
			"Moving to table objective!");
	}

	// Set while an objective action has to repeat every think until the game reports the
	// completion (see the tail below): the sustained +attack of a trigger_progress_weapon
	// weld, and the CARRY hold that keeps a carrier from wandering off the drop point.
	bool objhold = false;

	switch (entry->kind)
	{
	case NMRiHObjectiveKind::USE:
	case NMRiHObjectiveKind::BURN:
	{
		// The hand tool (if the entry needs one) was already fetched and activated by the
		// gate before the arrival check, so the volume work below runs with the tool held.

		// Keep acting on the entity only while the interaction is still running, or while the
		// bot is still next to it (a progress trigger needs the sustained press). Never chase
		// the entity away from the completion volume in the second phase.
		if (target != nullptr && (!interactiondone || bot->GetRangeTo(targetorigin) <= 150.0f))
		{
			const char* tcls = gamehelpers->GetEntityClassname(target);

			if (bot->GetRangeTo(targetorigin) > 150.0f)
			{
				return AITask<CNMRiHBot>::PauseFor(
					new CBotSharedGoToPositionTask<CNMRiHBot, CBaseBotPathCost>(bot, targetorigin, "NMRiH UseTarget", false, false),
					"Moving closer to the objective entity!");
			}

			// Standing at the entity and acting on it: the map's own outputs fire once the
			// action has been performed (door opened, progress bar filled, ...).
			if (!m_objinteractset)
			{
				m_objinteractset = true;
				m_objinteracttimer.Start(6.0f);
				m_objtargetidx = UtilHelpers::IndexOfEntity(target);
			}

			// trigger_progress_weapon (nmo_suzhou welder brush) needs a sustained press
			// with the held tool, not a use input. The welder fills the bar with its
			// RIGHT click (+attack2) held while targeting the brush (VDC tool_welder:
			// "holding Right Click when targeting the trigger_progress_weapon will
			// begin the cutting action") - left click never moves the bar, which is why
			// user/elapsed stayed 0 with the bot standing in the brush pressing
			// +attack +use for minutes. The extinguisher additionally needs its hose
			// equipped first (Attack2) or the spray never starts.
			// The FGD defines use_length as "hold USE", so +use is held as well.
			if (tcls != nullptr && std::strcmp(tcls, "trigger_progress_weapon") == 0)
			{
				bot->GetControlInterface()->PressUseButton(0.5f);

				// StartUsing needs "other" to be the held tool: FirePlayerUse passes the
				// player itself, which IsValidWeapon rejects, so the game never stamps
				// user/elapsed (observed: user=-1 elapsed=0 with the bot standing in the
				// brush pressing +use +attack2 for minutes).
				if (trig != nullptr)
				{
					bot->ForcePlayerWeld(trig, bot->GetActiveWeapon());
				}

				if (ExtinguisherHoseStowed(bot))
				{
					bot->GetControlInterface()->PressSecondaryAttackButton(0.3f);
					bot->GetControlInterface()->AimAt(targetorigin, IPlayerController::LOOK_CRITICAL, 0.5f, "Equipping the extinguisher hose!");
				}
				else if (WelderHeld(bot))
				{
					bot->GetControlInterface()->PressSecondaryAttackButton(0.5f);
					bot->GetControlInterface()->AimAt(targetorigin, IPlayerController::LOOK_CRITICAL, 0.5f, "Cutting the progress trigger with the welder!");
				}
				else
				{
					bot->GetControlInterface()->PressAttackButton(0.5f);
					bot->GetControlInterface()->AimAt(targetorigin, IPlayerController::LOOK_CRITICAL, 0.5f, "Welding through the progress trigger!");
				}
				objhold = true;
				break;
			}

			// trigger_keypad fires keycode_enter when used (nmo_suzhou finale radio button
			// chain): the game opens the keypad on use and closes on KeypadClose.
			if (tcls != nullptr && std::strcmp(tcls, "trigger_keypad") == 0)
			{
				bot->ForcePlayerUse(target);
				bot->GetControlInterface()->PressUseButton(1.0f);
				break;
			}

			// A BURN objective whose target is a breakable barricade (nmo_suzhou
			// burn_barricade_* planks and beams) is finished by destroying it with real
			// damage instead of a use press.
			if (entry->kind == NMRiHObjectiveKind::BURN && tcls != nullptr &&
				(std::strcmp(tcls, "func_breakable") == 0 || std::strcmp(tcls, "func_physbox") == 0))
			{
				return PauseForBreakTarget(target, "Burning through the objective barricade!");
			}

			// Fire the entity's own use input with the bot as activator on every think
			// while the action timer runs. Hold-to-use objectives (trigger_progress_use
			// valves, doors, radio buttons) need the sustained press that a fake client's
			// usercmd stream never delivers.
			bot->ForcePlayerUse(target);
			break;
		}

		// No separate entity selected: the completion brush itself is the work. A
		// progress-weapon volume (welder / extinguisher barricade) only fills while
		// +attack is held inside it, so stand in the brush and weld; any other volume
		// gets a sustained +use (rope untie, radio button, truck puller).
		if (target == nullptr && trig != nullptr)
		{
			const char* vcls = gamehelpers->GetEntityClassname(trig);

			if (vcls != nullptr && std::strcmp(vcls, "trigger_progress_weapon") == 0)
			{
				bot->GetControlInterface()->PressUseButton(0.5f);
				// Same StartUsing wiring as the target branch above: the game's own
				// weld entry with the held tool as "other".
				bot->ForcePlayerWeld(trig, bot->GetActiveWeapon());

				if (ExtinguisherHoseStowed(bot))
				{
					bot->GetControlInterface()->PressSecondaryAttackButton(0.3f);
					bot->GetControlInterface()->AimAt(trigcenter, IPlayerController::LOOK_CRITICAL, 0.5f, "Equipping the extinguisher hose!");
				}
				else if (WelderHeld(bot))
				{
					// Welder cutting action is +attack2 (right click) held on the
					// brush - see the same branch above for the full reasoning.
					bot->GetControlInterface()->PressSecondaryAttackButton(0.5f);
					bot->GetControlInterface()->AimAt(trigcenter, IPlayerController::LOOK_CRITICAL, 0.5f, "Cutting the progress trigger with the welder!");
				}
				else
				{
					bot->GetControlInterface()->PressAttackButton(0.5f);
					bot->GetControlInterface()->AimAt(trigcenter, IPlayerController::LOOK_CRITICAL, 0.5f, "Welding the progress trigger!");
				}
				objhold = true;
				break;
			}
		}

		// No resolvable target: act on the completion brush itself first (a radio button
		// or truck puller trigger the table points straight at), then whatever
		// interactable the bot is standing next to, then a bare +use press.
		if (trig != nullptr)
		{
			bot->ForcePlayerUse(trig);
			bot->GetControlInterface()->PressUseButton(0.5f);

			// trigger_progress_use (canal valve, rope, held radio button) only fills while
			// the use press is sustained: hold the spot so the next think presses again
			// instead of letting the caller's roam task walk the bot off the brush after
			// a single press.
			if (progresseuse)
			{
				objhold = true;
			}
		}
		else if (CBaseEntity* nearby = bot->FindNearestUseEntity(150.0f))
		{
			bot->ForcePlayerUse(nearby);
		}
		else
		{
			bot->GetControlInterface()->PressUseButton(0.5f);
		}

		break;
	}
	case NMRiHObjectiveKind::BREAK:
	{
		if (target != nullptr)
		{
			if (bot->GetRangeTo(targetorigin) > 200.0f)
			{
				return AITask<CNMRiHBot>::PauseFor(
					new CBotSharedGoToPositionTask<CNMRiHBot, CBaseBotPathCost>(bot, targetorigin, "NMRiH BreakTarget", false, false),
					"Moving closer to the breakable objective!");
			}

			if (!m_objinteractset)
			{
				m_objinteractset = true;
				m_objinteracttimer.Start(6.0f);
				m_objtargetidx = UtilHelpers::IndexOfEntity(target);
			}

			return PauseForBreakTarget(target, "Breaking the objective entity!");
		}

		break;
	}
	case NMRiHObjectiveKind::CARRY:
	{
		// Every CARRY outcome is "act at the volume and wait for the game's completion":
		// a plain Continue() here would drop the bot into the caller's roam task, which
		// can walk a carrier up to 10000u away from the drop point (and a follower that
		// happened to stand in the volume off with it). Hold instead (see the tail): the
		// self-position go-to completes on its first update and the next think
		// re-evaluates, so the walk to the drop-off point still runs from the arrival
		// gate above whenever the bot is not there yet.
		objhold = true;

		// Compound objective (nmo_toxtethdark objd): delivering the prop is only the
		// first half - the drop unlocks a button whose OnPressed is the map's only
		// ObjectiveComplete output (the wall it blows up has no OnBreak at all). Once
		// the prop has landed - dropped into the volume, or consumed mid-carry by the
		// unlock trigger - walk to the follow-up target and use it. Presses are
		// throttled: the completion output runs seconds behind the press (objd: 8s) and
		// a button whose outputs fire a hazard must not be mashed at point blank.
		if (!entry->postuse.empty() && m_objcarrydelivered)
		{
			CBaseEntity* followup = FindFirstCandidate(entry->postuse, pos, nullptr);

			if (followup != nullptr)
			{
				const Vector followuporigin = UtilHelpers::getWorldSpaceCenter(followup);

				if (bot->GetRangeTo(followuporigin) > 192.0f)
				{
					return AITask<CNMRiHBot>::PauseFor(
						new CBotSharedGoToPositionTask<CNMRiHBot, CBaseBotPathCost>(bot, followuporigin, "NMRiH PostuseTarget", false, false),
						"Moving to the objective's follow-up control!");
				}

				// A momentary rotary button (objk's valve wheel) is turned by the game's
				// own use code, so it gets the sustained press the USE case gives valves
				// (ForcePlayerUse holds +use for half a second per call). A func_button
				// fires OnPressed on a single edge and its outputs may fire a hazard
				// (objd's flame trap), so those stay throttled far apart.
				const char* fcls = gamehelpers->GetEntityClassname(followup);
				const bool rotary = fcls != nullptr && std::strstr(fcls, "rot_button") != nullptr;

				if (rotary || gpGlobals->curtime - m_objpostusepress >= 12.0f)
				{
					m_objpostusepress = gpGlobals->curtime;
					bot->ForcePlayerUse(followup);
				}

				break;
			}
		}

		// Carrying: the stand position switched to the drop-off point, so hold course -
		// but only while the item really came along. The game moves a picked-up prop
		// with its carrier and nothing else (attached via the carry code, or held in
		// the carrier's hands), so a prop left far behind means the pickup never took
		// or the item got dropped: clear the belief and fetch it again instead of
		// delivering thin air to the completion volume forever.
		if (m_objinteractset)
		{
			const bool carried = IsCarriedProp(bot, target, targetorigin, m_carrytrackprop, m_carrytrackbot, m_carrytrackstamp);

			if (carried)
			{
				// Drop at the volume: a floor-level completion brush (nmo_toxtethdark
				// objC's trigger_once *60, 46x34x22 at z 76-98, filtered to propp_objc*
				// and killing the touching prop) can only be fired by the prop itself,
				// and a held prop rides at eye height ~60u above it. The carrier has to
				// let go once it stands over the volume so the game drops the prop onto
				// the trigger; the cooldown keeps the next grab from snatching the prop
				// back before it has settled (or been Killed by the trigger it touched).
				if (trig != nullptr &&
					(botpos - trigcenter).Length2D() <= 40.0f &&
					gpGlobals->curtime - m_objlastcarrydrop >= 3.5f)
				{
					bot->ClearCarryHold();

					IPlayerController* dropctl = bot->GetControlInterface();

					if (dropctl != nullptr)
					{
						dropctl->ReleaseUseButton();
					}

					m_objinteractset = false;
					m_objinteracttimer.Invalidate();
					m_objlastcarrypress = -1000.0f;
					m_objcarrypressstart = -1000.0f;
					m_objcarrytruesince = -1.0f;
					m_objcarrylostsince = -1.0f;
					m_objlastcarrydrop = gpGlobals->curtime;
					// Compound objective: the prop is on its way into the volume; once it
					// lands (or the unlock trigger consumes it) the postuse branch at the
					// top of this case takes over.
					m_objcarrydelivered = true;

					Msg("[NMRiH] CARRY: dropping the item into the completion volume\n");
					break;
				}

				// Keep the press alive from the bot's own update: the delivery walk to
				// the drop-off point suspends this task for the whole route and a lapsed
				// +use would drop the prop mid-route.
				m_objcarrylostsince = -1.0f;
				bot->SetCarryHold(UtilHelpers::IndexOfEntity(target));
				break;
			}

			// Loss hysteresis: one think of "not carried" is NOT a drop. The game's
			// held position swings with the view and can dip out of every check for a
			// frame on a sharp turn, and a premature ClearCarryHold below releases the
			// +use that is the only thing keeping the prop in hand - the belief would
			// drop a prop the game had never lost (observed live on nmo_suzhou obj12:
			// armed, delivery walk started, self-released seconds later). Keep holding
			// through the grace window and only treat the item as gone once it has
			// stayed gone.
			if (m_objcarrylostsince < 0.0f)
			{
				m_objcarrylostsince = gpGlobals->curtime;
			}

			bot->SetCarryHold(UtilHelpers::IndexOfEntity(target));

			if (gpGlobals->curtime - m_objcarrylostsince < 1.5f)
			{
				break;
			}

			m_objinteractset = false;
			m_objinteracttimer.Invalidate();
			m_objlastcarrypress = -1000.0f;
			m_objcarrypressstart = -1000.0f;
			m_objcarrytruesince = -1.0f;
			m_objcarrylostsince = -1.0f;
			// The prop is gone from the carrier: release +use (the hold would otherwise
			// keep it down with no edge left to re-grab on) and fetch it again.
			bot->ClearCarryHold();

			if (gpGlobals->curtime - m_objcarryfaillog >= 10.0f)
			{
				m_objcarryfaillog = gpGlobals->curtime;
				Msg("[NMRiH] CARRY: the item is no longer with the carrier - fetching it again\n");
			}
		}

		// ENGINE TOUCH PICKUP IS NOT RELIABLE FOR A FAKE CLIENT, and firing an input on
		// the prop is not what a real survivor does either: the game's carry code runs
		// off the player's own +use. So pick the item up exactly like a player does -
		// snap the view onto it (an async turn would fire the press edge before the
		// game's use trace could see the prop) and pulse +use in short presses, so
		// every IN_USE press edge is a fresh pickup attempt. A few pulses run before
		// the belief arms the test walk to the drop point; if the item never came
		// along, the carry check above sends the bot back for it.
		if (target != nullptr)
		{
			// A drop at the volume just happened: let the prop fall, settle and the
			// trigger resolve (the delivered prop is Killed on touch) before pressing
			// +use again - an instant press edge would snatch the prop back mid-air
			// and the delivery would never land inside the brush.
			if (gpGlobals->curtime - m_objlastcarrydrop < 2.0f)
			{
				break;
			}

			// Stay inside the game's +use trace: it runs 85u from the eye. Measure the
			// window from the EYE, not the bot's origin - a grabbed prop lifts to eye
			// height, which pushed the old origin-based distance (64u of eye height
			// plus the lift) out of the 44u window and aborted the press loop right
			// after the grab: observed on nmo_suzhou obj10, where the IED held at eye
			// height for ~40s but the belief never armed, so no delivery walk started.
			// Ground prop case stays safe: at 44u horizontal the eye distance is
			// sqrt(44^2 + 54^2) ~ 70u, well under the 85u trace.
			const Vector eye = UtilHelpers::getEntityEyePosition(bot->GetEntity());

			if ((eye - targetorigin).Length() > 80.0f)
			{
				// Out of range: restart the press window so the sustained-carry arm
				// below can only fire on an in-range hold, not on a stale timestamp
				// left over from an earlier approach. Walk to within 25u of the item:
				// the default nav arrival left the bot ~50u out, where the eye-to-prop
				// distance (~78u) flickered right around the 80u press gate and the
				// fetch loop oscillated between "walk complete" and "out of range"
				// instead of ever pressing (observed live on nmo_suzhou obj06).
				m_objcarrypressstart = -1000.0f;
				m_objcarrytruesince = -1.0f;

				return AITask<CNMRiHBot>::PauseFor(
					new CBotSharedGoToPositionTask<CNMRiHBot, CBaseBotPathCost>(bot, targetorigin, "NMRiH CarryItem", false, false, false, 25.0f),
					"Moving to the pickup item!");
			}

			// Stamp the press session start BEFORE the retry check below reads it: on the
			// first in-range think the stale -1000 sentinel would otherwise satisfy the
			// 3s "never lifted" test and release the very press edge that was meant to grab.
			if (m_objcarrypressstart < 0.0f)
			{
				m_objcarrypressstart = gpGlobals->curtime;
				Msg("[NMRiH] CARRY: holding +use at the item\n");
			}

			IPlayerController* control = bot->GetControlInterface();

			if (control != nullptr)
			{
				// Keep the view ON the item for the whole press. The game's pickup only
				// reacts to a +use edge whose use trace sees the prop, and the combat aim
				// system tugs the view toward visible zombies every tick (observed live
				// on nmo_suzhou obj06: the eye trace sat on zombies hundreds of units
				// away and m_hUseEntity never latched onto the can), so the item aim must
				// be re-asserted on every think to win that race often enough. The held
				// height does not matter for the carry belief any more - the player_pickup
				// ground truth in IsCarriedProp covers it - and the delivery walk aims
				// forward on its own, which lifts the prop to its real carrying height
				// once it is genuinely in hand.
				control->SnapAimAt(targetorigin, IPlayerController::LOOK_CRITICAL);

				// The snap only pins the view for a single frame - RunLook consumes the
				// snap and then keeps converging on the last AimAt target, and the combat
				// aim re-asserts at tick rate - so between task thinks the view drifts
				// right back onto the nearest zombie and the held +use trace sweeps past
				// the item (observed live on nmo_suzhou obj20: eye angles sampled 20deg
				// off the prop every time while +use was held). Register the item as a
				// LOOK_CRITICAL aim as well: while it is active the priority guard inside
				// AimAt rejects the LOOK_COMBAT tug and the view converges onto the prop
				// and STAYS there, so every tick of the held press traces the item.
				control->AimAt(targetorigin, IPlayerController::LOOK_CRITICAL, 0.6f, "NMRiH carry pickup aim");

				// Hold +use continuously instead of pulsing it. NMRiH's player_pickup
				// drops a carried prop the instant the press lapses, and the old
				// 0.35s-on / 0.25s-off pulse dropped it back to the ground between every
				// attempt (observed live on nmo_suzhou obj19: the battery bobbed +8<->+31u
				// around the carrier's feet for a whole round while the belief never held).
				// One sustained press gives the game's pickup trace a single clean edge to
				// grab with and keeps the prop in hand afterwards.
				control->PressUseButton(0.5f);

				// A press that never lifted the prop means the first use trace missed (the
				// prop slid, or the aim was a frame early): drop the hold for a moment so
				// the next think's press is a fresh edge. Only done while nothing is
				// actually in hand, so a real carry is never released. The press session
				// restarts too, so the next press edge fires again with the view snapped
				// onto the item.
				if (!IsCarriedProp(bot, target, targetorigin, m_carrytrackprop, m_carrytrackbot, m_carrytrackstamp) &&
					gpGlobals->curtime - m_objcarrypressstart >= 3.0f &&
					gpGlobals->curtime - m_objlastcarrypress >= 1.5f)
				{
					m_objlastcarrypress = gpGlobals->curtime;
					m_objcarrypressstart = -1000.0f;
					control->ReleaseUseButton();
				}
			}

			// Arm only on a SUSTAINED carry: a single-think lift is physics noise (a zombie
			// or the bot's own hull nudging the prop), so the belief waits until the prop has
			// stayed in hand for a full second. This replaces the old fixed 6s press gate,
			// which both waited too long (an idle carrier drops the prop meanwhile) and
			// armed on one lucky think.
			if (IsCarriedProp(bot, target, targetorigin, m_carrytrackprop, m_carrytrackbot, m_carrytrackstamp))
			{
				if (m_objcarrytruesince < 0.0f)
				{
					m_objcarrytruesince = gpGlobals->curtime;
				}
			}
			else
			{
				m_objcarrytruesince = -1.0f;
			}

			if (m_objcarrytruesince >= 0.0f &&
				gpGlobals->curtime - m_objcarrytruesince >= 1.0f)
			{
				m_objinteractset = true;
				m_objinteracttimer.Start(6.0f);
				m_objtargetidx = UtilHelpers::IndexOfEntity(target);

				// The grab is real: from here the press must never lapse or the game
				// drops the prop, so hand it to the bot's own update (which keeps it
				// held across the delivery walk that suspends this task).
				bot->SetCarryHold(m_objtargetidx);

				Msg("[NMRiH] CARRY: item secured, walking to the drop-off\n");
			}

			break;
		}

		// Only the leader hunts for a prop: followers would all lunge at the same
		// nearest item and juggle it in and out of their hands.
		if (leader)
		{
			if (CBaseEntity* nearby = bot->FindNearestUseEntity(120.0f))
			{
				bot->ForcePlayerUse(nearby);
			}
			else
			{
				// Nothing left to fetch: the delivery may have consumed the prop and
				// spawned a plain +use trigger in its place (nmo_suzhou flare igniter),
				// so keep pressing use while standing in the volume.
				bot->GetControlInterface()->PressUseButton(0.5f);
			}
		}

		break;
	}
	case NMRiHObjectiveKind::ESCAPE:
	{
		// Most nmo_* maps name their first objective something like "leavestation", which the
		// offline table classified as ESCAPE. Only the final entry is the real extraction; earlier
		// ones are ordinary walk-to-boundary objectives.
		if (m_objindex + 1 >= objectivecount)
		{
			return RunExtraction(bot);
		}

		break;
	}
	case NMRiHObjectiveKind::DEFEND:
	{
		// Hold near the objective. Small roam keeps the bot from standing still forever.
		return AITask<CNMRiHBot>::PauseFor(
			new CBotSharedRoamTask<CNMRiHBot, CBaseBotPathCost>(bot, 300.0f, true, -1.0f, true),
			"Holding the objective area!");
	}
	case NMRiHObjectiveKind::MOVETO:
	default:
		break;
	}

	// Standing on the objective. Only advance when the game reports an objective completion:
	// the count comes from the extension's own objective_complete listener (CNMRiHMod::
	// FireGameEvent), so the bot stops faking progress (previously it jumped to the next
	// objective after 5 seconds on the spot regardless).
	const int objdonecount = nmrimod != nullptr ? nmrimod->GetObjectiveDoneCount() : 0;

	if (!m_objdonebrkset)
	{
		m_objdonebrkbaseline = objdonecount;
		m_objdonebrkset = true;
		m_objwaittimer.Start(NMRiH_OBJ_DONE_WAIT);
	}
	else if (objdonecount > m_objdonebrkbaseline)
	{
		// One map trigger can complete more than one objective (obj16b and obj17 share a
		// single touch trigger), so the index advances by how many the game actually
		// reported instead of a flat +1 that would strand the table behind the game.
		const int delta = objdonecount - m_objdonebrkbaseline;

		m_objdonebrkbaseline = objdonecount;
		m_objdonebrkset = false;
		m_objactiontimer.Invalidate();
		m_objwaittimer.Invalidate();
		m_objinteractset = false;
		m_objinteracttimer.Invalidate();
		m_objlastcarrydrop = -1000.0f;
		m_objtargetidx = 0;
		m_objtrigidx = 0;
		m_objtrigrots = 0;
		m_objtrigarrived = false;
		m_objtrigwait.Invalidate();
		m_objtrigroutetimer.Invalidate();
		m_objtrigroutedist = 0.0f;

		const int next = m_objindex + delta;
		m_objindex = next < objectivecount ? next : objectivecount;

		// Leave the chain once everything is done so the next think runs the extraction.
		return AITask<CNMRiHBot>::Continue();
	}

	// No forced fallback: the index only ever moves on the game's own objective_complete
	// event (or on the active-objective re-pin from the boundary ObjectiveBegin hook).
	// A throttled diagnostic line stays behind so a stalled objective is visible in the
	// SM log.
	if (!m_objactiontimer.HasStarted())
	{
		m_objactiontimer.Start(30.0f);
	}
	else if (m_objactiontimer.IsElapsed())
	{
		m_objactiontimer.Start(30.0f);

		if (bot->IsDebugging(BOTDEBUG_TASKS))
		{
			bot->DebugPrintToConsole(BOTDEBUG_TASKS, 255, 200, 0, "[NMRiH] objective %d waiting on the game's objective_complete", m_objindex + 1);
		}
	}

	// Objective hold: a trigger_progress_weapon bar only fills under a sustained +attack,
	// and a CARRY carrier must not leave the drop-off point, so the main task keeps
	// thinking (re-press + re-aim every tick, or re-check the arrival gate) until the
	// game reports the completion. A plain Continue() here would let the caller drop the
	// bot into a roam task that walks it off the brush / drop point after a single
	// action. The hold go-to aims at the bot's own position with a small reach distance,
	// so it completes on its first update and the next think acts immediately.
	if (objhold)
	{
		return AITask<CNMRiHBot>::PauseFor(
			new CBotSharedGoToPositionTask<CNMRiHBot, CBaseBotPathCost>(bot, bot->GetAbsOrigin(), "NMRiH Weld Hold", false, false, false, 4.0f),
			"Holding the weld!");
	}

	return AITask<CNMRiHBot>::Continue();
}

TaskResult<CNMRiHBot> CNMRiHBotMainTask::RunExtraction(CNMRiHBot* bot)
{
	CNMRiHMod* mod = CNMRiHMod::GetNMRiHMod();

	if (mod == nullptr || !mod->HasExtractionPosition())
	{
		return AITask<CNMRiHBot>::Continue();
	}

	// The game reports its own extraction state through its own events
	// (CNMRiHMod::FireGameEvent): 0 idle, 1 window open, 2 extracted, 3 failed.
	const int extractstate = mod->IsExtractionComplete() ? 2 : (mod->IsExtractionExpired() ? 3 : (mod->IsExtractionAvailable() ? 1 : 0));

	if (extractstate == 2)
	{
		if (bot->IsDebugging(BOTDEBUG_TASKS))
		{
			bot->DebugPrintToConsole(0, 220, 0, "[NMRiH] EXTRACT COMPLETE reported by the game");
		}

		return AITask<CNMRiHBot>::PauseFor(
			new CBotSharedRoamTask<CNMRiHBot, CBaseBotPathCost>(bot, 400.0f, true, -1.0f, true),
			"Extracted, waiting for the round to end!");
	}

	const Vector& center = mod->HasExtractionZone() ? mod->GetExtractionZoneCenter() : mod->GetExtractionPosition();
	const bool inside = mod->IsInExtractionZone(bot->GetAbsOrigin());
	const float holdtime = mod->GetExtractionTime();

	// Not inside the volume yet: walk into it. The volume center is used instead of the extract
	// point origin so the bot ends up inside the brush, not on its edge.
	if (!inside)
	{
		m_extractinside = false;
		m_extractholdtimer.Invalidate();

		if (bot->GetRangeTo(center) > 96.0f)
		{
			return AITask<CNMRiHBot>::PauseFor(
				new CBotSharedGoToPositionTask<CNMRiHBot, CBaseBotPathCost>(bot, center, "NMRiH Extraction", false, false),
				"Moving into the extraction zone!");
		}

		// Standing on the center but outside the brush (multi floor buildings): press nothing,
		// just stay and let the next think re-evaluate.
		return AITask<CNMRiHBot>::Continue();
	}

	if (!m_extractinside)
	{
		m_extractinside = true;
		m_extractholdtimer.Start(holdtime);

		if (bot->IsDebugging(BOTDEBUG_TASKS))
		{
			bot->DebugPrintToConsole(0, 180, 255, "[NMRiH] inside extraction zone, holding %.0fs", holdtime);
		}
	}

	// Holding the volume. Real survivors stand still; the bot only shuffles when shoved out.
	if (!m_extractholdtimer.IsElapsed())
	{
		if (bot->GetRangeTo(center) > 128.0f)
		{
			return AITask<CNMRiHBot>::PauseFor(
				new CBotSharedGoToPositionTask<CNMRiHBot, CBaseBotPathCost>(bot, center, "NMRiH Extraction", false, false),
				"Back into the extraction zone!");
		}

		return AITask<CNMRiHBot>::Continue();
	}

	return AITask<CNMRiHBot>::Continue();
}

TaskResult<CNMRiHBot> CNMRiHBotMainTask::OnTaskUpdate(CNMRiHBot* bot)
{
	CNMRiHMod* mod = CNMRiHMod::GetNMRiHMod();

	if (mod == nullptr)
	{
		return Continue();
	}

	// Dead bots wait here for a body. The respawn itself is owned by the mod-level
	// watchdog in CNMRiHMod::Update(), which runs from the game-frame tick, outside
	// of any task code. It must NOT be triggered from here: ForceSpawnNow() calls the
	// engine's CNMRiH_Player::Spawn vtable slot (24) - the very slot our per-entity
	// Spawn hook sits on - so the hook fires synchronously, CBaseBot::Spawn() runs
	// Reset(), and the whole task manager is destroyed underneath the Update() that
	// is still on the stack. The unwind then walks freed task memory (0xfeeefeee)
	// and the server dies on an access violation in ProcessTaskStart.
	if (!bot->IsAlive())
	{
		return Continue();
	}

	// DIAG: sample the clip BEFORE EnsureArmed tops it back up. A clip below
	// full means the bot actually fired its weapon since the last tick
	// (EnsureArmed would otherwise hide every shot by resetting to 30).
	{
		const CBotWeapon* wFir = bot->GetInventoryInterface()->GetActiveBotWeapon();
		CBaseEntity* wFirEnt = wFir ? wFir->GetEntity() : nullptr;

		if (wFirEnt != nullptr)
		{
			int clip = -1;
			entprops->GetEntProp(wFirEnt, Prop_Data, "m_iClip1", clip);

			static float s_firNext = 0.0f;

			if (clip >= 0 && clip < 30 && gpGlobals->curtime >= s_firNext)
			{
				s_firNext = gpGlobals->curtime + 1.0f;
				smutils->LogMessage(myself, "[NMRiH FIR] %s clip=%d (weapon fired)",
					bot->GetDebugIdentifier(), clip);
			}
		}
	}

	// Ensure a live bot holds a firearm so it can kill zombies regardless of
	// whether the body came from ForceSpawnNow() or the engine's round spawn.
	bot->EnsureArmed();

	// Instantiate + register the combat interface early (interfaces self-register
	// in their base constructor) so ICombat::Update() runs from the first tick:
	// it owns CombatAim + gated firing once a zombie becomes a primary known
	// threat. Cheap null-check after the first call.
	bot->GetCombatInterface();

	if (!mod->IsRoundActive())
	{
		bot->GetMovementInterface()->ClearStuckStatus("ROUND NOT ACTIVE!");
	}

	// Objective-chain bookkeeping runs BEFORE the combat path below. That path
	// returns as soon as a zombie is within engage range, which on a horde map is
	// essentially every tick - so keeping the re-pin down there starved it and the
	// table index stayed on the previous objective even after the game announced the
	// next one via the boundary's OnObjectiveBegin output (published to the
	// extension by the support plugin through the NavBotNMRIHModInterface native). All of
	// this only moves m_objindex when the active name maps to a different slot (and
	// the two resets are one-shot transitions), so running it ahead of combat is safe.
	if (mod->GetGameMode() == CNMRiHMod::NMRiHGamemodes::GAMEMODE_OBJECTIVE)
	{
		CNMRiHObjectiveTable* table = mod->GetObjectiveTable();

		if (table != nullptr && table->IsLoaded())
		{
			const int count = static_cast<int>(table->Size());

			// A new round restarts the chain at objective 1: drop the index (and every
			// per-objective gate) left over from the previous round.
			const bool roundactive = mod->IsRoundActive();

			if (roundactive && !m_lastroundactive)
			{
				m_objindex = 0;
				m_objtargetidx = 0;
				m_objdonebrkbaseline = 0;
				m_objdonebrkset = false;
				m_objactiontimer.Invalidate();
				m_objwaittimer.Invalidate();
				m_objinteractset = false;
				m_objinteracttimer.Invalidate();
				m_objlastcarrydrop = -1000.0f;
				m_objcarrydelivered = false;
				m_objpostusepress = -1000.0f;
				m_objtrigidx = 0;
				m_objtrigrots = 0;
				m_objtrigarrived = false;
				m_objtrigwait.Invalidate();
				m_objtrigroutetimer.Invalidate();
				m_objtrigroutedist = 0.0f;
			}

			m_lastroundactive = roundactive;

			if (m_lastobjectivecount != count)
			{
				m_objindex = 0;
				m_lastobjectivecount = count;
				m_objactiontimer.Invalidate();
				m_objinteractset = false;
				m_objinteracttimer.Invalidate();
				m_objtrigidx = 0;
				m_objtrigrots = 0;
				m_objtrigarrived = false;
				m_objtrigwait.Invalidate();
				m_objtrigroutetimer.Invalidate();
				m_objtrigroutedist = 0.0f;
			}

			// The game activates objective boundaries in its own order (nmo_suzhou runs
			// objective03 before objective02) and announces each one through the
			// boundary's OnObjectiveBegin output, which the support plugin publishes
			// to the extension (GetActiveBoundaryName). Follow it:
			// the ObjectiveComplete input only counts on the boundary the game is actually
			// waiting for, and guessing from the offline table order left the chain stuck
			// until the 30s timeout.
			const char* active = roundactive ? mod->GetActiveBoundaryName() : nullptr;

			if (active != nullptr && active[0] != '\0')
			{
				for (int i = 0; i < count; ++i)
				{
					const NMRiHObjectiveEntry* e = table->Get(static_cast<size_t>(i));

					if (e == nullptr || e->boundary.empty() || strcasecmp(e->boundary.c_str(), active) != 0)
					{
						continue;
					}

					if (i != m_objindex)
					{
						if (bot->IsDebugging(BOTDEBUG_TASKS))
						{
							bot->DebugPrintToConsole(0, 180, 255,
								"[NMRiH] active objective \"%s\" -> table index %i (was %i)",
								active, i + 1, m_objindex + 1);
						}

						m_objindex = i;
						m_objtargetidx = 0;
						m_objtrigidx = 0;
						m_objtrigrots = 0;
						m_objtrigarrived = false;
						m_objtrigwait.Invalidate();
						m_objtrigroutetimer.Invalidate();
						m_objtrigroutedist = 0.0f;
						// Re-base on the game's current completion count: the index just
						// jumped to whatever the game is actually waiting for, so old
						// completions must not be counted as this objective's delta.
						m_objdonebrkbaseline = mod->GetObjectiveDoneCount();
						m_objdonebrkset = false;
						m_objactiontimer.Invalidate();
						m_objwaittimer.Invalidate();
						m_objinteractset = false;
						m_objinteracttimer.Invalidate();
						m_objcarrydelivered = false;
						m_objpostusepress = -1000.0f;
					}

					break;
				}
			}
		}
	}

	// Held by a zombie: the engine will never send the alternating stick input a real
	// player produces, so the bot fights the grab itself.
	bot->BreakOutOfZombieGrab();

	// Always engage visible zombies first.
	const CKnownEntity* known = bot->GetSensorInterface()->GetPrimaryKnownThreat();

	// NMRiH's normal recognition pipeline never marks zombies as "aware"
	// (known-list entries never accumulate recognition time), so
	// GetPrimaryKnownThreat() would stay null and ICombat would never engage.
	// The direct-scan fallback below bridges this by installing a primary
	// threat override, which GetPrimaryKnownThreat() returns immediately and
	// UpdateKnownEntities() keeps visibility-current via IsAbleToSee(). If the
	// overridden zombie stops being a viable target (not visible and not seen
	// in the last 30s, e.g. it slipped away while alive), drop the override so
	// the fallback re-acquires the closest living zombie instead of the bot
	// marching off on objectives while a stale override blocks re-targeting.
	// (A dead override is already skipped by GetPrimaryKnownThreat's IsValid
	// check, so this only guards the alive-but-lost case. SetPrimaryThreatOverride
	// is public; GetPrimaryThreatOverride is protected, hence not used here.)
	if (known != nullptr && !known->IsVisibleNow() &&
		known->GetTimeSinceLastVisible() > 30.0f)
	{
		bot->GetSensorInterface()->SetPrimaryThreatOverride(nullptr);
		known = nullptr;
	}

	// DIAG (firing-gate probe): rate-limited dump of the exact state that
	// ICombat::FireWeaponAtEnemy gates on, to see why the bot holds fire:
	// known=primary threat resolved, vis=its IsVisibleNow, aimmatch=controller
	// aim target is the threat, aimon=aim converged, atk=ShouldAttack answer
	// (-1 = no threat), clip=active weapon clip. This runs while the main task
	// is active (fallback / combat entry); while the bot is paused inside the
	// combat behavior task it stays silent, which itself signals combat was
	// entered and the gate is owned by ICombat::Update from there on.
	{
		static float s_gateNext = 0.0f;

		if (gpGlobals->curtime >= s_gateNext)
		{
			s_gateNext = gpGlobals->curtime + 1.0f;

			CBaseEntity* kEnt = known != nullptr ? known->GetEntity() : nullptr;
			IPlayerController* input = bot->GetControlInterface();
			CBaseEntity* aimTgt = input->GetAimAtTarget();
			const CBotWeapon* w = bot->GetInventoryInterface()->GetActiveBotWeapon();
			CBaseEntity* wEnt = w != nullptr ? w->GetEntity() : nullptr;
			int clip = -1;

			if (wEnt != nullptr)
			{
				entprops->GetEntProp(wEnt, Prop_Data, "m_iClip1", clip);
			}

			int atk = -1;

			if (known != nullptr)
			{
				atk = static_cast<int>(bot->GetBehaviorInterface()->ShouldAttack(bot, known));
			}

			smutils->LogMessage(myself,
				"[NMRiH GATE] %s known=%d vis=%d aimmatch=%d aimon=%d atk=%d aimtgt=%s weapon=%s clip=%d",
				bot->GetDebugIdentifier(),
				known != nullptr ? 1 : 0,
				(known != nullptr && known->IsVisibleNow()) ? 1 : 0,
				(kEnt != nullptr && aimTgt == kEnt) ? 1 : 0,
				input->IsAimOnTarget() ? 1 : 0,
				atk,
				aimTgt != nullptr ? gamehelpers->GetEntityClassname(aimTgt) : "none",
				wEnt != nullptr ? gamehelpers->GetEntityClassname(wEnt) : "none",
				clip);
		}
	}

	if (known)
	{
		// Distance gate (see NMRiH_COMBAT_ENGAGE_RANGE): a threat seen across the
		// map must not swallow this update - the objective chain below only runs
		// when no combat branch returns first. The bot still fights everything
		// inside the bubble; beyond it the zombie has to close the distance first.
		const float knownDist = (bot->GetAbsOrigin() - known->GetLastKnownPosition()).Length();

		// Objective-hold priority (ShouldHoldWeldSpot): standing at a tool objective's
		// progress brush, or at a CARRY objective's pickup prop, outranks engaging a
		// zombie - the sustained weld / the pickup is what advances the chain, and on a
		// hotspot like the obj11 alley or the obj06 gas can any visible threat would
		// otherwise preempt the objective block forever.
		if (knownDist <= NMRiH_COMBAT_ENGAGE_RANGE && !ShouldHoldWeldSpot(bot))
		{
			if (known->IsVisibleNow())
			{
				// Firing is owned by ICombat::Update (aim-gated, timer-paced attack
				// button edges - the same path every other mod uses). The old raw
				// PressAttackButton(0.1f) here held the button down, so the
				// semi-auto pistol fired exactly one shot per engagement and could
				// fire a stray round before aim converged.
				return AITask<CNMRiHBot>::PauseFor(
					new CBotSharedDefaultCombatBehaviorTask<CNMRiHBot, CBaseBotPathCost>(),
					"Attacking NMRiH zombie!");
			}

			if (known->GetTimeSinceLastVisible() <= 30.0f)
			{
				CBaseEntity* targetEnt = known->GetEntity();
				if (targetEnt)
				{
					// Keep the bot aimed at the known threat so it enters FOV and
					// becomes a visible target for CBotSharedDefaultCombatBehaviorTask.
					// Move towards the last known position at the same time.
					bot->GetControlInterface()->AimAt(targetEnt,
						IPlayerController::LookPriority::LOOK_COMBAT, 0.5f,
						"NMRiH hunting zombie");
					bot->GetMovementInterface()->MoveTowards(known->GetLastKnownPosition());
				}
				return AITask<CNMRiHBot>::Continue();
			}
		}
	}

	// Direct zombie fallback: if the sensor has no known threat, scan the
	// NPC classnames directly for an alive zombie. s_npcentities is refreshed
	// on a timer and may be empty right after a round starts, so query the
	// entity list directly instead of relying on the cached vector.
	// Objective-hold priority (ShouldHoldWeldSpot) also skips this scan: registering
	// and chasing a fresh zombie would return Continue() before the objective block
	// ever runs the weld / the carry pickup.
	if (!known && !ShouldHoldWeldSpot(bot))
	{
		CBaseEntity* targetEnt = nullptr;
		edict_t* targetEdict = nullptr;

		// Get zombie classnames from gamedata (single source of truth).
		int classnameCount = 0;
		const char* const* zombieClassnames = CNMRiHBot::GetZombieClassnames(classnameCount);

		// Pick the CLOSEST alive zombie within the engage bubble, not the first
		// one found: anything farther must not be registered as a known threat,
		// because a fresh known entry makes the branch above hunt (and skip the
		// objective chain) on the very next update.
		float bestDist = NMRiH_COMBAT_ENGAGE_RANGE;

		for (int i = 0; i < classnameCount; i++)
		{
			int entity = INVALID_EHANDLE_INDEX;
			while ((entity = UtilHelpers::FindEntityByClassname(entity, zombieClassnames[i])) != INVALID_EHANDLE_INDEX)
			{
				edict_t* edict = nullptr;
				CBaseEntity* be = nullptr;
				if (!UtilHelpers::IndexToAThings(entity, &be, &edict))
					continue;

				// Combat-stall watchdog: a zombie this bot already deadlocked on
				// (sensor ignore, see CNMRiHBotSensor::UpdateCombatStall) must not
				// be re-registered here - the primary-threat override set below
				// would re-enter the very same combat pause on the next tick and
				// the objective chain would stay starved.
				if (be != nullptr && bot->GetSensorInterface()->IsIgnored(be))
					continue;

				if (be && !modhelpers->IsDead(be) && edict->GetCollideable() != nullptr)
				{
					float dist = (bot->GetAbsOrigin() - edict->GetCollideable()->GetCollisionOrigin()).Length();

					if (dist < bestDist)
					{
						bestDist = dist;
						targetEnt = be;
						targetEdict = edict;
					}
				}
			}
		}

		if (targetEnt)
		{
			// Register the zombie in the sensor's known list so that
			// GetPrimaryKnownThreat() finds it on subsequent ticks and the
			// normal combat path takes over.
			bot->GetSensorInterface()->AddKnownEntity(targetEnt);

			// Real line-of-sight check (sensor trace): never shoot through walls.
			const bool los = bot->GetSensorInterface()->IsAbleToSee(targetEnt, false);

			// Bridge the broken recognition pipeline: with confirmed line of
			// sight, make this zombie the primary threat override so
			// GetPrimaryKnownThreat() returns it (and ICombat::Update engages
			// and fires) even though the known-list entry never reaches the
			// 0.35s recognition time. Only override with LOS, so the bot keeps
			// closing in (MoveTowards below) while the zombie is behind cover
			// instead of standing frozen on a non-visible override.
			if (los)
			{
				bot->GetSensorInterface()->SetPrimaryThreatOverride(targetEnt);
				// Visible again: restart the blind-chase window (see m_fbchasetime).
				m_fbchasetime = gpGlobals->curtime;

				smutils->LogMessage(myself, "[NMRiH ENGAGE] %s threat-override %s dist=%.0f",
					bot->GetDebugIdentifier(), gamehelpers->GetEntityClassname(targetEnt), bestDist);
			}

			static float s_dbgNext = 0.0f;
			if (gpGlobals->curtime >= s_dbgNext)
			{
				s_dbgNext = gpGlobals->curtime + 10.0f;
				const CBotWeapon* w = bot->GetInventoryInterface()->GetActiveBotWeapon();
				CBaseEntity* wEnt = w ? w->GetEntity() : nullptr;
				int clip = -1;

				if (wEnt != nullptr)
				{
					entprops->GetEntProp(wEnt, Prop_Data, "m_iClip1", clip);
				}

				smutils->LogMessage(myself, "[NMRiH ATK] %s dist=%.0f los=%d target=%s weapon=%s clip=%d ammo=%d",
					bot->GetDebugIdentifier(), bestDist, los ? 1 : 0,
					gamehelpers->GetEntityClassname(targetEnt),
					wEnt != nullptr ? gamehelpers->GetEntityClassname(wEnt) : "none",
					clip, w ? w->GetAmmoLeft(bot) : -1);

				// DIAG: why does GetPrimaryKnownThreat() return null while a
				// zombie is this close? Dump the known-list state for the target.
				// sent=00000000 means CKnownEntity::GetEntity() is broken for this
				// NMRiH npc (then IsIgnored(nullptr)=true filters every entry out
				// and the bot can never leave the fallback path).
				const bool isKnown = bot->GetSensorInterface()->IsKnown(targetEnt);
				const CKnownEntity* kEntry = isKnown ? bot->GetSensorInterface()->GetKnown(targetEnt) : nullptr;

				if (kEntry != nullptr)
				{
					CBaseEntity* sent = kEntry->GetEntity();

					smutils->LogMessage(myself, "[NMRiH KNW] %s isknown=1 valid=%d obsolete=%d tsi=%.1f tsbk=%.2f alive=%d sent=%p target=%p",
						bot->GetDebugIdentifier(), kEntry->IsValid() ? 1 : 0, kEntry->IsObsolete() ? 1 : 0,
						kEntry->GetTimeSinceLastInfo(), kEntry->GetTimeSinceBecomeKnown(),
						UtilHelpers::IsEntityAlive(targetEnt) ? 1 : 0,
						static_cast<void*>(sent), static_cast<void*>(targetEnt));
				}
				else
				{
					smutils->LogMessage(myself, "[NMRiH KNW] %s isknown=0 right after AddKnownEntity (GetEntity() broken?)",
						bot->GetDebugIdentifier());
				}
			}

			// Blind-chase cap: without line of sight the MoveTowards below walks
			// the bot at the last known position with NO pathfinding, which ends
			// against world geometry (nmo_suzhou spawns turned zombies stuck in
			// walls all over the maintenance tunnel). Such a target used to
			// hijack this update forever - the objective chain at the bottom of
			// OnTaskUpdate never ran again and the bots marched in place for
			// minutes. A few sightless seconds of closing in are useful; after
			// that the fallback yields so the chain keeps moving. The zombie
			// re-enters the engage bubble later and gets engaged for real.
			const int fbent = gamehelpers->EntityToBCompatRef(targetEnt);

			if (m_fbchaseidx != fbent)
			{
				m_fbchaseidx = fbent;
				m_fbchasetime = gpGlobals->curtime;
			}

			if (los || gpGlobals->curtime - m_fbchasetime <= 4.0f)
			{
				bot->GetControlInterface()->AimAt(targetEnt,
					IPlayerController::LookPriority::LOOK_COMBAT, 0.5f,
					"NMRiH direct zombie attack");
				bot->GetMovementInterface()->MoveTowards(targetEdict->GetCollideable()->GetCollisionOrigin());

				// No raw attack-button press here: the fallback only exists to
				// register/aim at zombies before the sensor recognizes them. Once
				// recognized, GetPrimaryKnownThreat() returns the zombie and
				// ICombat::Update takes over aiming and gated firing. Holding the
				// attack button from this loop made the semi-auto pistol fire a
				// single shot and then never re-fire (button stuck down = no
				// press edge for the next shot).
				return AITask<CNMRiHBot>::Continue();
			}

			// Sightless too long: fall through to the wounded check and the
			// objective chain below instead of hugging the wall forever.
		}
	}

	// Wounded survivor: fall back towards the extraction instead of pushing deeper into
	// the map. NMRiH kills a lone survivor quickly once the horde surrounds it.
	const int maxhealth = bot->GetMaxHealth();

	if (maxhealth > 0 && bot->GetHealth() <= static_cast<int>(maxhealth * 0.30f) &&
		mod->IsExtractionAvailable() && mod->HasExtractionPosition() &&
		bot->GetRangeTo(mod->GetExtractionPosition()) > 300.0f)
	{
		return AITask<CNMRiHBot>::PauseFor(
			new CBotSharedGoToPositionTask<CNMRiHBot, CBaseBotPathCost>(bot, mod->GetExtractionPosition(), "NMRiH Retreat", false, false),
			"Falling back, low on health!");
	}

	// Objective maps: the offline generated table drives the objective chain.
	if (mod->GetGameMode() == CNMRiHMod::NMRiHGamemodes::GAMEMODE_OBJECTIVE)
	{
		CNMRiHObjectiveTable* table = mod->GetObjectiveTable();

		if (table != nullptr && table->IsLoaded())
		{
			int count = static_cast<int>(table->Size());

			// The game opened extraction: head for the zone no matter where the table
			// index currently sits (the last active boundary never moves past itself).
			if (mod->IsExtractionAvailable())
			{
				return RunExtraction(bot);
			}

			if (m_objindex >= count)
			{
				// Objective chain finished: the only thing left is the real extraction.
				return RunExtraction(bot);
			}

			const NMRiHObjectiveEntry* entry = table->Get(static_cast<size_t>(m_objindex));

			if (entry != nullptr)
			{
				// The snapshot behind sm_navbot_nmrih_objstatus is refreshed inside
				// RunTableObjective once the arrival test has resolved (leader role,
				// trigger brush, stand point), so the command shows exactly what the
				// task acted on this think.

				TaskResult<CNMRiHBot> result = RunTableObjective(bot, table, entry);

				if (result.IsRequestingChange())
				{
					return result;
				}
			}

			// The table has no work for this think - usually because the completion
			// brush is spawned a moment later by a point_template (nmo_suzhou obj11
			// welder brush *442 appears only once someone reaches the alley). The
			// fallback must therefore come back FAST: a map-wide roam kept the main
			// task suspended for minutes while the brush sat ready, and the bot
			// wandered toward the far end of the map instead of welding (observed
			// live: Roam task aged 192s, brush resolvable the whole time). Keep the
			// roam radius small so the destination is reached in seconds and the
			// next think re-runs RunTableObjective right away.
			return AITask<CNMRiHBot>::PauseFor(
				new CBotSharedRoamTask<CNMRiHBot, CBaseBotPathCost>(bot, 384.0f, true, -1.0f, true),
				"Roaming NMRiH map between objectives!");
		}

		// No table for this map: legacy distance based behaviour.
		if (mod->IsExtractionAvailable() && mod->HasExtractionPosition())
		{
			const Vector& pos = mod->GetExtractionPosition();

			if (bot->GetRangeTo(pos) > 250.0f)
			{
				return AITask<CNMRiHBot>::PauseFor(
					new CBotSharedGoToPositionTask<CNMRiHBot, CBaseBotPathCost>(bot, pos, "NMRiH Extraction", false, false),
					"Moving to extraction zone!");
			}
		}
		else if (mod->HasObjectivePosition())
		{
			const Vector& pos = mod->GetObjectivePosition();

			if (bot->GetRangeTo(pos) > 450.0f)
			{
				return AITask<CNMRiHBot>::PauseFor(
					new CBotSharedGoToPositionTask<CNMRiHBot, CBaseBotPathCost>(bot, pos, "NMRiH Objective", false, false),
					"Moving to current objective!");
			}
		}
	}
	else if (mod->GetGameMode() == CNMRiHMod::NMRiHGamemodes::GAMEMODE_SURVIVAL)
	{
		// Survival maps: hold the safe zone / rally anchor when one exists.
		if (mod->HasRallyPosition())
		{
			const Vector& pos = mod->GetRallyPosition();

			if (bot->GetRangeTo(pos) > 350.0f)
			{
				return AITask<CNMRiHBot>::PauseFor(
					new CBotSharedGoToPositionTask<CNMRiHBot, CBaseBotPathCost>(bot, pos, "NMRiH Rally", false, false),
					"Regrouping at survival safe zone!");
			}
		}
	}

	return AITask<CNMRiHBot>::PauseFor(
		new CBotSharedRoamTask<CNMRiHBot, CBaseBotPathCost>(bot, 10000.0f, true, -1.0f, true),
		"Roaming NMRiH map!");
}

const CKnownEntity* CNMRiHBotMainTask::SelectTargetThreat(CBaseBot* me, const CKnownEntity* threat1, const CKnownEntity* threat2)
{
	// A zombie already on top of the survivor is the only threat that matters: at this
	// range it is either grabbing or about to grab, and shooting something further away
	// leaves the bot held in place.
	constexpr float TOO_CLOSE = 96.0f;

	const bool t1close = threat1 != nullptr && threat1->GetEntity() != nullptr && me->GetRangeTo(threat1->GetEntity()) < TOO_CLOSE;
	const bool t2close = threat2 != nullptr && threat2->GetEntity() != nullptr && me->GetRangeTo(threat2->GetEntity()) < TOO_CLOSE;

	if (t1close != t2close)
	{
		return t1close ? threat1 : threat2;
	}

	return botsharedutils::threat::DefaultThreatSelection(me, threat1, threat2);
}

Vector CNMRiHBotMainTask::GetTargetAimPos(CBaseBot* me, CBaseEntity* entity, DesiredAimSpot desiredAim)
{
	return m_aimhelper.SelectAimPosition(static_cast<CNMRiHBot*>(me), entity, desiredAim);
}

Vector CNMRiHBotMainTask::GetAimPosition(CBaseBot* me, const Vector& pos, botweapons::AttackType attacktype)
{
	return m_aimhelper.SelectAimPosition(static_cast<CNMRiHBot*>(me), pos, attacktype);
}

QueryAnswerType CNMRiHBotMainTask::ShouldPickup(CBaseBot* me, CBaseEntity* item)
{
	if (item == nullptr)
	{
		return ANSWER_NO;
	}

	const char* classname = gamehelpers->GetEntityClassname(item);

	if (classname == nullptr)
	{
		return ANSWER_NO;
	}

	// NMRiH weapons start with fa_ / me_ / exp_ / tool_. Consumables are item_* but the
	// real classnames are plural / descriptive, so match the whole item_ family.
	if (std::strncmp(classname, "fa_", 3) == 0 ||
		std::strncmp(classname, "me_", 3) == 0 ||
		std::strncmp(classname, "exp_", 4) == 0 ||
		std::strncmp(classname, "tool_", 5) == 0 ||
		std::strncmp(classname, "item_", 5) == 0)
	{
		const WeaponInfo* info = extmanager->GetMod()->GetWeaponInfoManager()->GetClassnameInfo(classname);

		// Unknown classnames (consumables are usually not in weapons.cfg) are still worth grabbing.
		if (info == nullptr)
		{
			return ANSWER_YES;
		}

		if (info->GetPriority() > 0)
		{
			return ANSWER_YES;
		}
	}

	return ANSWER_NO;
}

// --- Objective chain debug -------------------------------------------------------
// Prints the chain exactly as the extension sees it: how many objectives the game has
// reported complete (its own objective_complete listener), the total from the offline
// table, the objective the game currently has active (ObjectiveBegin observed on the
// boundary), and every bot's table index. Read-only diagnostic: it can not advance the
// chain (completions only ever come from the game's own objective_complete event).
CON_COMMAND(sm_navbot_nmrih_objstatus, "Prints the NMRiH objective chain status (done/total, active objective, per-bot index).")
{
	CNMRiHMod* mod = CNMRiHMod::GetNMRiHMod();

	if (mod == nullptr)
	{
		Msg("[NMRiH] mod interface is NULL! \n");
		return;
	}

	CNMRiHObjectiveTable* table = mod->GetObjectiveTable();
	const int total = table != nullptr ? static_cast<int>(table->Size()) : 0;

	// Chain state tracked directly from the game: objective_complete counter, last
	// completed objective name, the active boundary published by the support plugin
	// through the NavBotNMRIHModInterface native (outputs only, no convar read) and
	// the extraction events.
	const int done = mod->GetObjectiveDoneCount();
	const char* lastname = mod->GetLastCompletedObjectiveName();
	const char* active = mod->GetActiveBoundaryName();
	const int exstate = mod->IsExtractionComplete() ? 2 : (mod->IsExtractionExpired() ? 3 : (mod->IsExtractionAvailable() ? 1 : 0));

	Msg("[NMRiH] OBJ CHAIN: done=%d/%d source=direct active=\"%s\" last=\"%s\" extraction=%d extract_state=%d \n",
		done, total,
		(active != nullptr && active[0] != '\0') ? active : "<none>",
		(lastname != nullptr && lastname[0] != '\0') ? lastname : "<none>",
		mod->IsExtractionAvailable() ? 1 : 0,
		exstate);

	// Resolve the game's active objective to its table slot (the same match the re-pin
	// logic performs every think) so the current head of the chain is visible.
	int activeidx = -1;

	if (active != nullptr && active[0] != '\0' && table != nullptr)
	{
		for (int i = 0; i < total; ++i)
		{
			const NMRiHObjectiveEntry* e = table->Get(static_cast<size_t>(i));

			if (e != nullptr && !e->boundary.empty() && strcasecmp(e->boundary.c_str(), active) == 0)
			{
				activeidx = i;
				break;
			}
		}
	}

	if (activeidx >= 0)
	{
		const NMRiHObjectiveEntry* e = table->Get(static_cast<size_t>(activeidx));
		int volcount = 0;

		if (e != nullptr && !e->trigmodel.empty())
		{
			volcount = 1;

			for (const char c : e->trigmodel)
			{
				if (c == ',')
				{
					volcount++;
				}
			}
		}

		Msg("[NMRiH] chain head: table[%d/%d] key=\"%s\" kind=%s tool=\"%s\" trig=\"%s\" volumes=%d \n",
			activeidx + 1, total,
			e != nullptr ? e->key.c_str() : "?",
			e != nullptr ? CNMRiHObjectiveTable::KindToString(e->kind) : "?",
			e != nullptr ? e->tool.c_str() : "",
			e != nullptr ? e->trigmodel.c_str() : "",
			volcount);

		// Live resolution of the entry's volumes and boundary, mirroring what
		// RunTableObjective does every think: a stall immediately shows whether the
		// trigger brush actually exists and where it sits in the world.
		if (e != nullptr)
		{
			char tv[8][64];
			int tcount = 0;

			{
				const char* p = e->trigmodel.c_str();

				while (*p != '\0' && tcount < 8)
				{
					while (*p == ' ' || *p == ',')
					{
						++p;
					}

					if (*p == '\0')
					{
						break;
					}

					size_t n = 0;

					while (p[n] != '\0' && p[n] != ',' && n < 63)
					{
						++n;
					}

					size_t m = n;

					while (m > 0 && (p[m - 1] == ' ' || p[m - 1] == '\t'))
					{
						--m;
					}

					if (m > 0)
					{
						std::memcpy(tv[tcount], p, m);
						tv[tcount][m] = '\0';
						++tcount;
					}

					p += n;
				}
			}

			for (int i = 0; i < tcount; ++i)
			{
				CBaseEntity* vol = CNMRiHBotMainTask::FindEntityByModel(tv[i]);

				if (vol != nullptr)
				{
					const Vector c = UtilHelpers::getWorldSpaceCenter(vol);
					Vector mins, maxs;
					UtilHelpers::getEntityBounds(vol, mins, maxs);
					const Vector sz = maxs - mins;
					const char* cls = gamehelpers->GetEntityClassname(vol);

					Msg("[NMRiH] chain volume %d/%d model=\"%s\" cls=\"%s\" center=<%.0f, %.0f, %.0f> size=<%.0f, %.0f, %.0f> \n",
						i + 1, tcount, tv[i], cls != nullptr ? cls : "?",
						c.x, c.y, c.z, sz.x, sz.y, sz.z);
				}
				else
				{
					Msg("[NMRiH] chain volume %d/%d model=\"%s\" MISSING \n", i + 1, tcount, tv[i]);
				}
			}

			CBaseEntity* bnd = CNMRiHBotMainTask::FindEntityByTarget(e->boundary.c_str());

			if (bnd == nullptr)
			{
				bnd = mod->ResolveObjectiveBoundary(activeidx);
			}

			if (bnd != nullptr)
			{
				const Vector c = UtilHelpers::getWorldSpaceCenter(bnd);
				const char* cls = gamehelpers->GetEntityClassname(bnd);

				Msg("[NMRiH] chain boundary cls=\"%s\" center=<%.0f, %.0f, %.0f> \n",
					cls != nullptr ? cls : "?", c.x, c.y, c.z);
			}
			else
			{
				Msg("[NMRiH] chain boundary NOT FOUND (target=\"%s\") \n", e->boundary.c_str());
			}
		}
	}
	else
	{
		Msg("[NMRiH] chain head: active objective \"%s\" matches no table entry \n",
			(active != nullptr && active[0] != '\0') ? active : "<none>");
	}

	int shown = 0;

	auto func = [&](CBaseBot* bot) {
		const int slot = bot->GetIndex();

		if (slot < 0 || slot >= NMRiH_CHAIN_DEBUG_SLOTS)
		{
			return;
		}

		const NMRiHChainBotDebug& dbg = s_chaindebug[slot];

		if (dbg.time <= 0.0f)
		{
			Msg("[NMRiH]   %s: no chain snapshot yet \n", bot->GetDebugIdentifier());
			shown++;
			return;
		}

		char idxstr[24];

		if (total <= 0)
		{
			ke::SafeSprintf(idxstr, sizeof(idxstr), "n/a");
		}
		else if (dbg.index >= total)
		{
			ke::SafeSprintf(idxstr, sizeof(idxstr), "DONE");
		}
		else
		{
			ke::SafeSprintf(idxstr, sizeof(idxstr), "%d/%d", dbg.index + 1, total);
		}

		const char* key = "?";
		const char* kind = "?";
		int volcount = 0;

		if (table != nullptr && dbg.index >= 0 && dbg.index < total)
		{
			const NMRiHObjectiveEntry* e = table->Get(static_cast<size_t>(dbg.index));

			if (e != nullptr)
			{
				key = e->key.c_str();
				kind = CNMRiHObjectiveTable::KindToString(e->kind);

				if (!e->trigmodel.empty())
				{
					volcount = 1;

					for (const char c : e->trigmodel)
					{
						if (c == ',')
						{
							volcount++;
						}
					}
				}
			}
		}

		const Vector botpos = bot->GetAbsOrigin();

		Msg("[NMRiH]   %s idx=%s entry=\"%s\" kind=%s trig=%d/%d rot=%d arrived=%d L=%d in=%d pw=%d wl=%d tf=%d bf=%d tgt=%d rng=%.0f/%.0f pos=<%.0f, %.0f, %.0f> stand=<%.0f, %.0f, %.0f> vol=<%.0f, %.0f, %.0f> age=%.1fs task=\"%s\" \n",
			bot->GetDebugIdentifier(), idxstr, key, kind,
			volcount > 0 ? dbg.trigidx + 1 : 0, volcount,
			dbg.trigrots,
			dbg.arrived ? 1 : 0,
			dbg.leader ? 1 : 0,
			dbg.inside ? 1 : 0,
			dbg.progressweld ? 1 : 0,
			dbg.weldlos ? 1 : 0,
			dbg.trigfound ? 1 : 0,
			dbg.boundaryfound ? 1 : 0,
			dbg.targetfound ? 1 : 0,
			bot->GetRangeTo(dbg.standpos), dbg.standradius,
			botpos.x, botpos.y, botpos.z,
			dbg.standpos.x, dbg.standpos.y, dbg.standpos.z,
			dbg.trigcenter.x, dbg.trigcenter.y, dbg.trigcenter.z,
			gpGlobals->curtime - dbg.time,
			(bot->GetBehaviorInterface() != nullptr) ? bot->GetBehaviorInterface()->GetTaskDebugString() : "NONE");
		shown++;
	};

	extmanager->ForEachBot(func);

	Msg("[NMRiH] chain snapshot: %d bot(s) \n", shown);
}


