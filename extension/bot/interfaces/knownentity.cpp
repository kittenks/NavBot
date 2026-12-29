#include NAVBOT_PCH_FILE
#include <cstring>
#include <extension.h>
#include <extplayer.h>
#include <bot/interfaces/base_interface.h>
#include <bot/basebot.h>
#include <navmesh/nav_mesh.h>
#include <navmesh/nav_area.h>
#include <util/helpers.h>
#include <util/sdkcalls.h>
#include <entities/baseentity.h>
#include "knownentity.h"

#ifdef EXT_VPROF_ENABLED
#include <tier0/vprof.h>
#endif // EXT_VPROF_ENABLED

CKnownEntity::CKnownEntity(CBaseEntity* entity) :
	m_handle(entity), m_baseent(entity), m_rawEnt(entity),
	// Cache the entity index in the member-init list so it is set BEFORE Init()
	// runs (Init resolves the entity through GetEntitySafe, which prefers the
	// index). ReferenceToEntity(index) is safe to call later even if the entity
	// was freed.
	m_entityIndex(entity != nullptr ? gamehelpers->EntityToBCompatRef(entity) : -1)
{
	Init();
	UpdatePosition();
}

CKnownEntity::~CKnownEntity()
{
}

void CKnownEntity::Init()
{
	m_timeknown = gpGlobals->curtime;
	m_timelastvisible = -9999.0f;
	m_timelastinfo = -9999.0f;
	m_timesincelastnoise = -9999.0f;
	m_timevisible = -9999.0f;
	m_visible = false;
	m_lkpwasseen = false;
	m_lastknownarea = nullptr;
	m_lastknownposition.Init(0.0f, 0.0f, 0.0f);
	m_lastknownvelocity.Init(0.0f, 0.0f, 0.0f);

	CBaseEntity* entity = GetEntitySafe();

	// The handle can already be dangling when the entity was removed between the
	// moment the sensor collected it and this insertion (NMRiH removes and recreates
	// entities on round setup). GetEntityClassname does not accept NULL.
	if (entity == nullptr)
	{
		m_classname.clear();
		m_player = nullptr;
		return;
	}

	m_classname = gamehelpers->GetEntityClassname(entity);
	m_player = extmanager->GetPlayerOfEntity(entity);
}

bool CKnownEntity::operator==(const CKnownEntity& other)
{
	const CKnownEntity& lhs = *this;
	return lhs == other;
}

bool CKnownEntity::operator==(const CKnownEntity& other) const
{
	// Compare the RESOLVED entities, not the raw handles: NMRiH handle
	// serials are incompatible with SDK2013 CBaseHandle::Get(), so handle
	// identity is meaningless there (AddKnownEntity could not dedup and
	// IsKnown always missed). Resolved pointers are the reliable identity;
	// the cached index is the fallback when a side cannot be resolved.
	CBaseEntity* a = GetEntitySafe();
	CBaseEntity* b = other.GetEntitySafe();

	if (a != nullptr && b != nullptr)
	{
		return a == b;
	}

	return m_entityIndex > 0 && m_entityIndex == other.m_entityIndex;
}

bool CKnownEntity::operator==(const CKnownEntity* other)
{
	if (other == nullptr)
	{
		return false;
	}

	const CKnownEntity& lhs = *this;
	const CKnownEntity& rhs = *other;
	return lhs == rhs;
}

bool CKnownEntity::operator==(const CKnownEntity* other) const
{
	if (other == nullptr)
	{
		return false;
	}

	return *this == *other;
}

CBaseEntity* CKnownEntity::GetEntitySafe() const
{
	// NMRiH's entity handle serials are incompatible with SDK2013
	// CBaseHandle::Get(): it returns garbage (or null) even for live entities.
	// That poisoned the whole resolution chain below and left the bot's known
	// list permanently blind - GetPrimaryKnownThreat() saw nothing, so bots
	// never engaged through the combat interface and only fired stray shots
	// from the raw fallback. The entity index is the one identity that is
	// reliable across all games (same pattern as
	// entprops->GetHandlePropEntitySafe), so resolve through the index first
	// and keep the pointer chain only as a last resort.
	CBaseEntity* ent = nullptr;

	if (m_entityIndex > 0)
	{
		ent = gamehelpers->ReferenceToEntity(m_entityIndex);

		// Guard against index reuse: if the slot now holds a different entity
		// (props, players), reject it unless the classname matches the cached
		// one. Same-classname reuse (a fresh zombie in a recycled slot) is a
		// valid retarget and stays accepted.
		if (ent != nullptr && !m_classname.empty())
		{
			const char* cn = gamehelpers->GetEntityClassname(ent);

			if (cn == nullptr || strcmp(cn, m_classname.c_str()) != 0)
			{
				ent = nullptr;
			}
		}
	}

	if (ent == nullptr)
	{
		ent = m_handle.Get();
		if (ent == nullptr)
		{
			ent = m_baseent.GetBaseEntity();
		}
		if (ent == nullptr)
		{
			ent = m_rawEnt;
		}

		if (ent != nullptr && m_entityIndex > 0)
		{
			// Cross-validate against the cached entity index. ReferenceToEntity()
			// is safe to call with any index (returns nullptr if the slot is
			// empty). This prevents crashes on dangling CBaseEntity* pointers
			// after entity death (0xbaadf00d / 0xfeeefeee freed-heap patterns).
			if (gamehelpers->ReferenceToEntity(m_entityIndex) != ent)
			{
				ent = nullptr;
			}
		}
	}

	return ent;
}

float CKnownEntity::GetTimeSinceBecomeKnown() const { return gpGlobals->curtime - m_timeknown; }

float CKnownEntity::GetTimeSinceBecameVisible() const { return gpGlobals->curtime - m_timelastvisible; }

float CKnownEntity::GetTimeSinceLastInfo() const { return gpGlobals->curtime - m_timelastinfo; }

float CKnownEntity::GetTimeSinceLastHeard() const { return gpGlobals->curtime - m_timesincelastnoise; }

float CKnownEntity::GetTimeSinceLastVisible() const { return gpGlobals->curtime - m_timevisible; }

bool CKnownEntity::IsObsolete() const
{
	CBaseEntity* ent = GetEntitySafe();
	return !ent || GetTimeSinceLastInfo() > time_to_become_obsolete() || !UtilHelpers::IsEntityAlive(ent);
}

bool CKnownEntity::IsValid() const
{
	return GetEntitySafe() != nullptr;
}

void CKnownEntity::UpdatePosition()
{
#ifdef EXT_VPROF_ENABLED
	VPROF_BUDGET("CKnownEntity::UpdatePosition", "NavBot");
#endif // EXT_VPROF_ENABLED

	constexpr auto NAV_AREA_DIST = 512.0f;

	CBaseEntity* pEntity = GetEntitySafe();

	if (pEntity != nullptr)
	{
		m_timelastinfo = gpGlobals->curtime;
		m_lastknownposition = UtilHelpers::getEntityOrigin(pEntity);
		entityprops::GetEntityAbsVelocity(pEntity, m_lastknownvelocity);
		CNavArea* newArea = nullptr;

		if (m_player)
		{
			newArea = m_player->GetLastKnownNavArea();
		}
		else
		{
			newArea = TheNavMesh->GetNearestNavArea(m_lastknownposition, NAV_AREA_DIST);
		}

		if (newArea != nullptr)
		{
			m_lastknownarea = newArea;
		}
	}
}

void CKnownEntity::UpdateHeard()
{
	UpdatePosition();
	m_timesincelastnoise = gpGlobals->curtime;
}

void CKnownEntity::UpdateVisibilityStatus(bool visible)
{
	if (visible)
	{
		if (!m_visible)
		{
			m_timelastvisible = gpGlobals->curtime;
		}

		m_timevisible = gpGlobals->curtime;
	}

	m_visible = visible;
}

void CKnownEntity::DebugDraw(const float duration) const
{
	static Vector box_mins{ -16.0f, -16.0f, -16.0f };
	static Vector box_maxs{ 16.0f, 16.0f, 16.0f };
	static Vector text_height_offset{ 0.0f, 0.0f, 32.0f };

	int r, g, b;

	if (IsVisibleNow())
	{
		r = 0;
		g = 180;
		b = 0;
	}
	else
	{
		r = 255;
		g = 0;
		b = 0;
	}

	NDebugOverlay::Box(m_lastknownposition, box_mins, box_maxs, r, g, b, 127, duration);
	NDebugOverlay::Text(m_lastknownposition + text_height_offset, true, duration, "#%i <%s> TSK: %g TSV: %g TSI: %g TSH: %g", 
		m_handle.IsValid() ? m_handle.GetEntryIndex() : m_baseent.GetIndex(), m_classname.c_str(), GetTimeSinceBecomeKnown(), GetTimeSinceBecameVisible(), GetTimeSinceLastInfo(), 
		GetTimeSinceLastHeard());
}

const bool CKnownEntity::IsEntityOfClassname(const char* classname) const
{
	return UtilHelpers::StringMatchesPattern(m_classname.c_str(), classname, 0);
}

const char* CKnownEntity::GetDebugIdentifier() const
{
	static std::array<char, 512> string;

	ke::SafeSprintf(string.data(), string.size(), "#%i <%s>", m_handle.GetEntryIndex(), m_classname.c_str());

	return string.data();
}

void CKnownEntity::GetEyePositionAndAngles(Vector& eyePos, QAngle& eyeAng) const
{
	if (IsPlayer())
	{
		eyePos = GetPlayerInstance()->GetEyeOrigin();
		eyeAng = GetPlayerInstance()->GetEyeAngles();
	}
	else
	{
		CBaseEntity* ptr = GetEntitySafe();
		eyePos = UtilHelpers::getEntityEyePosition(ptr);
		eyeAng = UtilHelpers::getEntityAngles(ptr);
	}
}
