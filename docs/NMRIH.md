# No More Room in Hell (NMRiH) Support

This branch adds **No More Room in Hell** (Steam AppID `224260`) support to NavBot.
NMRiH uses the Source SDK 2013 engine branch (ZPS-derived), has no built-in
navigation mesh on most community maps, and does not expose `IBotManager`.
NavBot therefore creates bots via `CreateFakeClient`, generates and loads its own
standalone NavMesh, and drives survival / objective maps through game-owned
events and entity inputs.

> This document describes the NMRiH support branch, not the official upstream
> NavBot release. All NMRiH-specific source, configuration, gamedata, and
> documentation are English-only.

## Requirements

- SourceMod 1.12 or newer, Metamod:Source 1.12 or newer
- A dedicated NMRiH server with Source SDK 2013 (`-game nmrih`)
- The **SDK 2013 x86** build of `navbot.ext.2.sdk2013.dll` (or `.so` on Linux)
- SourceMod's community gamedata files for NMRiH
  (`sdkhooks.games/game.nmrih.txt` and `sdktools.games/game.nmrih.txt`),
  shipped with SourceMod 1.12+

## What Is Included

| Path | Purpose |
| --- | --- |
| `configs/mod_loader.cfg` | Detects NMRiH by AppID `224260` as `MOD_NMRIH` |
| `gamedata/navbot.games/game.nmrih.txt` | Game keys, hook offsets, and platform-specific vtable slot indices |
| `configs/nmrih/weapons.cfg` | Weapon metadata for NMRiH firearms, melee weapons, and hand tools |
| `data/nmrih/*.obj` | Per-map offline objective/extraction boundary tables generated from BSP entity lumps |
| `extension/mods/nmrih/` | `CNMRiHMod`: game-mode detection, objective boundary hook, round/objective/extraction state |
| `extension/bot/nmrih/` | `CNMRiHBot`: bot lifecycle, sensor, main task, weapon/tool handling, survival and objective behaviors |
| `extension/util/helpers.{h,cpp}` | `UtilHelpers::gamedata::GetVTableSlot()` - validated gamedata vtable slot lookup |

Core extension changes keep optional game hooks (such as `Event_Killed` /
`Event_KilledOther`) configurable through gamedata so a missing offset disables
that hook instead of failing extension load. Standalone NavMesh generation and
door/blocker handling were extended for NPC-driven maps without a compiled mesh.

## Gamedata-Driven VTable Slots

NMRiH does not expose C++ headers for its player, weapon, and objective classes.
The extension needs a small set of virtual function slots to spawn fake clients,
grant and switch weapons, and drive hold-to-use objectives. **All slot
indices live in gamedata**, never as hardcoded numbers in C++:

All values were verified against the four NMRiH server binaries
(`server.dll`, `x64/server.dll`, `server_srv.so`, `linux64/server_srv.so`)
and SourceMod's community gamedata:

| Gamedata key | Function | Windows | Windows64 | Linux | Linux64 |
| --- | --- | ---: | ---: | ---: | ---: |
| `PhysicsSimulate` | `CBasePlayer::PhysicsSimulate` | 112 | 112 | 113 | 113 |
| `Spawn` | `CNMRiH_Player::Spawn` | 24 | 24 | 25 | 25 |
| `Weapon_Switch` | `CBaseCombatCharacter::Weapon_Switch` | 275 | 275 | 276 | 276 |
| `GiveNamedItem` | `CBasePlayer::GiveNamedItem` | 424 | 424 | 425 | 425 |
| `AcceptInput` | `CBaseEntity::AcceptInput` (sdkcall) | 38 | 38 | 39 | 39 |
| `StartUsing` | `CNMRiH_Trigger_ProgressWeapon::StartUsing` (`Use`) | 104 | 104 | 105 | 105 |
| `PickupCheck` | Verified slot, reserved (the old diagnostic probe was removed) | 19 | 19 | - | - |

Windows x86 uses an MSVC `__thiscall` ABI; Linux, Windows64, and other
architectures use the native C++ ABI. The active objective boundary is
published by the companion `nmrih_objstep.sp` support plugin: it hooks the
boundary's `OnObjectiveBegin` / `OnObjectiveEnd` outputs through SourceMod's
gamedata-driven `HookEntityOutput` and pushes the targetname into the
extension via the `NavBotNMRIHModInterface` native. The extension never
patches game code, vtables, or bytes, and no raw `module base + RVA` function
pointer or hardcoded struct offset is used in NMRiH production code (entity
state is read through SourceMod datamap/netprop lookups). After a game
update, only the gamedata values need to be refreshed.

`navbot.games/game.nmrih.txt` is checked first, then SourceMod's
`sdkhooks.games/game.nmrih.txt` and `sdktools.games/game.nmrih.txt`.
`UtilHelpers::gamedata::GetVTableSlot()` caches results and validates every
value is within `[0, 1024)`; if a key is missing or invalid, the call is
**disabled safely** instead of indexing an unverified vtable entry. This avoids
the crashes associated with platform-specific slots hardcoded in the binary.
There are no runtime ConVar overrides: gamedata is the single source of truth
for every vtable slot, so a game update is fixed by updating the gamedata file
alone.

## Victory Detection

NMRiH survival maps may finish through the game's wave-controller custom-win
path, which fires `map_complete` (and `state_change` with `state=4`) instead of
`round_end` or `extraction_complete`. The companion reporter plugins in
[navbot-plugins](https://github.com/kittenks/navbot-plugins) transcribe both
`round_end` and `map_complete` victory verdicts when survivors are alive; they
never modify GameRules state or force objectives.

## Building

Use AMBuild with the SDK 2013 target (NMRiH shares the SDK 2013 branch):

```bash
mkdir build && cd build
python3 ../configure.py \
  --sdks=sdk2013 \
  --hl2sdk-root=/path/to/hl2sdk \
  --sm-path=/path/to/sourcemod \
  --mms-path=/path/to/metamod-source \
  --enable-optimize \
  --targets=x86
ambuild
```

The package contains `addons/sourcemod/extensions/navbot.ext.2.sdk2013.dll`,
`addons/sourcemod/gamedata/navbot.games/game.nmrih.txt`,
`addons/sourcemod/configs/navbot/nmrih/`, and
`addons/sourcemod/data/navbot/nmrih/`.

## CI

- `.github/workflows/nmrih-ci.yml` validates the English-only requirement and
  platform gamedata keys, then builds the SDK 2013 extension for Windows x86
  and Linux x86/x86_64 and uploads the packages as artifacts.
- `.github/workflows/build-action.yml` builds all supported engine targets on
  every push, including SDK 2013.

## Troubleshooting

- **Bots stay as bodiless spectators:** confirm `game.nmrih.txt` is installed
  and `Spawn` resolves; check `errors_YYYYMMDD.log` for
  `Missing gamedata vtable slot`.
- **Bots spawn unarmed:** verify `GiveNamedItem`, `Weapon_Switch`, and
  `configs/navbot/nmrih/weapons.cfg` are present.
- **Objectives not tracked:** confirm `data/navbot/nmrih/<map>.obj` exists;
  regenerate from the BSP entity lump if the map is new.
- **Wrong vtable slot on a custom NMRiH build:** edit the platform slot in
  `gamedata/navbot.games/game.nmrih.txt` (or create a SourceMod `custom/`
  override) rather than rebuilding the extension.
