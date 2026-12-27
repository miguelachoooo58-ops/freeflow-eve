#pragma once

#include <array>
#include <cstdint>

namespace TPC
{
	// Everything a player can change. Names, limits and INI keys are listed once, in Config.cpp.
	struct Settings
	{
		bool enabled{ true };
		bool allowUnverifiedGameVersion{ false };  // INI only

		// One switch per page of the menu. Off: everything on that page keeps still and the game, or another mod, does it its own way (see Effective).
		// Damage and killmoves have theirs below.
		bool packsEnabled{ true };
		bool staminaEnabled{ true };
		bool impactEnabled{ true };
		bool defenseEnabled{ true };
		bool enemiesEnabled{ true };
		bool targetingEnabled{ true };
		bool dodgeEnabled{ true };

		// Input. Key codes as in SKSE: keyboard 0..255, mouse 256.., gamepad 266... Attack, block, sprint and movement are whatever the game's controls say.
		float inputBufferSec{ 0.320f };
		int   dodgeKey{ 0 };        // 0: tap the sprint button
		int   powerAttackKey{ 0 };  // 0: none, power attacks by holding attack
		int   skillKey{ 0 };        // 0: none; the special attacks of packs (MCO weapon arts, BFCO combination and special attacks)
		int   blockKey{ 0 };        // 0: the game's block control
		float sprintHoldThresholdSec{ 0.175f };
		float heavyHoldSec{ 0.20f };  // hold attack this long for a heavy
		int   holdAttack{ 0 };        // holding attack: 0 a heavy, 1 light attacks one after the other, 2 nothing more than the press

		// Facing and targeting
		bool  softLockEnabled{ true };
		float softLockRange{ 450.0f };
		float softLockAcquireAngleDeg{ 70.0f };
		float softLockReleaseAngleDeg{ 85.0f };
		float softLockTurnSpeedMult{ 2.5f };
		float softLockCounterHoldSec{ 1.50f };
		float animationSmoothing{ 1.50f };  // blends between moves, for every body; 1 = the plain blend
		float flankAngleDeg{ 60.0f };  // how far around the target a sideways light attack travels; heavies go a third further; 0 = straight in
		float lungeStrength{ 1.00f };  // how much of the way an attack makes up when the target stands too far for it; 0 = only the animation's own steps

		// Attacks
		float playerWindupSpeed{ 1.00f };
		float enemyWindupSpeed{ 1.00f };
		bool  weaponSpeedMultEnabled{ true };  // perks, enchantments and potions (WeaponSpeedMult) change the swing
		bool  jumpAttacksEnabled{ true };      // attack in the air; off: the game's own handling
		float meleeLethalityMult{ 1.00f };

		bool  multiHit{ true };          // every HitFrame mark of the player's clip is a blow of its own
		bool  attackVoiceEvent{ true };  // send weaponSwing on the player's attacks, for voice mods
		bool  keepAnimatorTiming{ false };     // moves from packs play as they were made: wind-up, recovery and ways are not fitted

		// The player's stamina
		float staminaAttackCost{ 1.00f };
		float staminaDodgeCost{ 1.00f };
		float staminaBlockCost{ 1.00f };
		float staminaRecovery{ 1.50f };  // of Skyrim's rate outside of fights, also during one

		// Parry, dodge, counter
		bool  parryEnabled{ true };
		float perfectParrySec{ 0.12f };  // the blow lands within this time after the guard goes up: perfect parry
		float normalParrySec{ 0.35f };   // ... within this time: normal parry; not longer than the perfect one = none
		float parryCooldownSec{ 0.40f };  // for this long after a short guard that met nothing the next one parries less; 0 = off
		int   parrySpam{ 0 };             // what it loses then: 0 the perfect parry, after more wasted guards every one, 1 only the perfect one, 2 every one
		float perfectDodgeWindowSec{ 0.135f };
		float counterWindowSec{ 1.00f };
		float counterDamageMult{ 2.15f };
		float slowMoScale{ 0.15f };  // for perfect parries and perfect dodges
		float slowMoSec{ 0.85f };    // in real time
		float slowMoHush{ 0.70f };      // how much of every sound but the weapons goes
		float slowMoVignette{ 0.55f };  // darkness of the corners
		float repelRadius{ 340.0f };  // perfect parries and killmoves drive others back this far; 0 = off
		bool  unblockableHeavyEnemies{ true };
		bool  perilousWarningEnabled{ true };

		bool  ownBlocks{ true };  // a block that is no parry follows our rules; off: the blow goes to the game, which takes its share off

		// Arrows and spells against a raised guard: 0 off, 1 a perfect parry, 2 any parry, 3 whenever the guard is up
		int   blockProjectiles{ 3 };
		int   blockSpells{ 2 };
		int   spellBlockCost{ 0 };  // 0 magicka, 1 stamina

		// Impact
		bool  hitstopEnabled{ true };
		float killHitstopSec{ 0.085f };
		float parrySparkScale{ 0.45f };
		bool  shockwaveVfxEnabled{ true };
		float shockwaveScale{ 0.75f };
		float combatSoundVolume{ 1.00f };  // everything this plugin plays itself
		float dodgeSoundVolume{ 1.00f };   // of that

		// Posture and damage
		bool  postureEnabled{ true };
		bool  activeNpcGuardEnabled{ true };
		float basePosturePool{ 100.0f };
		float bossPostureMult{ 2.00f };
		float postureRegenDelaySec{ 2.60f };
		float postureRegenPctPerSec{ 0.18f };
		float perfectParryPostureDmg{ 68.0f };
		float normalParryPostureDmg{ 32.0f };
		float powerAttackPostureMult{ 2.55f };
		float guardBrokenWindowSec{ 2.20f };
		int   staggerRules{ 0 };       // who decides whom a blow staggers: 0 another poise mod if there is one, 1 this mod, 2 another mod or the game
		float enemyPoiseSec{ 1.30f };  // after a light stagger, light hits only make the enemy flinch for this long
		bool  lethalityEnabled{ true };  // our damage rules; off: a blow does what the game and other mods say
		float lightDamageMult{ 0.80f };   // lights come faster than Skyrim's swings, so each one is worth less
		float heavyDamageMult{ 1.00f };
		float brokenMultRegular{ 2.40f };
		float brokenMultBoss{ 1.65f };
		float counterMultBoss{ 1.45f };
		bool  antiSpongeFloorRegular{ true };
		int   antiSpongeHits{ 7 };         // light hits that kill a regular enemy, whatever his health
		float antiSpongeBossMult{ 4.00f };  // a boss lasts this many times longer

		// Groups
		bool  threatDirectorEnabled{ true };
		int   maxActiveStrikers{ 1 };
		float minImpactSpacingSec{ 0.560f };
		float proactiveAttackGapSec{ 0.85f };
		float perfectParryYieldSec{ 0.550f };
		float innerRingUnits{ 245.0f };
		float directorRangeUnits{ 1200.0f };
		float pursuitStrength{ 1.0f };
		bool  enemyCombosEnabled{ true };
		int   enemyMaxComboHits{ 4 };
		bool  rangedVolleyEnabled{ true };
		float rangedVolleyIntervalSec{ 8.0f };
		float rangedSoloIntervalMult{ 0.60f };
		bool  rangedWarningCueEnabled{ true };
		float rangedWarningLeadSec{ 0.70f };
		bool  volleyDuckEnabled{ true };

		// Killmoves
		bool  killmovesEnabled{ true };  // off: leave killmoves to the game or to other mods
		float killmoveChance{ 0.55f };   // while other enemies are still fighting (last enemy: always)
		bool  killZoomEnabled{ true };
		float killZoomAmount{ 0.60f };  // share of the way from the camera to the fight
		float killZoomInSec{ 0.65f };
		float killZoomOutSec{ 0.65f };
		float killmoveCrowdRingUnits{ 255.0f };
		float killmoveRushMax{ 1.50f };  // how fast a killmove's own wind-up may run; 1 = authored speed

		// Camera
		bool  dynamicCameraEnabled{ false };
		float camCrowdMaxZoomOffset{ 0.58f };
		bool  creatureCameraFramingEnabled{ true };
		float creatureMaxZoomBonus{ 0.30f };

		// Bows, crossbows, staves and aimed harmful spells in third person
		bool  aimAssistEnabled{ true };
		bool  aimSpellsEnabled{ true };
		bool  aimMarkerEnabled{ true };
		float aimRange{ 3500.0f };
		float aimSteerDegPerSec{ 60.0f };  // how sharply shots bend in flight; 0 = shots, bolts and beams go where the game sends them

		// Per Sovereign::WeaponClassId (1..7) and Sovereign::Movesets::Body (8..11: quick dodge, roll, blocked hits, hit reactions):
		// 0 Skyrim's own, 1 by the installed packs' own conditions, else the number of a moveset
		std::array<std::uint32_t, 12> movesets{ 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1 };
		bool                          enemyMovesets{ true };  // enemies: by the packs' conditions, else Skyrim's own
		bool                          softLockCountsAsLock{ true };  // packs that ask for True Directional Movement's target lock get their answer from our soft lock too
		bool                          followPackRules{ true };  // every swing plays the attack the packs' rules pick for it, instead of our choice from the moveset
	};

	const Settings& GetSettings();         // what holds right now: the player's settings, with everything off that a page switch turns off
	Settings&       GetMutableSettings();  // the player's settings themselves, for the menu and the file
	void            RefreshSettings();     // once per frame: what has been changed in the menu holds from here on
	void            LoadSettings();
	bool            SaveSettings();
	void            ResetDefaults();
}
