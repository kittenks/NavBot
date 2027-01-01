#ifndef __NAVBOT_NMRIHBOT_H_
#define __NAVBOT_NMRIHBOT_H_

#include <memory>
#include <bot/basebot.h>
#include "nmrihbot_sensor.h"
#include "tasks/nmrihbot_main_task.h"

class CNMRiHBot;

using CNMRiHBotBehavior = CDefaultBehaviorImplementation<CNMRiHBot, AITaskManager<CNMRiHBot>, CNMRiHBotMainTask>;

class CNMRiHBot : public CBaseBot
{
public:
	CNMRiHBot(edict_t* edict);
	~CNMRiHBot() override;

	IBehavior* GetBehaviorInterface() const override;
	ISensor* GetSensorInterface() const override;

	// NMRiH co-op: survivors are on team 0; 1 is spectator/unassigned.
	bool HasJoinedGame() override;
	// NMRiH has a single join command: "joingame".
	void TryJoinGame() override;

	void FirstSpawn() override;
	void Spawn() override;
	void Update() override;
	bool IsAbleToBreak(CBaseEntity* entity, const int flags = 0) override;

	int GetMyNMRiHTeam() const { return GetCurrentTeamIndex(); }

	// --- Engine bypass for fake clients -----------------------------------------
	// A fake client produces no real usercmd stream, so the interactions the engine
	// normally performs on behalf of a player (CBasePlayer::PlayerUse, hold-to-use,
	// touch pickups) are skipped or unreliable. These helpers call the engine directly
	// with the bot as the activator instead of waiting for a button press to travel
	// through the usercmd pipeline. No SourceMod plugin hook is involved.
	bool ForceSpawnNow();
	// Ensures a live bot holds a firearm (called once per spawned life).
	void EnsureArmed();
	// Moves the bot off a shared spawn point so fake clients stop colliding with each other.
	void SpreadFromCrowd();
	// True for the single bot allowed to walk the exact objective point; the others hold ring positions.
	bool IsObjectiveLeader() const;
	bool ForcePlayerUse(CBaseEntity* target);
	// Invokes the game's own CNMRiH_Trigger_ProgressWeapon::StartUsing (vtable slot
	// 104) with this bot as the activator and the given tool entity as "other".
	// The game validates the held tool and runs its own progress timer.
	bool ForcePlayerWeld(CBaseEntity* trig, CBaseEntity* weapon = nullptr);
	CBaseEntity* FindNearestUseEntity(float maxrange) const;
	// Nearest door / button / gate within flat range and generous vertical tolerance.
	// Separate from FindNearestUseEntity so loose ground pickups (walkie-talkies,
	// shovels) never mask the closed door that blocks the nav path to the objective.
	CBaseEntity* FindNearestDoorEntity(float maxrange = 280.0f) const;
	// Tool-gated objective weapons: activates the named hand tool (tool_welder,
	// tool_extinguisher) when it already sits in the inventory and reports whether
	// it is now the active weapon. trigger_progress_weapon brushes only fill while
	// the matching tool is held, so the objective task calls this every think.
	bool ActivateToolIfHeld(const char* toolclass);
	// Last-resort tool grant: NMRiH hand tools (tool_welder / tool_extinguisher) do not
	// land in m_hMyWeapons when picked up off the ground and carry no m_hOwnerEntity, so
	// ActivateToolIfHeld can never see the one the bot just ForcePlayerUse'd and the
	// objective task would chase ground welders forever without ever welding. When the
	// world pickup has not produced an activated tool, hand the bot the tool directly via
	// CBasePlayer::GiveNamedItem (the same path that arms it with a sidearm) so it sits in
	// m_hMyWeapons and ActivateToolIfHeld can activate it. Rate-limited; never fakes the
	// objective - the game still fires objective_complete from the real weld.
	void EnsureToolGranted(const char* toolclass);
	// Set by the main task while the current table objective needs a hand tool.
	// EnsureArmed uses it to keep the active tool from being swapped back to a
	// firearm mid-progress-bar (and to switch back once the objective is over).
	void SetToolObjectiveActive(bool active) { m_toolobjective = active; }
	bool BreakOutOfZombieGrab(const float grabrange = 60.0f);
	// Hold-to-carry support for CARRY objectives: NMRiH releases a carried prop the
	// moment +use stops, and the delivery walk suspends the main task (PauseFor), so
	// the press has to be re-armed from the bot's own periodic update instead of the
	// task's think. The main task refreshes the hold while a carry is in progress;
	// it lapses on its own when the task stops refreshing (objective change, lost
	// prop, death), which releases +use and lets a later pickup press fire a fresh
	// edge.
	void SetCarryHold(int entidx);
	void ClearCarryHold();

	// Returns the zombie classnames from gamedata ISensor_NPCList (single source of truth).
	// Falls back to a hardcoded list if gamedata is unavailable.
	static const char* const* GetZombieClassnames(int& count);

private:
	mutable std::unique_ptr<CNMRiHBotBehavior> m_nmrihbehavior;
	mutable std::unique_ptr<CNMRiHBotSensor> m_nmrihsensor;
	bool m_armedThisLife = false;
	// True once a sidearm has been upgraded to the loadout kit's primary this life.
	// The upgrade is one-shot so a pistol-only kit never rescans forever.
	bool m_bPrimaryUpgraded = false;
	// Timestamp of the last re-arm attempt. The unarmed path is rate-limited with
	// this so a persistent me_fists state never floods the console or stacks up
	// duplicate weapon entities while GiveNamedItem keeps getting retried. The
	// sidearm->primary upgrade scan shares this gate.
	float m_lastArmAttempt = -1000.0f;
	// True only while the active table objective requires a hand tool: the sidearm ->
	// primary upgrade in EnsureArmed must not steal an active welder, but once the
	// tool objective is over the held tool counts as spent and upgrades back.
	bool m_toolobjective = false;
	// Timestamp of the last EnsureToolGranted grant, so a tool objective that never
	// activates retries the GiveNamedItem fallback at a bounded rate instead of every think.
	float m_lastToolGrantAttempt = -1000.0f;
	// Carry hold state (see SetCarryHold): the prop entity index being carried and
	// the time until which Update() keeps +use pressed. Refreshed by the main task.
	int m_carryholdidx = -1;
	float m_carryholduntil = 0.0f;

	// Scans m_hMyWeapons for the best firearm the bot actually owns (preferred
	// primaries first, sidearms excluded). Returns nullptr when the inventory
	// holds no better gun than the fallback pistol.
	CBaseEntity* FindBestInventoryWeapon();
	// Feeds the weapon's clip, activates it via Weapon_Switch, and falls back to a
	// direct m_hActiveWeapon write. Returns true when the weapon became active.
	bool ActivateWeapon(CBaseEntity* weapon);
};

#endif // !__NAVBOT_NMRIHBOT_H_
