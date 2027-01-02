#ifndef __NAVBOT_NMRIHBOT_MAIN_TASK_H_
#define __NAVBOT_NMRIHBOT_MAIN_TASK_H_

#include <string>
#include <bot/interfaces/aim.h>
#include <bot/interfaces/tasks.h>

class CNMRiHBot;
class CNMRiHObjectiveTable;
struct NMRiHObjectiveEntry;
enum class NMRiHObjectiveKind;

class CNMRiHBotMainTask : public AITask<CNMRiHBot>
{
public:
	CNMRiHBotMainTask() :
		m_objindex(0),
		m_lastobjectivecount(-1),
		m_objtargetidx(0),
		m_objdonebrkbaseline(0),
		m_objdonebrkset(false),
		m_objinteractset(false),
		m_objtrigidx(0),
		m_objtrigrots(0),
		m_objtrigarrived(false),
		m_objtrigroutedist(0.0f),
		m_objlastenrouteuse(-1000.0f),
		m_objlastcarrypress(-1000.0f),
		m_objcarrypressstart(-1000.0f),
		m_objcarryfaillog(-1000.0f),
		m_objcarrytruesince(-1.0f),
		m_objcarrylostsince(-1.0f),
		m_objlastcarrydrop(-1000.0f),
		m_objcarrydelivered(false),
		m_objpostusepress(-1000.0f),
		m_carrytrackprop(0.0f, 0.0f, 0.0f),
		m_carrytrackbot(0.0f, 0.0f, 0.0f),
		m_carrytrackstamp(-1000.0f),
		m_lastroundactive(false),
		m_extractinside(false),
		m_fbchaseidx(0),
		m_fbchasetime(-1000.0f)
	{
	}

	AITask<CNMRiHBot>* InitialNextTask(CNMRiHBot* bot) override;
	TaskResult<CNMRiHBot> OnTaskUpdate(CNMRiHBot* bot) override;

	const CKnownEntity* SelectTargetThreat(CBaseBot* me, const CKnownEntity* threat1, const CKnownEntity* threat2) override;
	Vector GetTargetAimPos(CBaseBot* me, CBaseEntity* entity, DesiredAimSpot desiredAim = AIMSPOT_NONE) override;
	Vector GetAimPosition(CBaseBot* me, const Vector& pos, botweapons::AttackType attacktype = botweapons::AttackType::MAX_ATTACK_TYPES) override;
	QueryAnswerType ShouldPickup(CBaseBot* me, CBaseEntity* item) override;

	const char* GetName() const override { return "NMRiHMainTask"; }

private:
	IBotAimHelper<CNMRiHBot> m_aimhelper;

	// Objective table driving state. m_objindex advances as objectives are reached.
	int m_objindex;
	int m_lastobjectivecount;
	CountdownTimer m_objactiontimer;
	// Objective completion gating: only advance when the engine reports a completed objective
	// (counted from the extension's own objective_complete event listener, see CNMRiHMod).
	// The extension never sends ObjectiveComplete itself; the map's own completion trigger
	// fires it when the bot physically reaches / interacts with it.
	int m_objdonebrkbaseline;
	bool m_objdonebrkset;
	CountdownTimer m_objwaittimer;
	// Genuine interaction state: an objective that needs a real action (use / break / carry /
	// burn) keeps the bot on the interactable until the action has been performed, then walks
	// into the map's completion trigger volume so the game fires objective_complete itself.
	CountdownTimer m_objinteracttimer;
	bool m_objinteractset;
	// The interactable this objective locked onto (entity index, 0 = none). Remembered so the
	// phase gate can tell when a broken door or a consumed item is actually gone instead of
	// latching onto whatever entity happens to be nearest afterwards.
	int m_objtargetidx;
	// Multi-volume completion triggers: comma separated trigmodel entries are worked
	// one at a time (m_objtrigidx = current slot, m_objtrigrots = rotations already
	// spent so a two-volume objective cannot ping-pong forever once both failed).
	// m_objtrigwait times the hold inside the current volume, the route timer with
	// its best-distance tracking tells a blocked route (rotate now) apart from a
	// long healthy walk (keep going).
	int m_objtrigidx;
	int m_objtrigrots;
	bool m_objtrigarrived;
	CountdownTimer m_objtrigwait;
	CountdownTimer m_objtrigroutetimer;
	float m_objtrigroutedist;
	// Throttle for the door/button presses performed while walking to (or standing
	// at) an objective: several completion volumes sit behind a door the map only
	// opens through +use.
	float m_objlastenrouteuse;
	// Genuine carry verification (CARRY objectives): when the last +use re-press fired,
	// when the current press session started, the last "item left the carrier" report, and
	// the instant the prop last became continuously in-hand. NMRiH drops a carried prop the
	// moment +use lapses, so the pickup press is held (not pulsed) and the belief only arms
	// once the prop has stayed in hand for a second - a single-think lift is physics noise
	// (a zombie or the bot's own hull nudging the prop), not a carry. The game only moves a
	// picked-up prop with its carrier, so the delivery walk doubles as the pickup test: a
	// prop left far behind clears the belief and the bot fetches it again.
	float m_objlastcarrypress;
	float m_objcarrypressstart;
	float m_objcarryfaillog;
	float m_objcarrytruesince;
	float m_objcarrylostsince;
	// Timestamp of the last drop-at-volume release: the prop needs a beat to settle
	// onto the floor trigger (and the delivered one to be Killed by it) before the
	// carrier presses +use again, or the press edge snatches the prop back mid-air.
	float m_objlastcarrydrop;
	// Compound CARRY objective (postuse): the carried prop has been delivered - dropped
	// into the completion volume, or consumed by the map's unlock trigger (a health-0
	// prop is invulnerable to everything else, so "locked prop vanished" can only mean
	// that). The objective is not complete until the follow-up use target has been used
	// (nmo_toxtethdark objd: the TNT unlocks func_button toxteth_tnt_flame, whose
	// OnPressed is the only ObjectiveComplete output).
	bool m_objcarrydelivered;
	// Last press of the follow-up use target: the map's completion output runs seconds
	// behind the press (objd: 8s) and a button whose outputs fire a hazard must not be
	// mashed at point blank, so presses are throttled far apart.
	float m_objpostusepress;
	// Carry ground-truth tracking for IsCarriedProp: the last sampled prop and carrier
	// origins and the last time the prop was seen moving with its carrier. A genuinely
	// held prop translates with the player (the game only ever moves it that way), which
	// tells a real carry apart from a +use latch aimed at a prop that never left the
	// ground - the one case the m_hUseEntity ground truth cannot separate on its own.
	Vector m_carrytrackprop;
	Vector m_carrytrackbot;
	float m_carrytrackstamp;
	// Round tracking: a new round restarts the chain at objective 1, so any index left over
	// from the previous round has to be dropped on the inactive -> active transition.
	bool m_lastroundactive;
	// Extraction hold: NMRiH only extracts a survivor that stays inside the extraction brush for
	// the extract point's hold time, so the bot holds the volume and reports how long it has been in.
	CountdownTimer m_extractholdtimer;
	bool m_extractinside;
	// Direct-scan fallback blind chase: which zombie the fallback is currently
	// walking at without a path (entity index) and since when. Caps the
	// wall-hugging march so an unreachable zombie cannot starve the objective
	// chain at the bottom of OnTaskUpdate forever.
	int m_fbchaseidx;
	float m_fbchasetime;

	TaskResult<CNMRiHBot> RunTableObjective(CNMRiHBot* bot, const CNMRiHObjectiveTable* table, const NMRiHObjectiveEntry* entry);
	TaskResult<CNMRiHBot> RunExtraction(CNMRiHBot* bot);
	// Spawns a break-entity subtask that yields the instant the game's active boundary
	// moves on: the main task is paused while a subtask runs, so its re-pin logic
	// cannot follow the game from inside a dead break task (see the abort hook in the
	// shared break task for the nmo_toxtethdark objB stranding this prevents).
	TaskResult<CNMRiHBot> PauseForBreakTarget(CBaseEntity* target, const char* reason);
	// True while this bot stands within weld range and line of sight of the current
	// objective's trigger_progress_weapon brush: the sustained +attack weld must not be
	// preempted by the combat branch (nmo_suzhou obj11 alley is a zombie hotspot).
	bool ShouldHoldWeldSpot(CNMRiHBot* bot);

public:
	// Entity lookups shared with sm_navbot_nmrih_objstatus so the console command
	// resolves volumes and boundaries exactly like the task does.
	static CBaseEntity* FindEntityByTarget(const char* targetname);
	static CBaseEntity* FindEntityByModel(const char* modelname);
	static CBaseEntity* FindFirstCandidate(const std::string& candidates, const Vector& nearpos, Vector* origin);
	static CBaseEntity* FindObjectiveInteractable(NMRiHObjectiveKind kind, const Vector& around, float range, Vector* origin);
	static CBaseEntity* FindGroundTool(const char* toolclass, const Vector& around, Vector* origin);
};

#endif // !__NAVBOT_NMRIHBOT_MAIN_TASK_H_

