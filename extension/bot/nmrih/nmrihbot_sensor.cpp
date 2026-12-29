#include NAVBOT_PCH_FILE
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
}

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

	// All NPCs collected via the NPC scan list (gamedata + nmrih_zombies.txt) are zombies.
	if (!UtilHelpers::FClassnameIs(entity, "player"))
	{
		return false;
	}

	// Ignore unassigned/spectators, track fellow survivors as friendlies.
	return GetNMRiHTeam(entity) != 0;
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
