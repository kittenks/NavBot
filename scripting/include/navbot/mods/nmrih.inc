#if defined _navbot_mod_nmrih_interface_included
 #endinput
#endif
#define _navbot_mod_nmrih_interface_included

/**
 * No More Room in Hell exclusive mod interface API. Using these functions
 * outside NMRiH will result in errors.
 *
 * The active objective boundary is sourced from the game's own
 * nmrih_objective_boundary OnObjectiveBegin / OnObjectiveEnd outputs. The
 * companion support plugin (nmrih_objstep.sp) observes them through
 * SourceMod's HookEntityOutput and republishes them here; the extension never
 * reads plugin convars and never patches game code or vtables.
 */
methodmap NavBotNMRIHModInterface < NavBotModInterface
{
	/**
	 * Publishes the targetname of the objective boundary the game currently has
	 * active. Call this from the OnObjectiveBegin output hook.
	 *
	 * @param name		Targetname of the nmrih_objective_boundary entity.
	 */
	public static native void SetActiveObjectiveBoundary(const char[] name);

	/**
	 * Clears the active objective boundary when it still matches the given
	 * targetname. Call this from the OnObjectiveEnd output hook; a late End
	 * can not wipe a newer Begin.
	 *
	 * @param name		Targetname of the boundary that ended.
	 */
	public static native void ClearActiveObjectiveBoundary(const char[] name);
}
