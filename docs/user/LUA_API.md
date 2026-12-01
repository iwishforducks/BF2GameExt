# Lua API

All functions below are registered globally and callable from any mission, ScriptInit, or shell script. To check for what builds they are available on, see the [compatibility table](../../README.md#compatibility).

## Detection

Set alongside the function registrations, so scripts can degrade gracefully when the extension isn't installed (`GameExt` is simply `nil` in vanilla).

| Field | Description |
|-------|-------------|
| `GameExt` | A table when BF2GameExt is loaded; `nil` otherwise. |
| `GameExt.version` | Version string, e.g. `"1.0.0"`. |
| `GameExt.build` | Which executable is being patched: `"modtools"`, `"steam"`, `"gog"` or `"unknown"`. |
| `GameExt.TestVersion(major [, minor [, patch]])` | `true` if the running BF2GameExt is that version or newer. Missing parts count as 0. Since 1.1.0. |
| `GameExt.IsPatchActive(section, key)` | `true` if that `BF2GameExt.ini` setting is on and running this session (see below). Since 1.1.0. |
| `GameExt.disable` | Write-only opt-out. Set it truthy to disable BF2GameExt's intrusive gameplay features for a mission (see below). |

```lua
if GameExt then
    print("BF2GameExt " .. GameExt.version .. " on " .. GameExt.build)
    SetFogEnable(1)
end
```

`GameExt.TestVersion` is `nil` on builds older than 1.1.0, so check that it exists before calling it:

```lua
if GameExt and GameExt.TestVersion and GameExt.TestVersion(1, 1, 0) then
    -- use something added in 1.1.0
end
```

**Checking a setting (`GameExt.IsPatchActive`)** - Pass the `[Section]` and key exactly as they appear in `BF2GameExt.ini`, so a mod can load content that needs a raised limit only when the player has it:

```lua
local function PatchActive(section, key)
    return GameExt and GameExt.IsPatchActive and GameExt.IsPatchActive(section, key)
end

if PatchActive("LimitIncreases", "ComboAnimIncrease") then
    -- load the full hero roster
else
    -- stay under the stock combo animation limits
end
```

- It answers for this session. Settings are read when the game starts, so editing the INI while playing changes nothing until a restart.
- A setting that is on but could not be installed on this game version answers `false`.
- `Features, Prone` is decided per mission when `ingame.lvl` is read (it needs `prone.lvl`, and `GameExt.disable` turns it off), so ask after that `ReadDataFile` call.
- Number settings answer `true` when they are not 0.
- A section and key that are not in the INI answer `false` and log a warning.
- Every player has their own INI. In multiplayer, use it only for things that stay on your machine, such as hints or messages, never to choose what loads or how the game plays.

**Opting out (`GameExt.disable`)** - A mod that wants the extension's fixes and Lua API but *not* its gameplay-altering features can set `GameExt.disable = true`. Set it in your mission's `ScriptPreInit` or `ScriptInit`, but before the `ReadDataFile("ingame.lvl")` call, so it takes effect for that mission:

```lua
function ScriptPreInit()
    if GameExt then GameExt.disable = true end   -- e.g. suppress prone
end
```

Currently this gates the **Prone** feature (the only feature that modifies mod content, it grafts a pose into the soldier animation banks). It leaves bug-fix patches and the Lua API untouched. Future intrusive features will honor the same switch.

## Character & Weapon Queries

| Function | Description | Since |
|----------|-------------|-------|
| `GetCharacterWeapon(charIndex, channel)` | Returns the ODF name of the weapon currently held in the given channel (0 = primary, 1 = secondary). Returns nil if the slot is empty or the channel is anything else. | 1.0.0 |
| `SetCharacterWeapon(charIndex, odfName [, channel])` | Replaces the active weapon in a channel (0 = primary, 1 = secondary) with another already-loaded weapon ODF. Pass the full ODF name, exactly as the file is named; partial names are not matched. Builds a real Weapon through the engine's own factory and destroys the old one , ammo, animation stance, and aimer all come out correct. Singleplayer only; slots using `WeaponShareAmmo`/`WeaponShareEnergy` are refused, as are weapons the unit's animation bank has no animmap for (e.g. giving a jedi-bank unit a rifle). The old weapon is kept in that case. Works in first person. Melee-family weapons (sabers, saber throw) are untested and unsupported. Returns 1 on success, nil on failure. | 1.0.0 |
| `GetWeaponAmmo(charIndex [, channel])` | Returns four numbers: `curClip, numClips, maxClips, roundsPerClip` for the active weapon in the channel (default 0). Ammo is tracked in **clips**, with `curClip` being a fractional 0.0-1.0 of one loaded clip. | 1.0.0 |
| `SetWeaponAmmo(charIndex, curClip [, numClips [, channel]])` | Writes `curClip` (fractional 0.0-1.0) and optionally `numClips` (spare clips) on the active weapon. Pass nil for `numClips` to leave it untouched. | 1.0.0 |

## Spawn Menu

| Function | Description | Since |
|----------|-------------|-------|
| `RemoveUnitClass(team, className)` | Removes a unit class from a team's spawn menu at runtime. Compact-shifts the team's class arrays to preserve order. | 1.0.0 |

## World Objects

| Function | Description | Since |
|----------|-------------|-------|
| `SetInstanceProperty(name, property, value)` | Writes an `[InstanceProperties]` key on the world object of that name, the way the world layer would have at load time. `name` is the name the object was given in ZeroEditor. Returns how many objects were written, or nil if the name matched nothing. | 1.1.0 |

Works on any named world object. Vehicle spawners are the reason it exists: stock
`SetProperty` cannot reach them at all, so before this there was no way to change
one after the map loaded.

```lua
SetInstanceProperty("cp2_vspawn1", "ClassAllDEF", "cis_fly_droidfighter")
SetInstanceProperty("cp2_vspawn1", "SpawnTime", 15)
```

A spawner's vehicle carries the spawner's name. While both exist, the spawner is the
one written; use `SetProperty` for the vehicle.

A spawner takes the same keys its ODF does: `SpawnTime`, `DecayTime`, `ControlZone`,
`Team`, and the per-side class keys. Beyond the keys in the stock template,
`ClassAlliance`, `ClassEmpire`, `ClassRepublic`, `ClassCIS` and `ClassHistorical`
also work, and are the only way to set the vehicle for teams 3 through 7.

Things to know:

- The vehicle class you name has to already be loaded in the level. Naming one that
  is not leaves the spawner with nothing to spawn.
- A new class only takes effect once the vehicle already parked at the spawner is
  gone.
- `SpawnTime` applies from the next respawn onward, not to a countdown already
  running.
- `SpawnCount` is refused at runtime and logged. It resizes a memory pool that live
  vehicles are allocated out of, so it stays a load-time key.

In multiplayer, vehicle spawning only runs on the host, so call it there.

## World Bounds

| Function | Description | Since |
|----------|-------------|-------|
| `SetWorldKillBounds(horizontal, bottom, top, fallSpeed)` | Moves the invisible box outside which soldiers die. `horizontal` is the furthest a soldier can go from the map centre along X or Z, `bottom` and `top` are the lowest and highest height, `fallSpeed` is the fastest a soldier can fall. A nil argument keeps its current value. Returns true when it took effect. | 1.1.0 |
| `GetWorldKillBounds()` | Returns the four current values, or nil when BF2GameExt could not install it on this game version. | 1.1.0 |

Stock is `2500, -1000, 1000, 60`. A soldier past any of them dies on the spot,
which is what keeps a map inside a 5 km square, 2 km tall, whatever its terrain.
Dropped pickups below `bottom` are removed. `SetWorldExtents` does not move this box.

Vehicles and ordnance have hardcoded limits of their own. These follow your values
whenever yours are wider, and stay stock otherwise:

| Limit | Stock | Follows |
|-------|-------|---------|
| Flyers are destroyed below | -5000 | `bottom` |
| Hovers, walkers, droidekas, droids, mines, planted detpacks, deployed turrets and powerups are destroyed below | -500 | `bottom` |
| Ordnance disappears below | -2000 | `bottom` |
| Shots, grenades and missiles disappear without hitting anything outside | ±5000 on every axis | `horizontal`, `bottom`, `top` |

Vehicles have no top or side limit, so a flyer can keep going past the box, but
its shots vanish once they leave it.

```lua
function ScriptPostLoad()
    SetWorldKillBounds(10000, -4000, 6000, 300)
end
```

Here soldiers and shots can reach 10 km out and 6 km up, hovers, walkers and
detpacks survive down to -4000, and flyers still die at -5000 because `bottom` is
above that.

The values go back to stock when the next mission loads. With
`SoldierHeightCeiling=1` in the INI, `top` has no effect. In multiplayer the host
decides who died, so call it on the host.

## Event Callbacks

The engine fires `CharacterEnterVehicle` but never wired up the exit side.
`CharacterExitVehicle` fills that gap, and it is a real engine event rather than a
lookalike: the globals below are generated by the engine's own event manager, so
they take the same arguments, filter the same way and return the same kind of
handle as `OnCharacterDeath` and the rest of the stock `On*` family.

| Function | Description | Since |
|----------|-------------|-------|
| `OnCharacterExitVehicle(fn)` | Fires whenever a character exits a vehicle. | 1.1.0 |
| `OnCharacterExitVehicleName(fn, name)` | Only for characters whose entity name matches. | 1.1.0 |
| `OnCharacterExitVehicleTeam(fn, team)` | Only for characters on that team index. | 1.1.0 |
| `OnCharacterExitVehicleClass(fn, className)` | Only for characters of that ODF class. | 1.1.0 |
| `ReleaseCharacterExitVehicle(handle)` | Unregister a callback. | 1.0.0 |

```lua
local h = OnCharacterExitVehicle(
  function(charIndex, vehicle)
    print("unit " .. charIndex .. " got out")
  end
)

ReleaseCharacterExitVehicle(h)
h = nil
```

`fn` receives the character index (the same index every `GetCharacter*` function
takes) and the vehicle entity as light userdata. As with the stock `On*` events,
the filtered variants match on the *character*, not on the vehicle, and callbacks
only fire on the host in multiplayer.

## Combos

Reads and drives the combo of a melee unit (a lightsaber, or any weapon with a `.combo`
file), and reports its attacks landing. Steam only for now; on other builds none of
these exist, so check before using them (`if SetCharacterComboState then`).

| Function | Description | Since |
|----------|-------------|-------|
| `GetCharacterComboState(charIndex)` | Returns the current combo state's name and the name of the state before it, as written in the `.combo` file. A state whose name was never seen comes back as its hash, `"0x%08X"`. The second value is nil until the unit has changed state at least once. Returns nil when the unit has no melee weapon with a combo. | 1.2.0 |
| `SetCharacterComboState(charIndex, state)` | Puts the unit's combo into the named state, the way the engine forces IDLE when a saber is put away. This works for a state no transition leads to, so a script can own states the player can't reach. The change applies on the weapon's next update, later in this frame or in the next. Entering the current state restarts it. Returns true when queued, or nil if the unit has no combo or the combo has no such state. | 1.2.0 |
| `GetComboAttackHitId()` | Inside an `OnComboAttackHit` callback, the `AttackId` of the attack that hit. It is nil outside the callback, or for an attack without an `AttackId`. | 1.2.0 |

| Event | Description | Since |
|-------|-------------|-------|
| `OnComboStateEnter(fn)` | Fires each time a melee unit's combo enters a state: through a transition, a forced change, or the IDLE the engine forces on a weapon switch. `fn(charIndex, unit)` gets the character index and the unit as light userdata; call `GetCharacterComboState` for the state and the one before it. | 1.2.0 |
| `OnComboAttackHit(fn)` | Fires when a combo attack reaches a victim that did not deflect it, just before its damage. It fires once per victim per attack, the engine's own rule, so attacks sharing an `AttackId` count once. `fn(attacker, victim)` gets the attacker's character index and the victim as light userdata; call `GetComboAttackHitId` for the attack. | 1.2.0 |

Both events come with the usual `Name`, `Team` and `Class` filters and a `Release`, for
example `OnComboAttackHitClass(fn, "rnc_inf_rancor")` and
`ReleaseComboAttackHit(handle)`. The filters match on the character: the attacker for
`OnComboAttackHit`.

```lua
-- Tell a scripted move apart by its AttackId, then send the combo into a state
-- that only the script can enter.
OnComboAttackHitClass(
    function(attacker, victim)
        if GetComboAttackHitId() == "grab" then
            SetCharacterComboState(attacker, "HOLD_IDLE")
        end
    end,
    "rnc_inf_rancor")

OnComboStateEnterClass(
    function(charIndex, unit)
        local state, previous = GetCharacterComboState(charIndex)
        print(charIndex .. " went from " .. tostring(previous) .. " to " .. state)
    end,
    "rnc_inf_rancor")
```

Things to know:

- **Inside a callback, the hit is still being processed.** Changes to the combo itself
  wait for the weapon's next update, so a script can set a state from inside
  `OnComboAttackHit` safely.
- **The combo state is networked, but the callbacks run on the host only.** The
  host's forced state reaches clients like any other state, so call
  `SetCharacterComboState` on the host.
- **Names are recorded while the `.combo` file loads**, so they're known for every
  combo the level reads.

## Holding Characters

Lets one character carry another on a bone, the way a creature holds a soldier it has
grabbed. Steam only for now, like the combo functions above.

| Function | Description | Since |
|----------|-------------|-------|
| `AttachCharacterToBone(victim, holder, bone, animation [, x, y, z [, yaw, pitch, roll]])` | Holds `victim` on `holder`'s `bone`. `x, y, z` shift the victim along its own right, up and front axes (metres), and `yaw, pitch, roll` turn it about its own up, side and front axes through its root (degrees); both follow the victim, so `y` always moves it toward its head. Every frame the victim is moved there, plays `animation` full body, and can't move or fire. The victim's root, not its feet, sits on the point. `bone` follows the holder's animation on `IsAcklay` units, the only units the engine keeps an animated pose for. Otherwise, or with `bone` nil, the victim rides the holder's origin. Called again for a victim the same holder already holds, it moves the victim to the new bone and animation; with no offset given, the victim stays exactly where it is and follows the new bone from there (to hand a victim from a claw to the jaws, say). Returns true, or nil if either unit is missing or dead, the victim is in a vehicle or held by another unit, either one is already holding or held, or the animation isn't registered. | 1.2.0 |
| `DetachCharacter(victim [, vx, vy, vz [, "holder"]])` | Lets the victim go and stands it up. With a velocity it's thrown: the soldier's own push sets the velocity, and with more than 3 m/s upward it flails through the air the way an explosion knocks a soldier. The velocity is in world axes, or with `"holder"` in the holder's (x right, y up, z forward). Returns true, or nil if it wasn't held. | 1.2.0 |
| `GetCharacterHolder(victim)` | The character holding `victim`, or nil. | 1.2.0 |
| `GetAttachedCharacter(holder)` | The character `holder` is holding, or nil. | 1.2.0 |
| `GetObjectCharacter(object)` | The character whose unit `object` is, or nil. Use it on the victim `OnComboAttackHit` passes. | 1.2.0 |
| `KillCharacter(victim [, killer [, hide]])` | Kills `victim`, credited to `killer`: `OnCharacterDeath` gets the killer, and kills, points and hunt scores count. Stock `KillObject` credits nobody. A held victim is let go first. With `hide` true the body vanishes at once instead of falling, the way a gibbed soldier's does (for a victim that was eaten). Returns true, or nil if the victim is missing or already dead. | 1.2.0 |
| `GetCharacterDetachReason()` | Inside an `OnCharacterDetached` callback: `"script"`, `"killed"` (by `KillCharacter`), `"victim_died"`, `"holder_died"`, `"holder_gone"` or `"victim_gone"`. Nil outside it. | 1.2.0 |

| Event | Description | Since |
|-------|-------------|-------|
| `OnCharacterDetached(fn)` | Fires on every release, whether scripted or automatic. `fn(victim, holder)` gets the victim's character index and the holder's unit as light userdata. The unit is nil when the holder is gone. Comes with the `Name`/`Team`/`Class` filters, which match the victim, and `ReleaseCharacterDetached`. | 1.2.0 |

**The animation.** It has to be a custom soldier animation that some loaded ODF
registers, the way vehicles name the pose their pilot plays. A soldier ODF can register
one too: put `PilotAnimation = "thrown_flail"` in the holder's ODF. A name `X` plays each
bank's `<bank>_<weapon>_X` clip, so `"thrown_flail"` plays the stock
`human_rifle_thrown_flail` on troopers.

```lua
-- A creature grabs whoever its "grab" attack touches, and eats them on its next move.
OnComboAttackHitClass(
    function(attacker, victim)
        local held = GetObjectCharacter(victim)
        if held and GetComboAttackHitId() == "grab" and not GetAttachedCharacter(attacker) then
            if AttachCharacterToBone(held, attacker, "hp_weapons", "thrown_flail", 0, 0.4, 0, 180) then
                SetCharacterComboState(attacker, "HOLD_IDLE")
            end
        end
    end,
    "rnc_inf_rancor")

OnComboStateEnterClass(
    function(charIndex)
        if GetCharacterComboState(charIndex) == "DEVOUR_SWALLOW" then
            local held = GetAttachedCharacter(charIndex)
            if held then KillCharacter(held, charIndex, true) end   -- eaten: no body
        end
    end,
    "rnc_inf_rancor")
```

Things to know:

- **The victim lets go automatically.** It's released when it dies, when its holder
  dies, and when either unit is gone. A dead victim is left to the engine's own death
  handling.
- **The hand pose is the one last drawn.** The engine builds a creature's animated pose
  while drawing it, so the victim trails the hand by a frame. An `IsAcklay` holder that
  nobody can see keeps its last drawn pose.
- **Single player and host only.** Holding isn't networked: the victim is placed by the
  machine that called the function.

## Character Controls

Lets a script press a unit's buttons, the way a player would, to make an AI use moves it
never picks on its own. Steam only for now, like the functions above.

| Function | Description | Since |
|----------|-------------|-------|
| `SetCharacterButton(charIndex, button, action [, seconds])` | Drives one button of the unit, over whatever its AI or player presses. `button` is `"Fire"`, `"FireSecondary"`, `"Reload"`, `"Jump"`, `"Crouch"` or `"Sprint"`. `action` is `"press"` (one press), `"hold"` (down for `seconds`), `"block"` (kept up for `seconds`, so the AI's own presses don't get through) or `"release"` (ends the override now). `seconds` defaults to 0.5. A new call for the same button replaces the old one. Returns true, or nil if the unit is missing or the button or action is unknown. | 1.2.0 |
| `GetCharacterStance(charIndex)` | The unit's soldier state: `"stand"`, `"crouch"`, `"prone"`, `"sprint"`, `"jump"`, `"roll"`, `"jet_jump"`, `"jet_hover"`, `"fall"`, `"fly"`, `"tumble"`, `"bounce"`, `"fly_recover"`, `"tumble_recover"`, `"choke"`, `"dead"`, `"hero_flee"`, `"pilot"`, `"passenger"` or `"slide"`. Nil if the character has no unit. | 1.2.0 |
| `GetCharacterFacing(charIndex)` | The unit's forward direction, `x, y, z`. Nil if the character has no unit. | 1.2.0 |
| `GetCharacterPosition(charIndex)` | The unit's origin (its feet), `x, y, z`. Stock `GetWorldPosition` gives the collision centre instead. Nil if the character has no unit. | 1.2.0 |
| `CreateExplosion(class, x, y, z [, owner])` | Sets off an explosion class the level has loaded (an explosion ODF) at a point, with its damage, push, shake, effect and sound. Kills and damage are credited to the `owner` character. Use it to put a melee move's area effect where it lands: a combo's `PlayExplosion()` always goes off at the unit's feet. Returns true, or nil if the class isn't loaded. | 1.2.0 |
| `SetCharacterCameraMode(charIndex, mode [, ...])` | Sets a player's camera. `mode` is `"default"` (the engine's own: the player's first/third person choice), `"first"` (first person), `"third"` (third person), `"follow"` (stays where it is and turns to watch the unit: the engine's death camera), `"locked"` or `"orbit"`. `"locked", x, y, z [, yaw, pitch]` holds the camera at that point, looking that way (degrees; yaw 0 looks along +Z and 90 along +X, pitch up is positive); with no point, it stays wherever it is when the mode starts. `"orbit" [, distance]` is third person that circles the unit level with the world: the player's look input turns the camera round the unit instead of turning the unit, and the unit's own turning and tilting don't move it, so it stays steady while the unit is carried, thrown or spun. It keeps the unit's usual third-person framing, smoothing and wall checks; `distance` (metres) sets how far out it sits. For a unit held with `AttachCharacterToBone`, the camera passes through the holder (an `IsAcklay` holder is otherwise solid to cameras, as stock Acklays are). Every mode but `"first"` keeps the player in third person. The mode belongs to the unit and ends when it dies (the death camera takes over) or the player gets a new unit. Returns true, or nil if the character isn't a player, has no unit, or the mode is unknown. | 1.2.0 |
| `GetCharacterCameraMode(charIndex)` | The player's camera mode, as `SetCharacterCameraMode` names it (`"default"` when none is set). Nil if the character isn't a player or has no unit. | 1.2.0 |
| `SetCharacterCameraTrack(charIndex [, track])` | Shorthand for the `"follow"` camera mode: with `track` true (the default) the camera stops where it is and turns to follow the unit, the engine's death camera, as props with `TrackDeathOnAttach` use. With `track` false the normal chase camera comes back (`"default"`). Returns true, or nil if the character isn't a player or has no unit. | 1.2.0 |
| `SetCharacterHitReactions(charIndex, enabled)` | With `enabled` false, the unit stops playing its hit flinch, the one-second upper-body jolt every hit starts. Damage, the HUD's hit marker and the direction of its death animation are unchanged. Useful while one unit holds another, where the holder's flinch shakes the held one. The setting belongs to the current unit and ends when it dies; `true` turns the flinch back on. Returns true, or nil if the character has no unit (or is dead, when turning it off). | 1.2.0 |
| `GetCharacterEnergy(charIndex)` | The unit's energy bar, the stamina that sprinting, jumping, rolling and combo `EnergyCost`s spend: `energy, max, exhausted`. `max` is the ODF's `EnergyBar`. `exhausted` is true after the bar has run dry, until it refills to the ODF's `EnergyMinSprint`; sprinting and costly moves are refused until then. Nil if the character has no unit. Steam and GOG. | 1.2.0 |
| `SetCharacterEnergy(charIndex, value)` | Sets the unit's energy, by the engine's own rules: it never goes over `max`; below zero the bar runs dry (and stops at the lowest the unit's costs can take it); at or over `EnergyMinSprint` an exhausted bar recovers. Returns the new energy, or nil if the character has no unit. Steam and GOG. | 1.2.0 |
| `AddCharacterEnergy(charIndex, amount)` | Adds to the unit's energy (a negative `amount` spends it), with the same rules as `SetCharacterEnergy`. Returns the new energy, or nil if the character has no unit. Steam and GOG. | 1.2.0 |

```lua
-- An AI creature charges: hold Sprint, then press Fire once it is actually sprinting
-- (a combo transition on Posture("Sprint") + Fire).
SetCharacterButton(rancor, "Sprint", "hold", 1.0)
-- ... a few timer ticks later:
if GetCharacterStance(rancor) == "sprint" then
    SetCharacterButton(rancor, "Fire", "press")
end
```

Things to know:

- **Presses read as real ones.** The override runs the engine's own button logic, so
  holds, taps and presses behave as they do for a player: a combo's `Button("Fire",
  "Press")` sees one press, and Sprint needs the unit running forward like anyone else.
- **It applies before the unit's update**, after its AI or player has written the frame's
  buttons, so it wins for the frames it lasts and then hands the button back.
- **Host only.** Use it on AI units, which only exist on the host. The camera modes act on
  the machine they run on, so in multiplayer only the host's own player is affected.
- **Camera modes end on death.** A player who dies goes to the death camera as usual, and
  their next unit starts on the default camera; only a player who survives needs `"default"`
  set back.
- **Orbit takes the look input.** While orbiting, mouse look turns the camera, at the unit's
  `MaxTurnSpeed`, and the unit itself doesn't turn; it still moves and fires along its own
  facing. Orbit uses the unit's standing third-person settings (`TrackCenter`,
  `TrackOffset`) whatever its stance.
- **Soldiers only.** In a vehicle the camera is the vehicle's; the mode applies again once the
  player is back on foot.

```lua
-- A held player watches from a steady orbit instead of riding the creature's hand.
SetCharacterCameraMode(victim, "orbit", 6.0)
-- ... let go:
SetCharacterCameraMode(victim, "default")
-- A cut-scene shot from a fixed point, looking north-east and slightly down:
SetCharacterCameraMode(player, "locked", 120, 15, -40, 45, -10)
```

## Objects and Launches

Lets a script find what is around a point, hurt it with kill credit, knock soldiers about,
and throw a character so it flails and reports what it hits. Objects are the same light
userdata stock functions take (`GetCharacterUnit`, `GetEntityClass`, `GetObjectHealth` and
so on). Steam only for now, and host only.

| Function | Description | Since |
|----------|-------------|-------|
| `GetObjectsInRange(x, y, z, radius [, max])` | A list of the soldiers, vehicles, buildings and props whose collision reaches into the sphere, as explosions find their targets. `max` defaults to 32 (at most 128). Returns a table, empty when nothing is there. | 1.2.0 |
| `DamageObject(object, amount [, owner])` | Damages any object through the engine's own damage path (shields first, then health), credited to the `owner` character: a kill counts for them, as with weapons. Returns true, or nil for a bad object. | 1.2.0 |
| `PushObject(object, vx, vy, vz)` | Adds a velocity to a soldier the way an explosion's push does. Fast enough and it flies or tumbles, by the engine's own rules. Soldiers already flying or tumbling take it too; units with Acklay data (`IsAcklay`) and non-soldiers ignore it. Returns true, or nil for a bad object. | 1.2.0 |
| `GetCharacterAim(charIndex)` | The direction the unit is aiming, `x, y, z`, up and down included (`GetCharacterFacing` is the body's, which stays level). Nil if the character has no unit. | 1.2.0 |
| `LaunchCharacter(charIndex, vx, vy, vz [, thrower])` | Sets the soldier's velocity and puts it in its flailing state whatever the direction, even flat or straight down, where a push alone would make it tumble along the ground. It then follows the flight until the unit comes down: see the two events below. Hits on the `thrower` character are never reported. Returns true, or nil if the unit is missing, dead or held (`DetachCharacter` it first). | 1.2.0 |
| `OnCharacterImpact(fn)` | Fires once for each object a launched character runs into in the air. `fn(charIndex, object)` gets the launched character and what it hit, or nil for geometry that is not an object (at most once per flight). Comes with the `Name`/`Team`/`Class` filters, which match the launched character, and `ReleaseCharacterImpact`. | 1.2.0 |
| `OnCharacterLanded(fn)` | Fires when a launched character comes down, alive or dead. `fn(charIndex)`. Same filters, and `ReleaseCharacterLanded`. | 1.2.0 |
| `GetCharacterImpactInfo()` | Inside those two callbacks: `x, y, z, speed`, where the character was and how fast it was going (m/s). Nil outside them. | 1.2.0 |

```lua
-- Throw a held victim where the thrower aims, then hurt everything around where it lands.
DetachCharacter(victim)
local ax, ay, az = GetCharacterAim(thrower)
LaunchCharacter(victim, ax * 16, ay * 16, az * 16, thrower)

OnCharacterLanded(function(character)
    local x, y, z = GetCharacterImpactInfo()
    for _, object in ipairs(GetObjectsInRange(x, y, z, 4)) do
        if object ~= GetCharacterUnit(character) then
            DamageObject(object, 200, thrower)
        end
    end
end)
```

Things to know:

- **No wall check.** `GetObjectsInRange` returns what is in the sphere, walls or not;
  explosions also skip targets behind static geometry.
- **Big objects reach in.** A building is returned when its collision reaches the sphere,
  so its centre (`GetWorldPosition`) can be well outside the radius.
- **A flight ends** when the character lands, after 8 seconds, or on the next
  `LaunchCharacter` for it. A character killed in the air still reports its landing, when
  the body stops falling.
- **Impacts are reported after the unit's update**, not inside the collision pass, so a
  callback can damage, kill or launch freely.

## Loading Screen

| Function | Description | Since |
|----------|-------------|-------|
| `SetLoadDisplayLevel(path)` | Redirects the loading screen to a custom load lvl. Call from script root or ScriptPreInit. | 1.0.0 |

`SetLoadDisplayLevel` resolves its path the same way `ReadDataFile` does, minus
the sublevel suffix. The trailing `.lvl` is optional.

| Form | Resolves to |
|------|-------------|
| `SetLoadDisplayLevel("LOAD\\load.lvl")` | `data\_lvl_pc\LOAD\load.lvl` |
| `SetLoadDisplayLevel("dc:LOAD\\load.lvl")` | `<addon dir>\Data\_lvl_pc\LOAD\load.lvl`, e.g. `addon\VTR\Data\_lvl_pc\LOAD\load.lvl` |
| `SetLoadDisplayLevel("..\\..\\addon\\VTR\\data\\_LVL_PC\\LOAD\\load")` | raw path relative to `data\_lvl_pc\` (the original form, still supported) |

## In-Game Movies

Stock `ScriptCB_PlayInGameMovie(file, segment)` ignores `file` argument. Here it works,
and also takes the `dc:` addon prefix.

| Form | Resolves to |
|------|-------------|
| `ScriptCB_PlayInGameMovie("ingame.mvs", "hotmon01")` | stock ingame.mvs
| `ScriptCB_PlayInGameMovie("mymovie.mvs", "seg")` | `data\_lvl_pc\Movies\mymovie.mvs` |
| `ScriptCB_PlayInGameMovie("dc:mymovie.mvs", "seg")` | `<addon dir>\Data\_lvl_pc\Movies\mymovie.mvs` |

A bare name that is missing from the base game but present in the active addon
resolves to the addon copy on its own, so `dc:` is only needed when both exist.

Every call is logged to `BF2GameExt.log` with the file it actually opened. If the
movie will not play, that line names the exact path that was tried and why it
failed. The engine's own `Unable to open movie file` warning quotes the name your
script passed, not the path it looked in, so it cannot tell you that on its own.

## Match Info

| Function | Description | Since |
|----------|-------------|-------|
| `GetMissionName()` | Returns the mission-script name the match was launched from, e.g. `"cor1c_con"`. Returns nil in the shell. | 1.1.0 |

The name is set before `ScriptPreInit` runs and does not change for the rest of
the match, so a script can branch on its own map or mode without having the name
hardcoded into it. Stock Lua only offers `GetWorldFilename()`, which returns the
world file, not the script and only after the world has been loaded.

```lua
local mission = GetMissionName()          -- "cor1l_con"
local mode    = string.sub(mission, -4)   -- "_con"
```

It returns nil in the shell. The engine never clears the name when a match ends,
so the raw value would keep naming the last map played; BF2GameExt tracks whether
a mission is actually live and reports nil when one is not.

## Galactic Conquest

| Function | Description | Since |
|----------|-------------|-------|
| `GetMetagameSaveSize()` | Returns two numbers: the compressed size in bytes of the Galactic Conquest state last saved with `ScriptCB_SaveMetagameState` or loaded with `ScriptCB_LoadMetagameState`, and the most a save can hold (16384). | 1.1.0 |

A state of up to 512 bytes is saved as a stock `.gc` file that also loads without
BF2GameExt. A bigger state needs BF2GameExt to load. One that does not fit in
16384 bytes is not saved: the previous state is kept and the log says why, so the
size reported stays the previous one.

```lua
ScriptCB_SaveMetagameState(state)
if GetMetagameSaveSize then
    local used, limit = GetMetagameSaveSize()
    print("GC save uses " .. used .. " of " .. limit .. " bytes")
end
```

## Rendering

| Function | Description | Since |
|----------|-------------|-------|
| `SetFogEnable(enable)` | Toggles the D3D fog render state. Takes `1`/`0` or `true`/`false`. | 1.0.0 |
| `SetFogRange(start, end)` | Sets near/far fog distances. | 1.0.0 |

## HTTP

Make HTTP requests directly from Lua. Useful for telemetry, live configuration, or external API integration in either singleplayer or multiplayer missions.

The synchronous calls pause the game until the server answers. A request gives up and returns nil when the server does not connect or respond within 5 seconds.

| Function | Description | Since |
|----------|-------------|-------|
| `HttpGet(url)` | Synchronous GET. Returns response body as a string, or nil on failure. | 1.0.0 |
| `HttpPut(url, body)` | Synchronous PUT. Returns response body. | 1.0.0 |
| `HttpPost(url, body)` | Synchronous POST. Returns response body. | 1.0.0 |
| `HttpGetAsync(url)` | Fire-and-forget GET on a background thread. | 1.0.0 |
| `HttpPutAsync(url, body)` | Fire-and-forget PUT. | 1.0.0 |
| `HttpPostAsync(url, body)` | Fire-and-forget POST. | 1.0.0 |
