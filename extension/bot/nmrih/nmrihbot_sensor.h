#ifndef __NAVBOT_NMRIHBOT_SENSOR_H_
#define __NAVBOT_NMRIHBOT_SENSOR_H_

#include <vector>
#include <bot/interfaces/sensor.h>

class CNMRiHBot;

class CNMRiHBotSensor : public ISensor
{
public:
	CNMRiHBotSensor(CNMRiHBot* bot);
	~CNMRiHBotSensor() override;

	bool IsIgnored(CBaseEntity* entity) const override;
	bool IsFriendly(CBaseEntity* entity) const override;
	bool IsEnemy(CBaseEntity* entity) const override;

	// NMRiH zombies are combat characters; the base BotSensorTraceFilter skips
	// combat characters during line-of-sight traces so bots can never "see" them.
	// Override to use a trace filter that hits the zombie itself.
	virtual bool IsAbleToSee(CBaseEntity* entity, const bool checkFOV = true) const override;

	// Combat-stall watchdog driver (see UpdateCombatStall): services the ignore
	// list and samples the primary threat once per second. ISensor::Update runs
	// from CBaseBot::Update every frame, so this also works while the bot is
	// paused inside the combat task stack - exactly when the main task cannot
	// observe the deadlock itself.
	void Update() override;
	void Reset() override;

	static bool IsNMRiHZombie(CBaseEntity* entity);

private:
	// One zombie this bot has deadlocked on. NMRiH handle serials are broken
	// (CHandle::Get() returns null for live NPCs), so stored handles are only
	// ever resolved through entprops->HandleToEntitySafe, exactly like the rest
	// of the NMRiH pipeline.
	struct StallIgnoreEntry
	{
		StallIgnoreEntry() = default;
		explicit StallIgnoreEntry(CBaseEntity* entity) : entity(entity) {}

		CHandle<CBaseEntity> entity;
		float expiry = 0.0f;	// curtime the ignore ends; 0 = released
		int repeats = 0;		// stalls observed on this entity (TTL escalation)
		float baseDist = 0.0f;	// bot<->zombie range at the latest sample
		int baseHealth = -1;	// zombie health at the latest sample (-1 = unread)
	};

	void UpdateCombatStall();
	void ResetCombatStall();
	bool IsStallIgnored(CBaseEntity* entity) const;

	std::vector<StallIgnoreEntry> m_stallIgnores;

	// Stall tracker for the current primary threat (1 Hz samples). Any progress
	// (zombie damaged, bot damaged, bot closing range) restarts the window.
	CHandle<CBaseEntity> m_stallThreat;
	bool m_stallTracking = false;
	float m_stallLastSample = 0.0f;
	float m_stallLastProgress = 0.0f;
	int m_stallLastThreatHealth = -1;
	int m_stallLastBotHealth = -1;
	float m_stallLastDist = 0.0f;
};

#endif // !__NAVBOT_NMRIHBOT_SENSOR_H_
