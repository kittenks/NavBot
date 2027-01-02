#ifndef __NAVBOT_BOT_SHARED_BREAK_ENTITY_TASK_H_
#define __NAVBOT_BOT_SHARED_BREAK_ENTITY_TASK_H_

#include <functional>
#include <utility>

#include <mods/basemod.h>
#include <util/entprops.h>

/**
 * @brief General purpose task for breaking entities.
 * This task moves the bot close to the entity. Breaking is handled by the movement interface 'BreakObstacle' action.
 * 
 * @tparam BotClass Bot class.
 * @tparam PathCostClass Path cost class.
 */
template <typename BotClass, typename PathCostClass>
class CBotSharedBreakEntityTask : public AITask<BotClass>
{
public:
	CBotSharedBreakEntityTask(CBaseEntity* entity) :
		m_target(entity)
	{
	}

	// Optional abort check (NMRiH sets it): the owning mod can signal that the
	// bot's current objective has moved on - the map completed it through another
	// route while the bot was still breaking (observed on nmo_toxtethdark objB:
	// the phone fired ObjectiveComplete while the squad was still shooting a
	// scanned door, and the break task never ended, so the paused leader stranded
	// the chain on the next objective). Yielding returns control to the main task,
	// whose re-pin logic then follows the game to the new objective. Empty = old
	// behavior (break until the entity is gone).
	void SetAbortCheck(std::function<bool()> fn) { m_abort = std::move(fn); }

	TaskResult<BotClass> OnTaskStart(BotClass* bot, AITask<BotClass>* pastTask) override
	{
		// NMRiH handle serials break CHandle::Get() (returns null for live
		// entities); resolve via the entry index like the rest of the pipeline.
		CBaseEntity* entity = entprops->HandleToEntitySafe(m_target);

		if (!entity)
		{
			return AITask<BotClass>::Done("NULL target entity!");
		}

#if 0
		constexpr auto maxhealth = std::numeric_limits<int>::max() - 1;

		if (!modhelpers->IsEntityDamageable(entity, maxhealth))
		{
			return AITask<BotClass>::Done("Entity doesn't take damage!");
		}

		if (!modhelpers->IsEntityDamageableBy(entity, bot->GetEntity()))
		{
			return AITask<BotClass>::Done("Bot can't damage the target entity!");
		}
#endif // 0

		Vector center = UtilHelpers::getWorldSpaceCenter(entity);
		Vector pos = trace::getground(center);
		PathCostClass cost(bot);
		if (!m_nav.ComputePathToPosition(bot, pos, cost))
		{
			if (bot->IsDebugging(BOTDEBUG_TASKS))
			{
				bot->DebugPrintToConsole(255, 0, 0, "%s BreakEntityTask: No complete path to entity %s at <%s>! \n",
					bot->GetDebugIdentifier(), UtilHelpers::textformat::FormatEntity(entity), UtilHelpers::textformat::FormatVector(center));
			}
		}

		m_nav.StartRepathTimer();
		return AITask<BotClass>::Continue();
	}

	TaskResult<BotClass> OnTaskUpdate(BotClass* bot) override
	{
		if (m_abort && m_abort())
		{
			return AITask<BotClass>::Done("Objective advanced past this break task!");
		}

		if (bot->GetMovementInterface()->IsBreakingObstacle())
		{
			return AITask<BotClass>::Continue();
		}

		// NMRiH handle serials break CHandle::Get() (returns null for live
		// entities); resolve via the entry index like the rest of the pipeline.
		CBaseEntity* entity = entprops->HandleToEntitySafe(m_target);

		if (!entity)
		{
			return AITask<BotClass>::Done("NULL target entity!");
		}

		if (modhelpers->IsBreakableBroken(entity))
		{
			return AITask<BotClass>::Done("Entity is broken!");
		}

		Vector center = UtilHelpers::getWorldSpaceCenter(entity);
		Vector pos = trace::getground(center);
		CBaseEntity* obstacle = nullptr;

		bool traversable = bot->GetMovementInterface()->IsPotentiallyTraversable(bot->GetAbsOrigin(), pos, nullptr, true, &obstacle);

		if (traversable || obstacle == entity)
		{
			bot->GetMovementInterface()->BreakObstacle(entity);
			return AITask<BotClass>::Continue();
		}

		if (bot->GetRangeTo(center) <= 150.0f)
		{
			bot->GetMovementInterface()->BreakObstacle(entity);
			return AITask<BotClass>::Continue();
		}

		if (m_nav.NeedsRepath())
		{
			PathCostClass cost(bot);

			m_nav.ComputePathToPosition(bot, pos, cost);
			m_nav.StartRepathTimer();
		}

		m_nav.Update(bot);
		return AITask<BotClass>::Continue();
	}

	const char* GetName() const override { return "BreakEntity"; }

private:
	CMeshNavigator m_nav;
	CHandle<CBaseEntity> m_target;
	std::function<bool()> m_abort;
};

#endif // !__NAVBOT_BOT_SHARED_BREAK_ENTITY_TASK_H_
