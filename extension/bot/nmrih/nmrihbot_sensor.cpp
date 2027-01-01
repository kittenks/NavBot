#include NAVBOT_PCH_FILE
#include <extension.h>
#include <mods/modhelpers.h>
#include <util/helpers.h>
#include <util/entprops.h>
#include <sdkports/sdk_traces.h>
#include "nmrihbot.h"
#include "nmrihbot_sensor.h"

namespace
{
	inline int GetNMRiHTeam(CBaseEntity* entity)
	{
		int team = -1;
		entprops->GetEntProp(entity, Prop_Send, "m_iTeamNum", team);
		return team;
	}

	// Reads an entity's health. NMRiH zombies carry the standard m_iHealth
	// prop; -1 means "unreadable" and the stall watchdog then falls back to
	// range-only progress detection.
	inline int ReadEntityHealthValue(CBaseEntity* entity)
	{
		int health = -1;

		if (entprops->GetEntProp(entity, Prop_Data, "m_iHealth", health))
		{
			return health;
		}

		health = -1;

		if (entprops->GetEntProp(entity, Prop_Send, "m_iHealth", health))
		{
			return health;
		}

		return -1;
	}
}

// Combat-stall watchdog (fema dvl deadlock, blocker B): a zombie that stays
// the bot's primary threat for this long WITHOUT the bot damaging it, the bot
// taking damage from it, or the bot closing the range is a deadlock - the
// Combat(AttackMove) task only exits on "threat not visible", so a visible but
// unkillable/stuck zombie pinned bots in combat for 600+ s while the objective
// chain sat still (observed live: bots 1622 u from the dvl door, task stuck on
// Combat(AttackMove) for 13 min). On a stall the zombie is ignored for a while
// and the primary-threat override is dropped, so GetPrimaryKnownThreat stops
// returning it, the paused combat task ends with "No threat!" and control goes
// back to the objective chain. The ignore is cancelled the moment the zombie
// shows renewed life (it moves or takes damage), and a repeated stall on the
// same zombie doubles the ignore (capped), so temporarily stuck zombies get
// re-engaged while genuinely deadlocked ones fade out.
static ConVar s_nmrihCombatStallWindow("sm_navbot_nmrih_combat_stall_window", "10", FCVAR_GAMEDLL,
	"Seconds a zombie may stay the bot's primary threat without any combat progress before the combat-stall watchdog ignores it. 0 disables the watchdog.");

static ConVar s_nmrihCombatStallIgnore("sm_navbot_nmrih_combat_stall_ignore", "30", FCVAR_GAMEDLL,
	"Base seconds a deadlocked zombie is ignored after a stall. Doubles per repeated stall on the same zombie, capped at 240 s. 0 disables the ignore (watchdog off).");

static constexpr float NMRiH_STALL_RANGE_EPSILON = 32.0f; // closing below this counts as progress
static constexpr float NMRiH_STALL_TTL_CAP = 240.0f;

CNMRiHBotSensor::CNMRiHBotSensor(CNMRiHBot* bot) :
	ISensor(bot)
{
}

CNMRiHBotSensor::~CNMRiHBotSensor()
{
}

bool CNMRiHBotSensor::IsNMRiHZombie(CBaseEntity* entity)
{
	if (entity == nullptr)
	{
		return false;
	}

	const char* classname = gamehelpers->GetEntityClassname(entity);

	if (classname == nullptr)
	{
		return false;
	}

	return std::strncmp(classname, "npc_nmrih_", 10) == 0 &&
		std::strstr(classname, "zombie") != nullptr;
}

bool CNMRiHBotSensor::IsIgnored(CBaseEntity* entity) const
{
	if (entity == nullptr)
	{
		return true;
	}

	// Combat-stall watchdog: zombies this bot deadlocked on are ignored until
	// the ignore expires or the zombie shows renewed life (see UpdateCombatStall).
	if (IsStallIgnored(entity))
	{
		return true;
	}

	// All NPCs collected via the NPC scan list (gamedata + nmrih_zombies.txt) are zombies.
	if (!UtilHelpers::FClassnameIs(entity, "player"))
	{
		return false;
	}

	// Ignore unassigned/spectators, track fellow survivors as friendlies.
	return GetNMRiHTeam(entity) != 0;
}

void CNMRiHBotSensor::Update()
{
	ISensor::Update();
	UpdateCombatStall();
}

void CNMRiHBotSensor::Reset()
{
	ISensor::Reset();
	ResetCombatStall();
}

bool CNMRiHBotSensor::IsStallIgnored(CBaseEntity* entity) const
{
	if (entity == nullptr || m_stallIgnores.empty())
	{
		return false;
	}

	const float now = gpGlobals->curtime;

	for (const auto& entry : m_stallIgnores)
	{
		if (entry.expiry <= 0.0f || entry.expiry <= now)
		{
			continue; // released or expired
		}

		if (entprops->HandleToEntitySafe(entry.entity) == entity)
		{
			return true;
		}
	}

	return false;
}

void CNMRiHBotSensor::ResetCombatStall()
{
	m_stallIgnores.clear();
	m_stallThreat = CHandle<CBaseEntity>();
	m_stallTracking = false;
	m_stallLastSample = 0.0f;
	m_stallLastProgress = 0.0f;
	m_stallLastThreatHealth = -1;
	m_stallLastBotHealth = -1;
	m_stallLastDist = 0.0f;
}

void CNMRiHBotSensor::UpdateCombatStall()
{
	const float window = s_nmrihCombatStallWindow.GetFloat();

	if (window <= 0.0f || s_nmrihCombatStallIgnore.GetFloat() <= 0.0f)
	{
		if (m_stallTracking || !m_stallIgnores.empty())
		{
			ResetCombatStall();
		}

		return;
	}

	auto me = GetBot();

	if (me == nullptr || !me->IsAlive())
	{
		ResetCombatStall();
		return;
	}

	const float now = gpGlobals->curtime;

	// 1 Hz sampling is plenty: the window is measured in seconds and every
	// trace/prop read below would otherwise run every server frame.
	if (now - m_stallLastSample < 1.0f)
	{
		return;
	}

	m_stallLastSample = now;

	// --- service existing ignore entries ------------------------------------------------
	// Purge dead/recycled handles, and cancel an ACTIVE ignore as soon as the
	// zombie shows any life (it moves toward the bot or takes damage from
	// anyone) so a threat that became real again is re-engaged immediately.
	for (size_t i = 0; i < m_stallIgnores.size();)
	{
		StallIgnoreEntry& entry = m_stallIgnores[i];
		CBaseEntity* ent = entprops->HandleToEntitySafe(entry.entity);

		if (ent == nullptr || modhelpers->IsDead(ent) || !IsNMRiHZombie(ent))
		{
			m_stallIgnores[i] = m_stallIgnores.back();
			m_stallIgnores.pop_back();
			continue;
		}

		const float dist = (me->GetAbsOrigin() - UtilHelpers::getWorldSpaceCenter(ent)).Length();
		const int health = ReadEntityHealthValue(ent);

		if (entry.expiry > now)
		{
			const bool moved = dist < entry.baseDist - NMRiH_STALL_RANGE_EPSILON;
			const bool damaged = entry.baseHealth >= 0 && health >= 0 && health < entry.baseHealth;

			if (moved || damaged)
			{
				entry.expiry = 0.0f; // released; the entry stays as repeat-escalation memory
			}
		}

		entry.baseDist = dist;
		entry.baseHealth = health;
		++i;
	}

	// --- track the current primary threat -------------------------------------------------
	const CKnownEntity* threat = GetPrimaryKnownThreat(ISensor::ANY_THREATS);
	CBaseEntity* threatEnt = threat != nullptr ? threat->GetEntity() : nullptr;

	if (threatEnt == nullptr || !IsNMRiHZombie(threatEnt) || modhelpers->IsDead(threatEnt))
	{
		m_stallTracking = false;
		return;
	}

	const float dist = (me->GetAbsOrigin() - UtilHelpers::getWorldSpaceCenter(threatEnt)).Length();
	const int threatHealth = ReadEntityHealthValue(threatEnt);
	const int botHealth = me->GetHealth();

	if (!m_stallTracking || entprops->HandleToEntitySafe(m_stallThreat) != threatEnt)
	{
		m_stallThreat = CHandle<CBaseEntity>(threatEnt);
		m_stallTracking = true;
		m_stallLastProgress = now;
		m_stallLastThreatHealth = threatHealth;
		m_stallLastBotHealth = botHealth;
		m_stallLastDist = dist;
		return;
	}

	bool progress = false;

	if (m_stallLastThreatHealth >= 0 && threatHealth >= 0 && threatHealth < m_stallLastThreatHealth)
	{
		progress = true; // the bot (or a teammate) is damaging the zombie
	}

	if (botHealth < m_stallLastBotHealth)
	{
		progress = true; // the zombie is actively hurting the bot - keep fighting it
	}

	if (dist < m_stallLastDist - NMRiH_STALL_RANGE_EPSILON)
	{
		progress = true; // the bot is closing the range
	}

	m_stallLastThreatHealth = threatHealth;
	m_stallLastBotHealth = botHealth;
	m_stallLastDist = dist;

	if (progress)
	{
		m_stallLastProgress = now;
		return;
	}

	if (now - m_stallLastProgress < window)
	{
		return;
	}

	// --- deadlock confirmed ----------------------------------------------------------------
	// Ignore this zombie for a while and drop the primary-threat override: the
	// override bypasses IsIgnored in GetPrimaryKnownThreat, and the fallback
	// zombie scan in the main task skips ignored entities, so nothing re-registers
	// it while the ignore lasts. The combat task's next GetPrimaryKnownThreat then
	// returns null and it ends with "No threat!", returning control to the
	// objective chain (the main task can't do this itself while it is paused
	// under the combat stack).
	float ttl = s_nmrihCombatStallIgnore.GetFloat();
	int repeats = 1;
	bool found = false;

	for (auto& entry : m_stallIgnores)
	{
		if (entprops->HandleToEntitySafe(entry.entity) == threatEnt)
		{
			++entry.repeats;
			repeats = entry.repeats;
			ttl = s_nmrihCombatStallIgnore.GetFloat();

			for (int r = 1; r < entry.repeats; ++r)
			{
				ttl *= 2.0f;
			}

			if (ttl > NMRiH_STALL_TTL_CAP)
			{
				ttl = NMRiH_STALL_TTL_CAP;
			}

			entry.expiry = now + ttl;
			entry.baseDist = dist;
			entry.baseHealth = threatHealth;
			found = true;
			break;
		}
	}

	if (!found)
	{
		StallIgnoreEntry entry(threatEnt);
		entry.repeats = 1;
		entry.expiry = now + ttl;
		entry.baseDist = dist;
		entry.baseHealth = threatHealth;
		m_stallIgnores.push_back(entry);
	}

	SetPrimaryThreatOverride(nullptr);
	m_stallTracking = false;

	const char* classname = gamehelpers->GetEntityClassname(threatEnt);

	smutils->LogMessage(myself,
		"[NMRiH STALL] %s ignoring %s for %.0fs: no damage/range progress in %.0fs (hp=%d botHp=%d dist=%.0f repeats=%d)",
		me->GetDebugIdentifier(),
		classname != nullptr ? classname : "?",
		ttl, window, threatHealth, botHealth, dist, repeats);
}

bool CNMRiHBotSensor::IsFriendly(CBaseEntity* entity) const
{
	if (entity == nullptr)
	{
		return false;
	}

	return UtilHelpers::FClassnameIs(entity, "player") && GetNMRiHTeam(entity) == 0;
}

bool CNMRiHBotSensor::IsEnemy(CBaseEntity* entity) const
{
	return !UtilHelpers::FClassnameIs(entity, "player");
}

bool CNMRiHBotSensor::IsAbleToSee(CBaseEntity* entity, const bool checkFOV) const
{
	if (entity == nullptr)
	{
		return false;
	}

	// Only override visibility for NMRiH zombies (combat characters). The base
	// ISensor::IsAbleToSee uses BotSensorTraceFilter which skips combat
	// characters during raycast, so a trace towards a zombie passes through its
	// hull and hits whatever is behind it - the base check can never succeed
	// for NPCs. Instead trace from the eyes to the zombie's center with a
	// filter that ignores the shooter and the target itself, but blocks on
	// world geometry, props and other NPCs (anything that would stop a bullet).
	// NOTE: an earlier version of this override skipped the trace entirely,
	// which made every zombie on the map "visible": bots shot walls across
	// the level while zombies walked up and killed them. Never do that again.
	if (IsNMRiHZombie(entity))
	{
		auto me = GetBot();
		auto start = me->GetEyeOrigin();
		auto pos = UtilHelpers::getWorldSpaceCenter(entity);
		constexpr float kZombieVisionRange = 3000.0f;

		if ((start - pos).LengthSqr() > (kZombieVisionRange * kZombieVisionRange))
		{
			return false;
		}

		// NMRiH zombies are permanently hostile and chase survivors from any
		// direction, so a bot must never need to be *facing* a zombie to
		// consider it visible. SetPrimaryThreatOverride and the sensor's
		// override-update branch both query visibility with checkFOV=true; if
		// a zombie could sit outside the bot's current facing cone, its
		// override visibility would be cleared every tick (stale-override
		// cleanup would then drop it, causing ENGAGE spam and single-shot
		// fire). Turning/aiming is owned by ICombat's CombatAim, not the
		// sensor, so zombie visibility here is purely line-of-sight.
		trace::CTraceFilterIgnoreVector filter;
		filter.AddEntityToIgnore(me->GetEntity());
		filter.AddEntityToIgnore(entity);

		trace_t tr;
		trace::line(start, pos, MASK_BLOCKLOS | CONTENTS_IGNORE_NODRAW_OPAQUE, &filter, tr);

		return tr.fraction >= 1.0f && !tr.startsolid;
	}

	return ISensor::IsAbleToSee(entity, checkFOV);
}
