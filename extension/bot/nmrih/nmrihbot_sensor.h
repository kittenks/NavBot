#ifndef __NAVBOT_NMRIHBOT_SENSOR_H_
#define __NAVBOT_NMRIHBOT_SENSOR_H_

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

	static bool IsNMRiHZombie(CBaseEntity* entity);
};

#endif // !__NAVBOT_NMRIHBOT_SENSOR_H_
