#include NAVBOT_PCH_FILE
#include <mods/nmrih/nmrih_mod.h>
#include <util/pawnutils.h>
#include "nmrih.h"

// SourceMod bridge for the NMRiH objective chain. The companion support plugin
// (nmrih_objstep.sp) observes the nmrih_objective_boundary OnObjectiveBegin /
// OnObjectiveEnd outputs through SourceMod's HookEntityOutput and publishes the
// active boundary targetname here. This replaces the old AcceptInput vtable
// write hook: no game code, vtable slot or byte is ever patched, and no plugin
// convar is read by the extension.
namespace natives::mods::nmrih
{
#ifndef NO_SOURCEPAWN_API
	static CNMRiHMod* GetNMRiHMod(IPluginContext* context)
	{
		CNMRiHMod* mod = pawnutils::GetModInterfacePointerOfType<CNMRiHMod>(Mods::ModType::MOD_NMRIH);

		if (!mod)
		{
			context->ReportError("This native is only available on No More Room in Hell.");
			return nullptr;
		}

		return mod;
	}

	static cell_t SetActiveObjectiveBoundary(IPluginContext* context, const cell_t* params)
	{
		CNMRiHMod* mod = GetNMRiHMod(context);

		if (!mod)
		{
			return 0;
		}

		char* str;
		context->LocalToString(params[1], &str);
		mod->SMAPI_SetActiveObjectiveBoundary(str);
		return 0;
	}

	static cell_t ClearActiveObjectiveBoundary(IPluginContext* context, const cell_t* params)
	{
		CNMRiHMod* mod = GetNMRiHMod(context);

		if (!mod)
		{
			return 0;
		}

		char* str;
		context->LocalToString(params[1], &str);
		mod->SMAPI_ClearActiveObjectiveBoundary(str);
		return 0;
	}
#endif // !NO_SOURCEPAWN_API

	void setup(std::vector<sp_nativeinfo_t>& nv)
	{
#ifndef NO_SOURCEPAWN_API
		sp_nativeinfo_t list[] = {
			{"NavBotNMRIHModInterface.SetActiveObjectiveBoundary", SetActiveObjectiveBoundary},
			{"NavBotNMRIHModInterface.ClearActiveObjectiveBoundary", ClearActiveObjectiveBoundary},
		};

		nv.insert(nv.end(), std::begin(list), std::end(list));
#endif // !NO_SOURCEPAWN_API

	}
}
