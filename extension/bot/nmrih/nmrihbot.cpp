#include NAVBOT_PCH_FILE
#include <extension.h>
#include <manager.h>
#include <mods/nmrih/nmrih_mod.h>
#include <util/commandargs_episode1.h>
#include <util/entprops.h>
#include <util/helpers.h>
#include <util/sdkcalls.h>
#include <sdkports/sdk_entityoutput.h>
#include <bot/interfaces/behavior.h>
#include <bot/interfaces/playercontrol.h>
#include <bot/interfaces/path/meshnavigator.h>
#include "nmrihbot.h"

// MSVC x86 uses __thiscall (this in ECX); all other targets (Linux x86/x64,
// Windows x64) pass the explicit void* first argument via the platform ABI.
#if defined(_WIN32) && !defined(_WIN64)
#define NMRIH_THISCALL __thiscall
#else
#define NMRIH_THISCALL
#endif

// --- Direct engine spawn support ------------------------------------------------
// A dedicated NMRiH server never starts a round with only fake clients connected, so
// nothing ever calls the player Spawn and every bot stays a bodiless spectator. The
// spawn is invoked through the CNMRiH_Player vtable slot that the community gamedata
// documents for NMRiH. Guarded on purpose: one spawn per call, never on a live bot.
static ConVar nmrih_spawn_slot("sm_navbot_nmrih_spawn_slot", "-1", FCVAR_CHEAT,
	"NMRiH CNMRiH_Player::Spawn vtable slot override (-1 = gamedata 'Spawn').");

// Resolve a vtable slot index from gamedata (platform-specific), with an
// optional ConVar override for emergency tuning. Returns -1 if missing or
// out of range; callers MUST bail out instead of using a hardcoded slot.
static int NMRiHVTableSlot(const char* gdName, int cvarOverride, const char* backupName = nullptr)
{
	if (cvarOverride >= 0 && cvarOverride < 1024)
	{
		return cvarOverride;
	}
	return UtilHelpers::gamedata::GetVTableSlot(gdName, backupName);
}

CNMRiHBot::CNMRiHBot(edict_t* edict) :
	CBaseBot(edict)
{
	// Create the NMRiH sensor immediately so it registers itself in m_interfaces
	// and ISensor::Update() runs every frame (collects zombies, builds known list).
	m_nmrihsensor = std::make_unique<CNMRiHBotSensor>(this);
}

CNMRiHBot::~CNMRiHBot()
{
}

IBehavior* CNMRiHBot::GetBehaviorInterface() const
{
	if (!m_nmrihbehavior)
	{
		m_nmrihbehavior = std::make_unique<CNMRiHBotBehavior>(const_cast<CNMRiHBot*>(this));
	}
	return m_nmrihbehavior.get();
}

ISensor* CNMRiHBot::GetSensorInterface() const
{
	if (!m_nmrihsensor)
	{
		m_nmrihsensor = std::make_unique<CNMRiHBotSensor>(const_cast<CNMRiHBot*>(this));
	}
	return m_nmrihsensor.get();
}

bool CNMRiHBot::HasJoinedGame()
{
	return GetCurrentTeamIndex() == 0;
}

void CNMRiHBot::TryJoinGame()
{
	DelayedFakeClientCommand("joingame");
}

void CNMRiHBot::FirstSpawn()
{
	CBaseBot::FirstSpawn();
	engine->SetFakeClientConVarValue(GetEdict(), "cl_playermodel", "random");
}

bool CNMRiHBot::IsAbleToBreak(CBaseEntity* entity, const int flags)
{
	if (entity != nullptr)
	{
		const char* classname = gamehelpers->GetEntityClassname(entity);

		// Player-placed barricades and map doors are interacted with, not shot.
		if (classname != nullptr &&
			(std::strcmp(classname, "prop_barricade") == 0 ||
			 std::strcmp(classname, "nmrih_barricade_prop") == 0 ||
			 std::strcmp(classname, "prop_door_rotating") == 0))
		{
			return false;
		}
	}

	return CBaseBot::IsAbleToBreak(entity, flags);
}

// Live state of every NMRiH bot: team, alive flag, origin, speed, running task and
// the navigator goal. Used to verify on a real server that the bots actually move
// towards their objective instead of standing still.
CON_COMMAND(sm_navbot_nmrih_status, "Prints the NMRiH bots state (team, position, velocity, active task).")
{
	CNMRiHMod* mod = CNMRiHMod::GetNMRiHMod();

	if (mod != nullptr)
	{
		Msg("[NMRiH] gamemode=%i roundactive=%i extraction=%i objtable=%i \n",
			static_cast<int>(mod->GetGameMode()),
			mod->IsRoundActive() ? 1 : 0,
			mod->IsExtractionAvailable() ? 1 : 0,
			static_cast<int>(mod->GetObjectiveTable()->Size()));
	}
	else
	{
		Msg("[NMRiH] mod interface is NULL! \n");
	}

	int total = 0;

	auto func = [&total](CBaseBot* bot) {
		total++;

		CNMRiHBot* nmbot = dynamic_cast<CNMRiHBot*>(bot);
		const Vector origin = bot->GetAbsOrigin();
		const Vector velocity = bot->GetAbsVelocity();
		const char* taskname = "NONE";
		const char* goalinfo = "no navigator";

		if (bot->GetBehaviorInterface() != nullptr)
		{
			const char* dbg = bot->GetBehaviorInterface()->GetTaskDebugString();

			if (dbg != nullptr)
			{
				taskname = dbg;
			}
		}

		CMeshNavigator* nav = bot->GetActiveNavigator();
		char goalbuf[128]{};

		if (nav != nullptr)
		{
			const BotPathSegment* goal = nav->GetGoalSegment();

			if (goal != nullptr)
			{
				ke::SafeSprintf(goalbuf, sizeof(goalbuf), "goal=<%.1f, %.1f, %.1f> range=%.0f",
					goal->goal.x, goal->goal.y, goal->goal.z, bot->GetRangeTo(goal->goal));
				goalinfo = goalbuf;
			}
			else
			{
				goalinfo = "navigator without goal";
			}
		}

		Msg("[NMRiH] bot#%i team=%i alive=%i hp=%i/%i nmrih=%i speed=%.0f pos=<%.0f, %.0f, %.0f> task=\"%s\" %s \n",
			bot->GetIndex(),
			bot->GetCurrentTeamIndex(),
			bot->IsAlive() ? 1 : 0,
			bot->GetHealth(), bot->GetMaxHealth(),
			nmbot != nullptr ? 1 : 0,
			velocity.AsVector2D().Length(),
			origin.x, origin.y, origin.z,
			taskname, goalinfo);
	};

	extmanager->ForEachBot(func);

	Msg("[NMRiH] total bots: %i \n", total);
}

// Re-sends the mod join command ("joingame") to every bot. Useful when a fake client
// is stuck as a spectator and the mod refuses to place it in the world.
CON_COMMAND(sm_navbot_nmrih_joingame, "Sends the NMRiH join command to every bot.")
{
	int count = 0;

	auto func = [&count](CBaseBot* bot) {
		if (!bot->HasJoinedGame())
		{
			bot->DelayedFakeClientCommand("joingame");
			count++;
		}
	};

	extmanager->ForEachBot(func);

	Msg("[NMRiH] sent joingame to %i bot(s). \n", count);
}

// NMRiH starts a round by firing the "Start" input on its game state entity
// (classname contains "game_state"). On a server without any human client the round
// never begins on its own, so nothing spawns and no bot can play. This command finds
// that entity and fires the input through the engine, which is the same thing the mod
// does internally; it also reports what was found so a map without such an entity can
// be identified.
CON_COMMAND(sm_navbot_nmrih_fireclass, "Fires an input on every entity whose classname contains the given substring. Usage: sm_navbot_nmrih_fireclass <classname substring> <input> [activator]")
{
	DECLARE_COMMAND_ARGS;

	if (args.ArgC() < 3)
	{
		Msg("[NMRiH] usage: sm_navbot_nmrih_fireclass <classname substring> <input> [activator entity index] \n");
		return;
	}

	const char* classfilter = args.Arg(1);
	const char* input = args.Arg(2);
	CBaseEntity* activator = nullptr;

	if (args.ArgC() >= 4)
	{
		activator = gamehelpers->ReferenceToEntity(atoi(args.Arg(3)));
	}

	int matched = 0;

	for (int i = 0; i < gpGlobals->maxEntities; i++)
	{
		edict_t* edict = gamehelpers->EdictOfIndex(i);

		if (edict == nullptr || edict->IsFree() || edict->GetIServerEntity() == nullptr)
		{
			continue;
		}

		const char* cls = gamehelpers->GetEntityClassname(edict);

		if (cls == nullptr || V_stristr(cls, classfilter) == nullptr)
		{
			continue;
		}

		CBaseEntity* entity = edict->GetIServerEntity()->GetBaseEntity();

		if (entity == nullptr)
		{
			continue;
		}

		variant_t value;
		sdkcalls->CBaseEntity_AcceptInput(entity, input, activator, activator, value, 0);
		matched++;

		Msg("[NMRiH] fireclass %s -> #%i %s input=%s \n", classfilter, i, cls, input);
	}

	Msg("[NMRiH] fireclass matched=%i input=%s \n", matched, input);
}

CON_COMMAND(sm_navbot_nmrih_roundstart, "Fires the NMRiH game state Start input to begin a round.")
{
	int found = -1;
	char classname[128]{};
	int candidates = 0;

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

		if (std::strstr(cls, "game_state") != nullptr || std::strstr(cls, "gamestate") != nullptr ||
			std::strstr(cls, "nmrih_state") != nullptr)
		{
			candidates++;

			if (found < 0)
			{
				found = index;
				ke::SafeSprintf(classname, sizeof(classname), "%s", cls);
			}
		}

		return true;
	};

	UtilHelpers::ForEveryEdict(func);

	if (found < 0)
	{
		Msg("[NMRiH] no game state entity found on this map, cannot fire Start input. \n");
		return;
	}

	char cmd[128]{};
	ke::SafeSprintf(cmd, sizeof(cmd), "ent_fire %i Start\n", found);
	engine->ServerCommand(cmd);

	Msg("[NMRiH] fired Start on entity #%i (class \"%s\"), %i candidate(s) found. \n", found, classname, candidates);
}

// --- Engine bypass ---------------------------------------------------------------
// The mod only hands out bodies and interactions to real clients, so the fake client
// side drives the engine itself. Everything below runs without any SourceMod hook.

bool CNMRiHBot::ForceSpawnNow()
{
	if (IsAlive())
	{
		return true;
	}

	edict_t* edict = GetEdict();

	if (edict == nullptr || edict->IsFree())
	{
		return false;
	}

	IServerEntity* serverentity = edict->GetIServerEntity();

	if (serverentity == nullptr)
	{
		return false;
	}

	CBaseEntity* entity = serverentity->GetBaseEntity();

	if (entity == nullptr)
	{
		return false;
	}

	void** vtable = *reinterpret_cast<void***>(entity);

	if (vtable == nullptr)
	{
		return false;
	}

	int slot = NMRiHVTableSlot("Spawn", nmrih_spawn_slot.GetInt());

	if (slot < 0 || slot >= 1024 || vtable[slot] == nullptr)
	{
		return false;
	}

	void* fn = vtable[slot];

	using SpawnFn = void(NMRIH_THISCALL*)(void*);
	reinterpret_cast<SpawnFn>(fn)(entity);

	if (!IsAlive())
	{
		return false;
	}

	// Throttled spawn-position diag (SM log): tells us whether the engine spawn
	// itself drops the bot at a bad height (e.g. the z~708 roof nav area seen in
	// EYEDIAG) or whether SpreadFromCrowd is the one moving it there.
	const Vector spawnOrigin = GetAbsOrigin();

	EnsureArmed();
	SpreadFromCrowd();

	static float s_lastSpawnPosDiag = -1000.0f;

	if (gpGlobals->curtime - s_lastSpawnPosDiag >= 10.0f)
	{
		s_lastSpawnPosDiag = gpGlobals->curtime;

		const Vector spreadOrigin = GetAbsOrigin();

		smutils->LogMessage(myself,
			"[NMRiH SPAWNPOS] %s engine=[%.0f %.0f %.0f] spread=[%.0f %.0f %.0f]",
			GetDebugIdentifier(),
			spawnOrigin.x, spawnOrigin.y, spawnOrigin.z,
			spreadOrigin.x, spreadOrigin.y, spreadOrigin.z);
	}

	return true;
}

// Keep a weapon's magazine fed so firing never clicks on an empty clip. NMRiH's
// engine falls back to me_fists the moment a fake client's pistol runs dry (the
// loadout plugin documents this), which would otherwise strand an otherwise-armed
// bot. Writes are skipped when the magazine is already full or the weapon has no
// clip prop (melee).
static void TopUpWeaponClip(CBaseEntity* weapon)
{
	if (weapon == nullptr)
	{
		return;
	}

	int clip = 0;
	const bool hasClip = entprops->GetEntProp(weapon, Prop_Send, "m_iClip1", clip) ||
		entprops->GetEntProp(weapon, Prop_Data, "m_iClip1", clip);

	if (!hasClip || clip >= 30)
	{
		return;
	}

	const int wepIdx = gamehelpers->EntityToBCompatRef(weapon);

	if (wepIdx > 0)
	{
		entprops->SetEntProp(wepIdx, Prop_Send, "m_iClip1", 30);
		entprops->SetEntProp(wepIdx, Prop_Data, "m_iClip1", 30);
	}
}

// NMRiH loadout-kit classnames, mirrored from the nmrih.smx loadout plugin (v4.1.0).
// Preferred primaries are what the bot should fight with; sidearms are only the
// fallback tier handed out when the inventory holds no better firearm.
static const char* const g_szPreferredPrimaries[] = {
	"fa_mac10", "fa_mp5a3",                                             // SMGs
	"fa_870", "fa_superx3", "fa_sv10",                                  // shotguns
	"fa_sks", "fa_cz858", "fa_fnfal", "fa_m16a4", "fa_winchester1892"   // rifles / DMRs
};

static const char* const g_szSidearms[] = {
	"fa_glock17", "fa_m92fs", "fa_1911", "fa_mkiii", "fa_sw686", "fa_500a"
};

static bool IsNMRiHPreferredPrimary(const char* cls)
{
	for (const char* preferred : g_szPreferredPrimaries)
	{
		if (std::strcmp(cls, preferred) == 0)
		{
			return true;
		}
	}

	return false;
}

static bool IsNMRiHSidearm(const char* cls)
{
	for (const char* sidearm : g_szSidearms)
	{
		if (std::strcmp(cls, sidearm) == 0)
		{
			return true;
		}
	}

	return false;
}

// Scans m_hMyWeapons for a firearm the bot owns. Preferred primaries win over
// other firearms; sidearms never qualify (the glock fallback covers those).
// Handle resolution goes through GetHandlePropEntitySafe (entry index +
// ReferenceToEntity, the NMRiH-safe path), and the fa_ classname + m_hOwner
// guards make a garbage slot index harmless - it can never pick up a gun
// lying on the ground or an unrelated entity.
CBaseEntity* CNMRiHBot::FindBestInventoryWeapon()
{
	const std::size_t count = entprops->GetEntPropArraySize(GetEntity(), Prop_Send, "m_hMyWeapons");

	// Throttled SM-log diagnostics: explain every scan that comes up empty despite
	// the bot clearly holding kit weapons (array lookup failure vs. guard rejections)
	// so a field run answers "why is the bot still on the glock?" without console spam.
	static float s_lastArmScanDiag = -1000.0f;

	// NMRiH reports m_hMyWeapons as a 48-element array (ARMSCAN field diag); the
	// cap only guards against a garbage lookup result, empty slots resolve to
	// nullptr and are skipped.
	if (count == 0 || count > 64)
	{
		if (gpGlobals->curtime - s_lastArmScanDiag >= 30.0f)
		{
			s_lastArmScanDiag = gpGlobals->curtime;
			smutils->LogMessage(myself, "[NMRiH ARMSCAN] %s array size lookup returned %d, scan aborted",
				GetDebugIdentifier(), static_cast<int>(count));
		}

		return nullptr;
	}

	CBaseEntity* best = nullptr;
	bool bestPreferred = false;
	int firearmSlots = 0;
	int sidearmSlots = 0;
	int ownerRejected = 0;
	int unownedAccepted = 0;

	for (std::size_t i = 0; i < count; i++)
	{
		CBaseEntity* weapon = entprops->GetHandlePropEntitySafe(GetEntity(), "m_hMyWeapons", static_cast<int>(i));

		if (weapon == nullptr)
		{
			continue;
		}

		const char* cls = gamehelpers->GetEntityClassname(weapon);

		if (cls == nullptr || std::strncmp(cls, "fa_", 3) != 0)
		{
			continue;
		}

		firearmSlots++;

		if (IsNMRiHSidearm(cls))
		{
			sidearmSlots++;
			continue;
		}

		CBaseEntity* owner = entprops->GetHandlePropEntitySafe(weapon, "m_hOwner");

		// m_hMyWeapons only ever holds weapons this bot owns, and NMRiH's give path
		// for fake clients may leave m_hOwner unset, so an unowned firearm counts as
		// ours; only a foreign owner (a real anomaly) rejects the slot.
		if (owner != nullptr && owner != GetEntity())
		{
			ownerRejected++;
			continue;
		}

		if (owner == nullptr)
		{
			unownedAccepted++;
		}

		const bool preferred = IsNMRiHPreferredPrimary(cls);

		if (best == nullptr || (preferred && !bestPreferred))
		{
			best = weapon;
			bestPreferred = preferred;

			if (bestPreferred)
			{
				break; // the first preferred primary is good enough
			}
		}
	}

	if (best == nullptr && firearmSlots > 0 && gpGlobals->curtime - s_lastArmScanDiag >= 30.0f)
	{
		s_lastArmScanDiag = gpGlobals->curtime;
		smutils->LogMessage(myself,
			"[NMRiH ARMSCAN] %s scan: slots=%d firearms=%d sidearms=%d ownerRejected=%d unownedAccepted=%d -> no preferred primary",
			GetDebugIdentifier(), static_cast<int>(count), firearmSlots, sidearmSlots, ownerRejected, unownedAccepted);
	}

	return best;
}

bool CNMRiHBot::ActivateWeapon(CBaseEntity* weapon)
{
	if (weapon == nullptr)
	{
		return false;
	}

	// Weapon_Switch refuses weapons without ammo, so make sure the clip is not empty.
	TopUpWeaponClip(weapon);

	// Weapon_Equip only adds the weapon to the inventory; the activation is
	// CBaseCombatCharacter::Weapon_Switch (vtable slot from gamedata),
	// "switch to given weapon if has ammo". Fake clients never receive a weapon-select
	// input, so nobody would ever call it for them and they would keep swinging
	// me_fists at 350 hp runners.
	void** vt = *reinterpret_cast<void***>(GetEntity());
	static ConVar switchSlot("sm_navbot_nmrih_weaponswitch_slot", "-1", FCVAR_GAMEDLL,
		"NMRiH CBaseCombatCharacter::Weapon_Switch vtable slot override (-1 = gamedata).");
	int slot = NMRiHVTableSlot("Weapon_Switch", switchSlot.GetInt());
	using WeaponSwitchFn = bool (NMRIH_THISCALL *)(void *, CBaseEntity *, int);
	const bool switched = (vt != nullptr && slot >= 0 && slot < 1024 && vt[slot] != nullptr)
		&& reinterpret_cast<WeaponSwitchFn>(vt[slot])(GetEntity(), weapon, 0);

	// Verify through the safe active-weapon path; if the game did not activate
	// the weapon, write m_hActiveWeapon directly with the game's own EHandle so
	// the serial validates on the game's read path.
	if (!switched || GetActiveWeapon() != weapon)
	{
		if (auto *hActive = entprops->GetPointerToEntData<CBaseHandle>(GetEntity(), Prop_Send, "m_hActiveWeapon"))
		{
			// CBaseEntity is opaque in this TU; IHandleEntity declares GetRefEHandle.
			*hActive = reinterpret_cast<IHandleEntity*>(weapon)->GetRefEHandle();
		}
	}

	return GetActiveWeapon() == weapon;
}

void CNMRiHBot::EnsureArmed()
{
	if (!IsAlive())
	{
		m_armedThisLife = false;
		m_bPrimaryUpgraded = false;
		m_lastArmAttempt = -1000.0f;
		return;
	}

	// Gate on the live weapon state, not a sticky flag. NMRiH resets the active
	// weapon to me_fists whenever the magazine runs dry and again on every respawn,
	// and the loadout plugin's EquipPlayerWeapon is a no-op for activation on fake
	// clients. A stale "armed once" flag would leave the bot swinging fists for the
	// rest of its life, so always verify the active weapon is a real firearm and
	// keep its magazine fed while it is.
	CBaseEntity* active = GetActiveWeapon();
	const char* activeClass = active != nullptr ? gamehelpers->GetEntityClassname(active) : nullptr;

	if (active != nullptr && activeClass != nullptr && std::strcmp(activeClass, "me_fists") != 0)
	{
		m_armedThisLife = true;
		TopUpWeaponClip(active);

		// Self-healing upgrade: whenever the active weapon is a sidearm (the
		// fallback the bot armed with before the loadout kit landed, because the
		// kit's GiveNamedItem runs from the player_spawn event after our first arm
		// attempt) and a preferred primary sits in the inventory, switch to it.
		// This deliberately has no once-per-life gate: the old m_bPrimaryUpgraded
		// flag was only reset from the dead branch of EnsureArmed, which never ran
		// between lives (the task loop skips dead bots), so after the first upgrade
		// the flag stuck true and every subsequent respawn stayed on the glock. The
		// IsNMRiHSidearm(activeClass) check is self-limiting - once the primary is
		// active the condition goes false - and the shared 2s gate bounds the retry
		// rate for kits that never bring a primary.
		// A tool objective keeps its welder/extinguisher active on purpose, so the
		// upgrade never fires while m_toolobjective is set. Once the tool objective
		// is over the active tool counts as spent exactly like a sidearm and upgrades
		// back to the primary, so the bot never fights with a welder.
		const bool spenttool = std::strncmp(activeClass, "tool_", 5) == 0 && !m_toolobjective;

		if ((IsNMRiHSidearm(activeClass) || spenttool) &&
			gpGlobals->curtime - m_lastArmAttempt >= 2.0f)
		{
			m_lastArmAttempt = gpGlobals->curtime;

			if (CBaseEntity* primary = FindBestInventoryWeapon())
			{
				if (ActivateWeapon(primary))
				{
					m_bPrimaryUpgraded = true;
					META_CONPRINTF("[NMRiH] %s upgraded %s -> %s\n",
						GetDebugIdentifier(), activeClass, gamehelpers->GetEntityClassname(primary));
				}
			}
		}

		return;
	}

	// Unarmed: bare fists or nothing active. Rate-limit retries so a persistent
	// fists state never floods the console or stacks up duplicate weapon entities.
	if (gpGlobals->curtime - m_lastArmAttempt < 2.0f)
	{
		return;
	}

	m_lastArmAttempt = gpGlobals->curtime;

	// The loadout plugin may have already handed out the kit (pistol + primary +
	// melee + throwables) before this first arm attempt; prefer the bot's own
	// primary over stacking yet another glock. The GiveNamedItem fallback below
	// covers pistol-only kits and empty inventories.
	if (CBaseEntity* inventoryWeapon = FindBestInventoryWeapon())
	{
		if (ActivateWeapon(inventoryWeapon))
		{
			m_armedThisLife = true;
			META_CONPRINTF("[NMRiH] %s armed with inventory %s\n",
				GetDebugIdentifier(), gamehelpers->GetEntityClassname(inventoryWeapon));
			return;
		}
	}

	// CBasePlayer::GiveNamedItem vtable slot from gamedata (424 Windows / 425 Linux).
	static ConVar giveSlot("sm_navbot_nmrih_givenameditem_slot", "-1", FCVAR_GAMEDLL,
		"NMRiH CBasePlayer::GiveNamedItem vtable slot override (-1 = gamedata).");
	int slot = NMRiHVTableSlot("GiveNamedItem", giveSlot.GetInt());
	using GiveNamedItemFn = CBaseEntity * (NMRIH_THISCALL *)(void *, const char *, int);
	void **vt = *reinterpret_cast<void ***>(GetEntity());
	if (slot < 0 || slot >= 1024 || vt == nullptr || vt[slot] == nullptr)
	{
		return;
	}
	auto giveNamedItem = reinterpret_cast<GiveNamedItemFn>(vt[slot]);

	CBaseEntity *weapon = giveNamedItem(GetEntity(), "fa_glock17", 0);
	if (weapon == nullptr)
	{
		return;
	}

	ActivateWeapon(weapon);
	m_armedThisLife = true;

	const char* nowClass = "none";

	if (CBaseEntity* nowActive = GetActiveWeapon())
	{
		if (const char* cls = gamehelpers->GetEntityClassname(nowActive))
		{
			nowClass = cls;
		}
	}

	// Only log a real arming transition (fists -> firearm); the ATK diagnostic
	// already reports the steady-state weapon, so this stays low-volume.
	if (std::strcmp(nowClass, "me_fists") != 0)
	{
		META_CONPRINTF("[NMRiH] Gave fa_glock17 to %s (active=%s)\n",
			GetDebugIdentifier(), nowClass);
	}
}

// Eight fake clients all spawn on the same info_player start and then block each other forever:
// player-player collision keeps them wedged on flat ground with nothing in front of them.
// Move the bot to a nearby, empty nav area right after spawning so each one gets its own lane.
void CNMRiHBot::SpreadFromCrowd()
{
	if (TheNavMesh == nullptr)
	{
		return;
	}

	const Vector origin = GetAbsOrigin();

	static const Vector dirs[] = {
		Vector(1.0f, 0.0f, 0.0f), Vector(-1.0f, 0.0f, 0.0f), Vector(0.0f, 1.0f, 0.0f), Vector(0.0f, -1.0f, 0.0f),
		Vector(0.7f, 0.7f, 0.0f), Vector(-0.7f, 0.7f, 0.0f), Vector(0.7f, -0.7f, 0.0f), Vector(-0.7f, -0.7f, 0.0f)
	};

	CUtlVector<CNavArea*> candidates;

	for (float radius = 64.0f; radius <= 320.0f; radius += 64.0f)
	{
		for (const Vector& dir : dirs)
		{
			CNavArea* area = TheNavMesh->GetNearestNavArea(origin + dir * radius, 192.0f);

			if (area == nullptr || MIN(area->GetSizeX(), area->GetSizeY()) < 32.0f)
			{
				continue;
			}

			if (candidates.Find(area) != candidates.InvalidIndex())
			{
				continue;
			}

			candidates.AddToTail(area);
		}
	}

	const int count = candidates.Count();

	if (count == 0)
	{
		return;
	}

	// Start at a slot derived from the client index so bots spawning on the same tick still walk away
	// in different directions instead of all picking the first free area.
	const int start = GetIndex() % count;

	for (int k = 0; k < count; k++)
	{
		CNavArea* area = candidates[(start + k) % count];
		const Vector dest = area->GetCenter();
		bool occupied = false;

		for (const auto& ptr : extmanager->GetAllBots())
		{
			const CBaseBot* other = ptr.get();

			if (other == this || other->GetEntity() == nullptr)
			{
				continue;
			}

			if ((other->GetAbsOrigin() - dest).IsLengthLessThan(56.0f))
			{
				occupied = true;
				break;
			}
		}

		if (occupied)
		{
			continue;
		}

		Vector target = dest;
		target.z += 2.0f;
		Teleport(target);

			if (IsDebugging(BOTDEBUG_MISC))
			{
				DebugPrintToConsole(BOTDEBUG_MISC, 120, 220, 255, "%s spawn crowd spread to <%.0f, %.0f, %.0f> (area #%u) \n",
					GetDebugIdentifier(), target.x, target.y, target.z, area->GetID());
			}

			return;
		}
}

// The lowest indexed living NMRiH bot is the one that walks the exact objective point, the rest
// hold ring positions around it so eight fake clients stop fighting for the same square meter.
bool CNMRiHBot::IsObjectiveLeader() const
{
	if (!IsAlive())
	{
		return false;
	}

	const int myindex = GetIndex();

	for (const auto& ptr : extmanager->GetAllBots())
	{
		const CBaseBot* other = ptr.get();

		if (other == this || other->GetEntity() == nullptr || !other->IsAlive())
		{
			continue;
		}

		if (other->GetIndex() < myindex)
		{
			return false;
		}
	}

	return true;
}

bool CNMRiHBot::ForcePlayerUse(CBaseEntity* target)
{
	if (target == nullptr)
	{
		return false;
	}

	CBaseEntity* me = GetEntity();

	if (me == nullptr)
	{
		return false;
	}

	IPlayerController* control = GetControlInterface();
	const Vector center = UtilHelpers::getWorldSpaceCenter(target);

	if (control != nullptr)
	{
		// Look at it first: inputs that trace from the eyes then see the right target.
		control->AimAt(center, IPlayerController::LOOK_CRITICAL, 0.5f, "Using an entity through the engine!");
	}

	// Runs the entity's own use input with this bot as activator, exactly what
	// CBasePlayer::PlayerUse does for a real client, without a usercmd round trip.
	if (UtilHelpers::io::FirePlayerUse(target, me, me))
	{
		if (control != nullptr)
		{
			// Keep +use held for hold-to-use objectives (valves, radios, fuel pumps).
			control->PressUseButton(0.5f);
		}

		return true;
	}

	return false;
}

// CNMRiH_Trigger_ProgressWeapon::StartUsing, vtable slot from gamedata
// ('StartUsing' / 'Use': 104 Windows, 105 Linux; ret 0x10).
// Signature: (activatorPlayer, otherEntity, useType, value).
// The outer wrapper reads other->+0x5c (its classname string) and rejects the
// call unless the game's IsValidWeapon() accepts it, so "other" must be the
// held tool entity, not the player. The inner core then checks the player,
// sets CNMRiH_Player::m_bUsingProgressTrigger (+0x1492), stamps the trigger's
// user (+0x4a8) / other (+0x4ac), computes end time (+0x4bc) and starts the
// game's own progress timer, exactly as a real player's hold does.
// Guarded on m_bUsingProgressTrigger so repeated thinks never restart it.
bool CNMRiHBot::ForcePlayerWeld(CBaseEntity* trig, CBaseEntity* weapon)
{
	if (trig == nullptr || GetEntity() == nullptr)
	{
		return false;
	}

	const char* cls = gamehelpers->GetEntityClassname(trig);

	if (cls == nullptr || std::strcmp(cls, "trigger_progress_weapon") != 0)
	{
		return false;
	}

	CBaseEntity* me = GetEntity();

	if (*reinterpret_cast<const unsigned char*>(
		reinterpret_cast<const char*>(me) + 0x1492) != 0)
	{
		return true; // already using a progress trigger, let the game's timer finish
	}

	void** vt = *reinterpret_cast<void***>(trig);
	static ConVar startUsingSlot("sm_navbot_nmrih_startusing_slot", "-1", FCVAR_GAMEDLL,
		"NMRiH CNMRiH_Trigger_ProgressWeapon::StartUsing vtable slot override (-1 = gamedata).");
	int slot = NMRiHVTableSlot("StartUsing", startUsingSlot.GetInt(), "Use");

	using StartUsingFn = int(NMRIH_THISCALL*)(void*, void*, void*, int, float);
	if (vt == nullptr || slot < 0 || slot >= 1024 || vt[slot] == nullptr)
	{
		return false;
	}
	const StartUsingFn startusing = reinterpret_cast<StartUsingFn>(vt[slot]);

	// The game wants a non-null "other"; the weapon entity when known, else the
	// player itself (rejected by IsValidWeapon, so callers should pass a tool).
	void* other = (weapon != nullptr) ? static_cast<void*>(weapon) : static_cast<void*>(me);

	startusing(trig, me, other, 0, 0.0f);
	return true;
}

// Tool-gated objective weapons: the progress-weapon brushes (nmo_suzhou welder and
// extinguisher barricades) only fill their bar while the matching hand tool is the
// active weapon. The tools live in m_hMyWeapons like any other weapon, so this is a
// classname scan plus an activation; the ground pickup itself stays in the task.
bool CNMRiHBot::ActivateToolIfHeld(const char* toolclass)
{
	if (toolclass == nullptr || toolclass[0] == '\0' || GetEntity() == nullptr)
	{
		return false;
	}

	CBaseEntity* active = GetActiveWeapon();

	if (active != nullptr)
	{
		const char* cls = gamehelpers->GetEntityClassname(active);

		if (cls != nullptr && std::strcmp(cls, toolclass) == 0)
		{
			return true;
		}
	}

	const std::size_t count = entprops->GetEntPropArraySize(GetEntity(), Prop_Send, "m_hMyWeapons");

	if (count > 0 && count <= 64)
	{
		for (std::size_t i = 0; i < count; i++)
		{
			CBaseEntity* weapon = entprops->GetHandlePropEntitySafe(GetEntity(), "m_hMyWeapons", static_cast<int>(i));

			if (weapon == nullptr)
			{
				continue;
			}

			const char* cls = gamehelpers->GetEntityClassname(weapon);

			if (cls == nullptr || std::strcmp(cls, toolclass) != 0)
			{
				continue;
			}

			return ActivateWeapon(weapon) || GetActiveWeapon() == weapon;
		}
	}

	// NMRiH hand tools (welder, extinguisher) do not always land in m_hMyWeapons on
	// pickup; the game keeps tracking them as world entities owned by the player via
	// m_hOwnerEntity instead. Scan the world for a tool of this class owned by this
	// bot and force it active, so the progress trigger sees the held tool even when
	// the inventory array never listed it. Without this the objective task chased one
	// ground welder after another (each pickup silently owned, none ever "activated")
	// and never reached the weld logic.
	{
		const int selfidx = gamehelpers->EntityToBCompatRef(GetEntity());
		CBaseEntity* mine = nullptr;

		auto func = [&](int index, edict_t* edict, CBaseEntity* entity) -> bool
		{
			if (entity == nullptr)
			{
				return true;
			}

			const char* cls = gamehelpers->GetEntityClassname(entity);

			if (cls == nullptr || std::strcmp(cls, toolclass) != 0)
			{
				return true;
			}

			const int entindex = gamehelpers->EntityToBCompatRef(entity);

			if (entindex > 0)
			{
				const std::optional<int> owner = UtilHelpers::GetOwnerEntity(entindex);

				if (owner.has_value() && owner.value() == selfidx)
				{
					mine = entity;
					return false;
				}
			}

			return true;
		};

		UtilHelpers::ForEveryEdict(func);

		if (mine != nullptr)
		{
			return ActivateWeapon(mine) || GetActiveWeapon() == mine;
		}
	}

	return false;
}

void CNMRiHBot::EnsureToolGranted(const char* toolclass)
{
	if (toolclass == nullptr || toolclass[0] == '\0' || GetEntity() == nullptr || !IsAlive())
	{
		return;
	}

	// Already held / active: nothing to grant, and keep the retry timer fresh so a
	// tool that activates later does not immediately trigger another grant.
	if (ActivateToolIfHeld(toolclass))
	{
		m_lastToolGrantAttempt = gpGlobals->curtime;
		return;
	}

	// Bound the retry rate: a tool objective that never activates must not spam
	// GiveNamedItem (and stack duplicate tool entities) every think.
	if (gpGlobals->curtime - m_lastToolGrantAttempt < 5.0f)
	{
		return;
	}

	m_lastToolGrantAttempt = gpGlobals->curtime;

	// Diagnostic snapshot so a grant that still fails to weld is debuggable from the log.
	CBaseEntity* activeBefore = GetActiveWeapon();
	const char* beforeClass = activeBefore != nullptr ? gamehelpers->GetEntityClassname(activeBefore) : "none";
	const std::size_t wcount = entprops->GetEntPropArraySize(GetEntity(), Prop_Send, "m_hMyWeapons");

	// CBasePlayer::GiveNamedItem vtable slot from gamedata (424 Windows / 425 Linux).
	// Distinct ConVar name from EnsureArmed's to avoid a duplicate registration.
	static ConVar toolGrantSlot("sm_navbot_nmrih_toolgrantslot", "-1", FCVAR_GAMEDLL | FCVAR_CHEAT,
		"NMRiH CBasePlayer::GiveNamedItem vtable slot override (tool grant path, -1 = gamedata).");
	int slot = NMRiHVTableSlot("GiveNamedItem", toolGrantSlot.GetInt());
	using GiveNamedItemFn = CBaseEntity * (NMRIH_THISCALL *)(void *, const char *, int);
	void **vt = *reinterpret_cast<void ***>(GetEntity());
	if (slot < 0 || slot >= 1024 || vt == nullptr || vt[slot] == nullptr)
	{
		META_CONPRINTF("[NMRiH] %s tool grant: GiveNamedItem gamedata slot unavailable\n", GetDebugIdentifier());
		return;
	}
	auto giveNamedItem = reinterpret_cast<GiveNamedItemFn>(vt[slot]);

	CBaseEntity *tool = giveNamedItem(GetEntity(), toolclass, 0);

	if (tool == nullptr)
	{
		META_CONPRINTF("[NMRiH] %s tool grant '%s' returned null (active=%s weapons=%d)\n",
			GetDebugIdentifier(), toolclass, beforeClass ? beforeClass : "none", (int)wcount);
		return;
	}

	const bool activated = ActivateWeapon(tool);
	CBaseEntity *activeAfter = GetActiveWeapon();
	const char* afterClass = activeAfter != nullptr ? gamehelpers->GetEntityClassname(activeAfter) : "none";

	META_CONPRINTF("[NMRiH] %s granted tool '%s' (activate=%d active %s -> %s weapons=%d)\n",
		GetDebugIdentifier(), toolclass, activated ? 1 : 0,
		beforeClass ? beforeClass : "none", afterClass ? afterClass : "none", (int)wcount);
}

// Classnames the player is expected to interact with by pressing +use. Used only as a
// fallback when the objective table has no resolvable target entity.
static bool IsInteractiveClassname(const char* cls)
{
	static const char* tokens[] = {
		"door", "button", "valve", "wheel", "switch", "lever", "radio", "pump",
		"generator", "computer", "terminal", "crank", "gate", "item_", "prop_",
		"weapon", "fa_", "me_", "tool_", "nmrih_"
	};

	for (const char* token : tokens)
	{
		if (std::strstr(cls, token) != nullptr)
		{
			return true;
		}
	}

	return false;
}

CBaseEntity* CNMRiHBot::FindNearestUseEntity(float maxrange) const
{
	const Vector origin = GetAbsOrigin();
	CBaseEntity* best = nullptr;
	float bestrangesqr = maxrange * maxrange;

	auto func = [&](int index, edict_t* edict, CBaseEntity* entity) -> bool {
		if (entity == nullptr || entity == GetEntity())
		{
			return true;
		}

		const char* cls = gamehelpers->GetEntityClassname(entity);

		if (cls == nullptr || !IsInteractiveClassname(cls))
		{
			return true;
		}

		// Never aim the fallback at a view model, a carried weapon or a client owned prop.
		if (std::strstr(cls, "viewmodel") != nullptr || std::strstr(cls, "player") != nullptr)
		{
			return true;
		}

		// Other players and bots are never "used".
		if (extmanager->GetPlayerOfEntity(entity) != nullptr)
		{
			return true;
		}

		// View models and weapons carried by someone else are owned entities, not world
		// props the player interacts with.
		const int entindex = gamehelpers->EntityToBCompatRef(entity);

		if (entindex > 0 && UtilHelpers::GetOwnerEntity(entindex).has_value())
		{
			return true;
		}

		const float rangesqr = (UtilHelpers::getWorldSpaceCenter(entity) - origin).LengthSqr();

		if (rangesqr < bestrangesqr)
		{
			bestrangesqr = rangesqr;
			best = entity;
		}

		return true;
	};

	UtilHelpers::ForEveryEdict(func);

	return best;
}

// A zombie holds the survivor in place: the engine never sends the alternating stick
// input a real player would produce, so the bot does it on its own. Triggered only when
// a hostile is on top of the bot and the bot is effectively not moving.
bool CNMRiHBot::BreakOutOfZombieGrab(const float grabrange)
{
	ISensor* sensor = GetSensorInterface();

	if (sensor == nullptr)
	{
		return false;
	}

	const CKnownEntity* threat = sensor->GetPrimaryKnownThreat(ISensor::ANY_THREATS);

	if (threat == nullptr)
	{
		return false;
	}

	CBaseEntity* entity = threat->GetEntity();

	if (entity == nullptr || GetRangeTo(entity) > grabrange)
	{
		return false;
	}

	if (GetAbsVelocity().AsVector2D().Length() > 60.0f)
	{
		return false;
	}

	IPlayerController* control = GetControlInterface();

	if (control == nullptr)
	{
		return false;
	}

	control->PressAttackButton(0.15f);
	control->PressUseButton(0.15f);
	control->PressJumpButton(0.15f);
	control->PressMoveLeftButton(0.15f);

	return true;
}

CON_COMMAND(sm_navbot_nmrih_force_spawn, "Forces CNMRiH_Player::Spawn on one bodiless bot. Usage: <bot index>")
{
	DECLARE_COMMAND_ARGS;

	int wanted = -1;

	if (args.ArgC() >= 2)
	{
		wanted = std::atoi(args[1]);
	}

	int processed = 0;

	auto func = [&](CBaseBot* bot) {
		if (processed > 0)
		{
			return;
		}

		if (wanted > 0 && bot->GetIndex() != wanted)
		{
			return;
		}

		CNMRiHBot* nmbot = dynamic_cast<CNMRiHBot*>(bot);

		if (nmbot == nullptr)
		{
			return;
		}

		if (nmbot->IsAlive())
		{
			Msg("[NMRiH] bot#%i already has a body, skipping. \n", nmbot->GetIndex());
			return;
		}

		const bool spawned = nmbot->ForceSpawnNow();

		processed++;
		Msg("[NMRiH] Spawn returned for bot#%i, alive=%i. \n", nmbot->GetIndex(), spawned ? 1 : 0);
	};

	extmanager->ForEachBot(func);

	if (processed == 0)
	{
		Msg("[NMRiH] force_spawn: no bot was processed (none matched or all already spawned). \n");
	}
}

CON_COMMAND(sm_navbot_nmrih_spawn_all, "Forces CNMRiH_Player::Spawn on every bot that has no body.")
{
	int spawned = 0;
	int failed = 0;

	auto func = [&spawned, &failed](CBaseBot* bot) {
		CNMRiHBot* nmbot = dynamic_cast<CNMRiHBot*>(bot);

		if (nmbot == nullptr || nmbot->IsAlive())
		{
			return;
		}

		if (nmbot->ForceSpawnNow())
		{
			spawned++;
			nmbot->GetMovementInterface()->ClearStuckStatus("FORCED SPAWN");
		}
		else
		{
			failed++;
		}
	};

	extmanager->ForEachBot(func);

	Msg("[NMRiH] spawn_all: spawned %i, failed %i. \n", spawned, failed);
}

CON_COMMAND(sm_navbot_nmrih_use_all, "Fires the use input on the nearest interactable entity for every bot.")
{
	int used = 0;

	auto func = [&used](CBaseBot* bot) {
		CNMRiHBot* nmbot = dynamic_cast<CNMRiHBot*>(bot);

		if (nmbot == nullptr || !nmbot->IsAlive())
		{
			return;
		}

		CBaseEntity* target = nmbot->FindNearestUseEntity(150.0f);

		if (target == nullptr)
		{
			return;
		}

		const bool ok = nmbot->ForcePlayerUse(target);

		Msg("[NMRiH] bot#%i use \"%s\" -> %s \n", nmbot->GetIndex(), gamehelpers->GetEntityClassname(target), ok ? "fired" : "no use input");
		used++;
	};

	extmanager->ForEachBot(func);

	Msg("[NMRiH] use_all: processed %i bot(s). \n", used);
}
// --- Objective entity driver ---------------------------------------------------
// NMRiH objectives are wired in the map (and listed in <map>.nmo) as named entities:
// triggers, buttons, breakable props, relays. A fake client never generates the +use
// stream or the touch events those entities listen to, so the bot drives them directly
// through the entity input system. This is the NMRiH counterpart of what the L4D2 bot
// does with its own objective interactions.
CON_COMMAND(sm_navbot_nmrih_fire, "Fires Use/Trigger/Touch on every entity with the given targetname. Usage: sm_navbot_nmrih_fire <targetname> [use|trigger|touch|all] [botindex]")
{
	DECLARE_COMMAND_ARGS;

	if (args.ArgC() < 2)
	{
		Msg("[NMRiH] usage: sm_navbot_nmrih_fire <targetname> [use|trigger|touch|all] [botindex] \n");
		return;
	}

	const char* targetname = args.Arg(1);
	const char* mode = args.ArgC() >= 3 ? args.Arg(2) : "all";
	const int botindex = args.ArgC() >= 4 ? atoi(args.Arg(3)) : 0;

	CBaseEntity* activator = nullptr;

	if (botindex > 0 && botindex <= gpGlobals->maxClients)
	{
		activator = gamehelpers->ReferenceToEntity(botindex);
	}

	const bool douse = (std::strcmp(mode, "use") == 0 || std::strcmp(mode, "all") == 0);
	const bool dotrigger = (std::strcmp(mode, "trigger") == 0 || std::strcmp(mode, "all") == 0);
	// Anything that is not a keyword is passed straight through as an entity input name, so the
	// objective boundary inputs of the NMRiH game code can be probed one by one.
	const bool rawinput = (!douse && !dotrigger);

	int entity = INVALID_EHANDLE_INDEX;
	int found = 0;

	while ((entity = UtilHelpers::FindEntityByTargetname(entity, targetname)) != INVALID_EHANDLE_INDEX)
	{
		CBaseEntity* pEntity = gamehelpers->ReferenceToEntity(entity);

		if (pEntity == nullptr)
		{
			continue;
		}

		found++;
		const char* classname = gamehelpers->GetEntityClassname(pEntity);
		variant_t value;

		if (douse)
		{
			sdkcalls->CBaseEntity_AcceptInput(pEntity, "Use", activator, activator, value, 0);
		}

		if (dotrigger)
		{
			sdkcalls->CBaseEntity_AcceptInput(pEntity, "Trigger", activator, activator, value, 0);
		}

		if (rawinput)
		{
			sdkcalls->CBaseEntity_AcceptInput(pEntity, mode, activator, activator, value, 0);
		}

		Msg("[NMRiH] fire %s mode=%s on #%i <%s> \n", targetname, mode, entity, classname != nullptr ? classname : "?");
	}

	Msg("[NMRiH] fire %s mode=%s matched=%i activator=%i \n", targetname, mode, found, botindex);
}

// --- Pickup gate probe ---------------------------------------------------------
// Read only diagnostic. Reports which internal gate of the game's own pickup path
// rejects an object: it calls the gate routines (pure queries, no side effects)
// and dumps the raw fields those routines read. It never changes gameplay state.
namespace
{
	inline unsigned char NB_Rd8(const void* p, size_t off)
	{
		return *(static_cast<const unsigned char*>(p) + off);
	}

	inline unsigned short NB_Rd16(const void* p, size_t off)
	{
		return *reinterpret_cast<const unsigned short*>(static_cast<const unsigned char*>(p) + off);
	}

	inline unsigned int NB_Rd32(const void* p, size_t off)
	{
		return *reinterpret_cast<const unsigned int*>(static_cast<const unsigned char*>(p) + off);
	}
}

#if defined(_WIN32) && !defined(_WIN64)
CON_COMMAND(sm_navbot_dbg_pickup, "Read-only probe of the internal pickup gates. Usage: sm_navbot_dbg_pickup <targetname> [actor entity index]")
{
	DECLARE_COMMAND_ARGS;

	if (args.ArgC() < 2)
	{
		Msg("[NMRiH] usage: sm_navbot_dbg_pickup <targetname> [actor entity index]\n");
		return;
	}

	const char* targetname = args.Arg(1);

	HMODULE hGame = GetModuleHandleA("server.dll");

	if (hGame == nullptr)
	{
		Msg("[NMRiH] server.dll is not loaded\n");
		return;
	}

	unsigned char* gbase = reinterpret_cast<unsigned char*>(hGame);

	// Gate entry points as RVAs (server.dll ImageBase is 0x10000000):
	//   GATE_A (already holding)   0x101e3660
	//   GATE_B (claimed by player) 0x101e36d0
	//   CanPickupObject            0x102006a0
	typedef CBaseEntity* (NMRIH_THISCALL* GateA_t)(CBaseEntity*);
	typedef unsigned char (NMRIH_THISCALL* GateB_t)(CBaseEntity*);
	typedef int (__cdecl* CanPickup_t)(CBaseEntity*, float, float);

	const GateA_t gateA = reinterpret_cast<GateA_t>(gbase + 0x1e3660);
	const GateB_t gateB = reinterpret_cast<GateB_t>(gbase + 0x1e36d0);
	const CanPickup_t canPickup = reinterpret_cast<CanPickup_t>(gbase + 0x2006a0);

	// Live cvar values, read the way PickupObject reads them (parent +0x2c float).
	const unsigned int massParent = *reinterpret_cast<unsigned int*>(gbase + (0x106ff1f4 - 0x10000000));
	const unsigned int sizeParent = *reinterpret_cast<unsigned int*>(gbase + (0x106ff254 - 0x10000000));
	const float massLimit = massParent != 0 ? *reinterpret_cast<float*>(massParent + 0x2c) : -1.0f;
	const float sizeLimit = sizeParent != 0 ? *reinterpret_cast<float*>(sizeParent + 0x2c) : -1.0f;

	Msg("[NMRiH] limits: sv_pickup_masslimit=%.1f sv_pickup_sizelimit=%.1f\n", massLimit, sizeLimit);

	int entity = INVALID_EHANDLE_INDEX;
	int matched = 0;

	while ((entity = UtilHelpers::FindEntityByTargetname(entity, targetname)) != INVALID_EHANDLE_INDEX)
	{
		CBaseEntity* obj = gamehelpers->ReferenceToEntity(entity);

		if (obj == nullptr)
		{
			continue;
		}

		matched++;

		CBaseEntity* actor = nullptr;

		if (args.ArgC() >= 3)
		{
			actor = gamehelpers->ReferenceToEntity(atoi(args.Arg(2)));
		}

		if (actor == nullptr)
		{
			for (const auto& ptr : extmanager->GetAllBots())
			{
				CBaseBot* bot = ptr.get();

				if (bot != nullptr && bot->GetEntity() != nullptr && bot->IsAlive())
				{
					actor = bot->GetEntity();
					break;
				}
			}
		}

		if (actor == nullptr)
		{
			Msg("[NMRiH] no actor available for #%i\n", entity);
			continue;
		}

		const char* objclass = gamehelpers->GetEntityClassname(obj);

		Msg("[NMRiH] probe <%s> #%i <%s>  actor #%i\n",
			targetname, entity, objclass != nullptr ? objclass : "?",
			gamehelpers->EntityToBCompatRef(actor) & 0xFFFF);

		Msg("  obj movetype(+0x13e)=%u   dword[+0x100]=0x%08x  dword[+0x104]=0x%08x\n",
			NB_Rd8(obj, 0x13e), NB_Rd32(obj, 0x100), NB_Rd32(obj, 0x104));
		Msg("  obj dword[+0x338]=0x%08x (bit0=%u bit1=%u)  word[+0x382]=0x%04x (bit0=%u bit15=%u)\n",
			NB_Rd32(obj, 0x338), NB_Rd32(obj, 0x338) & 1u, (NB_Rd32(obj, 0x338) >> 1) & 1u,
			NB_Rd16(obj, 0x382), NB_Rd16(obj, 0x382) & 1u, (NB_Rd16(obj, 0x382) >> 15) & 1u);
		Msg("  obj ptr[+0x1e4]=0x%p  dword[+0x280]=0x%08x  dword[+0x284]=0x%08x\n",
			*reinterpret_cast<void**>(reinterpret_cast<unsigned char*>(obj) + 0x1e4),
			NB_Rd32(obj, 0x280), NB_Rd32(obj, 0x284));
		Msg("  actor word[+0x382]=0x%04x (bit0=%u bit15=%u)  ehandle[+0x200]=0x%08x\n",
			NB_Rd16(actor, 0x382), NB_Rd16(actor, 0x382) & 1u, (NB_Rd16(actor, 0x382) >> 15) & 1u,
			NB_Rd32(actor, 0x200));

		// --- GATE_A: aborts when the actor already holds this very object ---
		CBaseEntity* held = gateA(actor);
		Msg("  GATE_A(actor) -> 0x%p %s\n", held,
			held == obj ? "= object  => ALREADY HOLDING, PickupObject aborts" : "differs => ok");

		// --- CanPickupObject: movetype, mass, size ---
		const int cpLimits = canPickup(obj, massLimit, sizeLimit);
		const int cpZero = canPickup(obj, 0.0f, 0.0f);
		const int cpHuge = canPickup(obj, 1.0e9f, 1.0e9f);
		Msg("  CanPickupObject(limits)=%d  (0,0)=%d  (1e9,1e9)=%d\n", cpLimits, cpZero, cpHuge);
		Msg("    -> %s\n",
			cpHuge == 0 ? "REJECTED even with no limits: movetype/physics-object gate"
			: (cpZero == 0 ? "REJECTED with zero limits (unexpected)"
			: (cpLimits == 0 ? "REJECTED only by mass/size limits"
			: "passes")));

		// --- GATE_B: non zero means the object is claimed, pickup is denied ---
		const unsigned char gb = gateB(obj);
		Msg("  GATE_B(obj)=%u  -> %s\n", gb,
			gb != 0 ? "DENIED (object claimed by a player)" : "allow");

		// --- REAL_PICKUP pre-checks, replicated without running it ---
		void* damageInfo = *reinterpret_cast<void**>(reinterpret_cast<unsigned char*>(obj) + 0x1e4);
		if (damageInfo != nullptr)
		{
			int slot = UtilHelpers::gamedata::GetVTableSlot("PickupCheck");
			void** vt = *reinterpret_cast<void***>(damageInfo);
			if (slot >= 0 && slot < 1024 && vt != nullptr && vt[slot] != nullptr)
			{
				typedef unsigned char (NMRIH_THISCALL* Fn_t)(void*);
				const unsigned char v = reinterpret_cast<Fn_t>(vt[slot])(damageInfo);
				Msg("  REAL_PICKUP [+0x1e4] vfunc4c=0x%02x -> %s\n", v,
					(v & 4u) != 0 ? "REJECT (bit2 set)" : "ok");
			}
			else
			{
				Msg("  REAL_PICKUP [+0x1e4] gamedata slot unavailable -> skipped\n");
			}
		}
		else
		{
			Msg("  REAL_PICKUP [+0x1e4]=null -> ok (skips that check)\n");
		}

		const bool prefix = objclass != nullptr && std::strncmp(objclass, "prop_physics", 12) == 0;
		const bool bit9 = (NB_Rd32(obj, 0x100) >> 9) & 1u;
		const bool bit11 = (NB_Rd32(obj, 0x104) >> 11) & 1u;
		Msg("  REAL_PICKUP classname prefix prop_physics=%d [+0x100]bit9=%d [+0x104]bit11=%d -> %s\n",
			prefix ? 1 : 0, bit9 ? 1 : 0, bit11 ? 1 : 0,
			(prefix && bit9) ? "REJECT (bit9 set on a prop_physics)" : "ok");
	}

	Msg("[NMRiH] probe matched %i entity(ies).\n", matched);
}
#else
CON_COMMAND(sm_navbot_dbg_pickup, "Read-only probe of the internal pickup gates (Windows x86 only)")
{
	Msg("[NMRiH] sm_navbot_dbg_pickup is only available on Windows x86.\n");
}
#endif

// --- Sensor diagnostics ---------------------------------------------------------
// Read only probe used to find out why a bot does or does not treat a zombie as a
// threat. It never changes gameplay state, it only reports what the sensor sees.
#include <bot/interfaces/sensor.h>

namespace
{
	void NMRiH_ProbeZombies(ISensor* sensor, CNMRiHBot* bot)
	{
		static const char* zombieclasses[] =
		{
			"npc_nmrih_shamblerzombie",
			"npc_nmrih_runnerzombie",
			"npc_nmrih_kidzombie",
			"npc_nmrih_turnedzombie",
			"npc_nmrih_basezombie"
		};

		const Vector eye = bot->GetEyeOrigin();
		int printed = 0;

		for (int i = 0; i < 5; i++)
		{
			int entref = INVALID_EHANDLE_INDEX;

			// UtilHelpers wraps the per-engine entity search: some SDK branches
			// expose IServerTools::FindEntityByClassname and others iterate the
			// global entity list instead.
			while ((entref = UtilHelpers::FindEntityByClassname(entref, zombieclasses[i])) != INVALID_EHANDLE_INDEX)
			{
				if (printed >= 3)
				{
					return;
				}

				CBaseEntity* ent = UtilHelpers::GetEntity(entref);

				if (ent == nullptr)
				{
					continue;
				}

				Vector center = UtilHelpers::getWorldSpaceCenter(ent);
				float dist = (center - eye).Length();

				if (dist > 2000.0f)
				{
					continue;
				}

				META_CONPRINTF("[SENSOR]   %s dist=%.0f lifestate_alive=%d pvs=%d dead=%d ignored=%d see=%d known=%d \n",
					zombieclasses[i], dist,
					modhelpers->IsAlive(ent) ? 1 : 0,
					ISensor::IsInPVS(center) ? 1 : 0,
					modhelpers->IsDead(ent) ? 1 : 0,
					sensor->IsIgnored(ent) ? 1 : 0,
					sensor->IsAbleToSee(ent) ? 1 : 0,
					sensor->IsKnown(ent) ? 1 : 0);

				printed++;
			}
		}

		if (printed == 0)
		{
			META_CONPRINTF("[SENSOR]   no zombie within 2000 units \n");
		}
	}
}

CON_COMMAND(sm_navbot_nmrih_sensor_debug, "Print NMRiH bot sensor state against nearby zombies.")
{
	auto func = [](CBaseBot* basebot) -> void {
		CNMRiHBot* bot = static_cast<CNMRiHBot*>(basebot);
		ISensor* sensor = bot->GetSensorInterface();
		const CKnownEntity* primary = sensor->GetPrimaryKnownThreat(false);

		META_CONPRINTF("[SENSOR] %s alive=%d hp=%d known=%d anythreat=%d \n",
			bot->GetDebugIdentifier(), bot->IsAlive() ? 1 : 0, bot->GetHealth(),
			sensor->GetKnownCount(), primary != nullptr ? 1 : 0);

		if (bot->IsAlive())
		{
			NMRiH_ProbeZombies(sensor, bot);
		}
	};

	extmanager->ForEachBot(func);
	META_CONPRINTF("[SENSOR] dump done \n");
}

CON_COMMAND(sm_navbot_dbg_weld, "Call the game's own StartUsing on a trigger_progress_weapon with a bot. Usage: sm_navbot_dbg_weld <targetname> [botindex]")
{
	DECLARE_COMMAND_ARGS;

	if (args.ArgC() < 2)
	{
		Msg("[NMRiH] usage: sm_navbot_dbg_weld <targetname> [botindex]\n");
		return;
	}

	const int botindex = args.ArgC() >= 3 ? atoi(args.Arg(2)) : 1;
	CNMRiHBot* bot = nullptr;

	auto findbot = [&](CBaseBot* basebot) -> void {
		if (basebot != nullptr && basebot->GetIndex() == botindex)
			bot = static_cast<CNMRiHBot*>(basebot);
	};

	extmanager->ForEachBot(findbot);

	if (bot == nullptr || !bot->IsAlive())
	{
		Msg("[NMRiH] weld: bot #%d not found or dead\n", botindex);
		return;
	}

	// Locate the trigger by targetname, then call the game's own StartUsing.
	int entity = -1;
	int matched = 0;

	// The game checks other->+0x5c (its classname) against m_szValidWeapons, so
	// "other" must be the bot's active tool, not the bot itself.
	CBaseEntity* weapon = bot->GetActiveWeapon();

	{
		const char* wcls = weapon != nullptr ? gamehelpers->GetEntityClassname(weapon) : nullptr;
		Msg("[NMRiH] weld: activator=%d weapon=%s\n", botindex, wcls != nullptr ? wcls : "none");
	}

	while ((entity = UtilHelpers::FindEntityByTargetname(entity, args.Arg(1))) != -1)
	{
		CBaseEntity* pEntity = gamehelpers->ReferenceToEntity(entity);

		if (pEntity == nullptr)
		{
			continue;
		}

		const char* cls = gamehelpers->GetEntityClassname(pEntity);

		if (cls == nullptr || std::strcmp(cls, "trigger_progress_weapon") != 0)
		{
			continue;
		}

		matched++;
		const bool ok = bot->ForcePlayerWeld(pEntity, weapon);
		Msg("[NMRiH] weld %s on #%i <%s> activator=%d -> %s\n",
			args.Arg(1), entity, cls, botindex, ok ? "ok" : "rejected");
	}

	Msg("[NMRiH] weld matched=%i\n", matched);
}
