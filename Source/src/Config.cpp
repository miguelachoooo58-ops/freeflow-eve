#include "Config.h"

#include <Windows.h>

namespace TPC
{
	namespace
	{
		Settings g_settings;
		Settings g_effective;  // g_settings after the page switches

		// What a page switch turns off. Everything else reads the result, so there is no place that could forget to ask for the switch.
		Settings Effective(Settings s)
		{
			if (!s.packsEnabled) {
				s.movesets.fill(0);
				s.enemyMovesets = s.followPackRules = false;
			}
			if (!s.staminaEnabled) s.staminaAttackCost = s.staminaDodgeCost = s.staminaBlockCost = s.staminaRecovery = 0.0f;
			if (!s.impactEnabled) {
				s.hitstopEnabled = s.shockwaveVfxEnabled = false;
				s.slowMoScale = 1.0f;
				s.slowMoHush = s.slowMoVignette = 0.0f;
			}
			if (!s.defenseEnabled) {
				s.parryEnabled = s.postureEnabled = false;
				s.repelRadius = 0.0f;
				s.staggerRules = 2;
				s.blockProjectiles = s.blockSpells = 0;
			}
			if (!s.enemiesEnabled) {
				s.threatDirectorEnabled = s.enemyCombosEnabled = s.activeNpcGuardEnabled = s.rangedVolleyEnabled = s.volleyDuckEnabled = false;
				s.unblockableHeavyEnemies = s.perilousWarningEnabled = s.rangedWarningCueEnabled = s.creatureCameraFramingEnabled = false;
				s.pursuitStrength = 0.0f;
			}
			if (!s.targetingEnabled) {
				s.softLockEnabled = s.aimAssistEnabled = s.dynamicCameraEnabled = false;
				s.flankAngleDeg = s.lungeStrength = 0.0f;
			}
			return s;
		}

		// Section, key, field, limits: read, written and clamped from this one list
		template <class S, class F>
		void ForEach(S& s, F&& f)
		{
			f(L"General", L"bEnabled", s.enabled);
			f(L"General", L"bAllowUnverifiedGameVersion", s.allowUnverifiedGameVersion);

			f(L"Pages", L"bMovesets", s.packsEnabled);
			f(L"Pages", L"bStamina", s.staminaEnabled);
			f(L"Pages", L"bImpact", s.impactEnabled);
			f(L"Pages", L"bDefense", s.defenseEnabled);
			f(L"Pages", L"bEnemies", s.enemiesEnabled);
			f(L"Pages", L"bTargeting", s.targetingEnabled);
			f(L"Pages", L"bDodge", s.dodgeEnabled);

			f(L"Input", L"fInputBufferSec", s.inputBufferSec, 0.10f, 0.60f);
			f(L"Input", L"iDodgeKey", s.dodgeKey, 0, 281);
			f(L"Input", L"iPowerAttackKey", s.powerAttackKey, 0, 281);
			f(L"Input", L"iSkillKey", s.skillKey, 0, 281);
			f(L"Input", L"iBlockKey", s.blockKey, 0, 281);
			f(L"Input", L"fSprintHoldSec", s.sprintHoldThresholdSec, 0.16f, 0.30f);
			f(L"Sovereign", L"fHeavyHoldSec", s.heavyHoldSec, 0.12f, 0.40f);
			f(L"Input", L"iHoldAttack", s.holdAttack, 0, 2);

			f(L"Motion", L"bSoftLockEnabled", s.softLockEnabled);
			f(L"Motion", L"fSoftLockRange", s.softLockRange, 200.0f, 1000.0f);
			f(L"Motion", L"fSoftLockAcquireAngleDeg", s.softLockAcquireAngleDeg, 20.0f, 150.0f);
			f(L"Motion", L"fSoftLockReleaseAngleDeg", s.softLockReleaseAngleDeg, 35.0f, 180.0f);
			f(L"Motion", L"fSoftLockTurnSpeedMult", s.softLockTurnSpeedMult, 1.8f, 6.0f);
			f(L"Motion", L"fSoftLockCounterHoldSec", s.softLockCounterHoldSec, 0.3f, 3.5f);
			f(L"Motion", L"fAnimationSmoothing", s.animationSmoothing, 0.50f, 2.00f);
			f(L"Sovereign", L"fFlankAngle", s.flankAngleDeg, 0.0f, 60.0f);
			f(L"Motion", L"fLunge", s.lungeStrength, 0.0f, 1.0f);

			f(L"Rhythm", L"fPlayerWindupSpeed", s.playerWindupSpeed, 0.50f, 1.35f);
			f(L"Rhythm", L"fEnemyWindupSpeed", s.enemyWindupSpeed, 0.55f, 1.15f);
			f(L"Sovereign", L"bWeaponSpeedMult", s.weaponSpeedMultEnabled);
			f(L"Sovereign", L"bJumpAttacks", s.jumpAttacksEnabled);
			f(L"Defense", L"fMeleeLethalityMult", s.meleeLethalityMult, 0.25f, 3.00f);

			f(L"Stamina", L"fAttackCost", s.staminaAttackCost, 0.0f, 3.0f);

			f(L"Stamina", L"fDodgeCost", s.staminaDodgeCost, 0.0f, 3.0f);

			f(L"Stamina", L"fBlockCost", s.staminaBlockCost, 0.0f, 3.0f);

			f(L"Stamina", L"fRecovery", s.staminaRecovery, 0.0f, 5.0f);

			f(L"Defense", L"bParryEnabled", s.parryEnabled);
			f(L"Sovereign", L"fPerfectParrySec", s.perfectParrySec, 0.05f, 0.40f);
			f(L"Sovereign", L"fNormalParrySec", s.normalParrySec, 0.05f, 0.80f);
			f(L"Sovereign", L"fParryCooldownSec", s.parryCooldownSec, 0.0f, 1.50f);
			f(L"Sovereign", L"iParrySpam", s.parrySpam, 0, 2);
			f(L"Defense", L"fPerfectDodgeWindowSec", s.perfectDodgeWindowSec, 0.05f, 0.40f);
			f(L"Defense", L"fCounterWindowSec", s.counterWindowSec, 0.30f, 2.00f);
			f(L"Defense", L"fCounterDamageMult", s.counterDamageMult, 1.00f, 4.00f);
			f(L"Defense", L"fSlowMoScale", s.slowMoScale, 0.15f, 1.00f);
			f(L"Defense", L"fSlowMoSec", s.slowMoSec, 0.10f, 2.00f);
			f(L"Defense", L"fSlowMoHush", s.slowMoHush, 0.0f, 1.0f);
			f(L"Defense", L"fSlowMoVignette", s.slowMoVignette, 0.0f, 1.0f);
			f(L"Sovereign", L"fRepelRadius", s.repelRadius, 0.0f, 600.0f);
			f(L"Defense", L"bOwnBlocks", s.ownBlocks);
			f(L"Defense", L"iBlockProjectiles", s.blockProjectiles, 0, 3);
			f(L"Defense", L"iBlockSpells", s.blockSpells, 0, 3);
			f(L"Defense", L"iSpellBlockCost", s.spellBlockCost, 0, 1);
			f(L"Defense", L"bUnblockableHeavyEnemies", s.unblockableHeavyEnemies);
			f(L"Creatures", L"bPerilousWarningEnabled", s.perilousWarningEnabled);

			f(L"Rhythm", L"bHitstopEnabled", s.hitstopEnabled);
			f(L"Rhythm", L"fKillHitstopSec", s.killHitstopSec, 0.0f, 0.20f);
			f(L"Defense", L"fParrySparkScale", s.parrySparkScale, 0.30f, 2.00f);
			f(L"Defense", L"bShockwaveVfxEnabled", s.shockwaveVfxEnabled);
			f(L"Defense", L"fShockwaveScale", s.shockwaveScale, 0.30f, 2.00f);
			f(L"Sovereign", L"fCombatSoundVolume", s.combatSoundVolume, 0.0f, 1.0f);
			f(L"Sovereign", L"fDodgeSoundVolume", s.dodgeSoundVolume, 0.0f, 1.0f);

			f(L"Posture", L"bPostureEnabled", s.postureEnabled);
			f(L"Posture", L"bActiveNpcGuardEnabled", s.activeNpcGuardEnabled);
			f(L"Posture", L"fBasePosturePool", s.basePosturePool, 10.0f, 1000.0f);
			f(L"Posture", L"fBossPosture", s.bossPostureMult, 1.0f, 4.0f);
			f(L"Posture", L"fPostureRegenDelaySec", s.postureRegenDelaySec, 0.0f, 10.0f);
			f(L"Posture", L"fPostureRegenPctPerSec", s.postureRegenPctPerSec, 0.0f, 1.0f);
			f(L"Posture", L"fPerfectParryPostureDmg", s.perfectParryPostureDmg, 0.0f, 500.0f);
			f(L"Posture", L"fNormalParryPostureDmg", s.normalParryPostureDmg, 0.0f, 500.0f);
			f(L"Posture", L"fPowerAttackPostureMult", s.powerAttackPostureMult, 1.0f, 10.0f);
			f(L"Posture", L"fGuardBrokenWindowSec", s.guardBrokenWindowSec, 1.20f, 2.40f);
			f(L"Defense", L"iStaggerRules", s.staggerRules, 0, 2);
			f(L"Defense", L"fEnemyPoiseSec", s.enemyPoiseSec, 0.0f, 4.0f);
			f(L"Lethality", L"bLethalityEnabled", s.lethalityEnabled);
			f(L"Lethality", L"fLightDamage", s.lightDamageMult, 0.25f, 2.00f);
			f(L"Lethality", L"fHeavyDamage", s.heavyDamageMult, 0.25f, 2.00f);
			f(L"Lethality", L"fBrokenMultRegular", s.brokenMultRegular, 1.0f, 4.0f);
			f(L"Lethality", L"fBossBonusDamage", s.brokenMultBoss, 1.0f, 4.0f);
			f(L"Lethality", L"fBossCounterDamage", s.counterMultBoss, 1.0f, 4.0f);
			f(L"Lethality", L"bAntiSpongeFloorRegular", s.antiSpongeFloorRegular);
			f(L"Lethality", L"iMostLightHits", s.antiSpongeHits, 2, 20);
			f(L"Lethality", L"fBossesLast", s.antiSpongeBossMult, 1.0f, 6.0f);

			f(L"ThreatDirector", L"bEnabled", s.threatDirectorEnabled);
			f(L"ThreatDirector", L"iMaxActiveStrikers", s.maxActiveStrikers, 1, 3);
			f(L"ThreatDirector", L"fMinImpactSpacingSec", s.minImpactSpacingSec, 0.35f, 2.00f);
			f(L"ThreatDirector", L"fProactiveAttackGapSec", s.proactiveAttackGapSec, 0.30f, 5.00f);
			f(L"ThreatDirector", L"fPerfectParryYieldSec", s.perfectParryYieldSec, 0.0f, 3.0f);
			f(L"ThreatDirector", L"fInnerRingUnits", s.innerRingUnits, 200.0f, 500.0f);
			f(L"ThreatDirector", L"fRangeUnits", s.directorRangeUnits, 600.0f, 2500.0f);
			f(L"ThreatDirector", L"fPursuit", s.pursuitStrength, 0.0f, 1.5f);
			f(L"ThreatDirector", L"bEnemyCombosEnabled", s.enemyCombosEnabled);
			f(L"ThreatDirector", L"iEnemyMaxComboHits", s.enemyMaxComboHits, 1, 4);
			f(L"ThreatDirector", L"bRangedVolleyEnabled", s.rangedVolleyEnabled);
			f(L"ThreatDirector", L"fRangedVolleyIntervalSec", s.rangedVolleyIntervalSec, 3.0f, 18.0f);
			f(L"ThreatDirector", L"fRangedSoloIntervalMult", s.rangedSoloIntervalMult, 0.35f, 1.00f);
			f(L"ThreatDirector", L"bRangedWarningCueEnabled", s.rangedWarningCueEnabled);
			f(L"ThreatDirector", L"fRangedWarningLeadSec", s.rangedWarningLeadSec, 0.30f, 1.25f);
			f(L"Sovereign", L"bVolleyDuck", s.volleyDuckEnabled);

			f(L"Sovereign", L"bKillmoves", s.killmovesEnabled);
			f(L"Defense", L"fKillmoveChance", s.killmoveChance, 0.0f, 1.0f);
			f(L"Sovereign", L"bKillZoom", s.killZoomEnabled);
			f(L"Sovereign", L"fKillZoomAmount", s.killZoomAmount, 0.10f, 0.85f);
			f(L"Sovereign", L"fKillZoomInSec", s.killZoomInSec, 0.05f, 1.50f);
			f(L"Sovereign", L"fKillZoomOutSec", s.killZoomOutSec, 0.05f, 1.50f);
			f(L"ThreatDirector", L"fKillmoveCrowdRingUnits", s.killmoveCrowdRingUnits, 240.0f, 360.0f);
			f(L"Sovereign", L"fKillmoveRushMax", s.killmoveRushMax, 1.0f, 3.5f);

			f(L"Camera", L"bDynamicCameraEnabled", s.dynamicCameraEnabled);
			f(L"Camera", L"fCrowdMaxZoomOffset", s.camCrowdMaxZoomOffset, 0.0f, 1.0f);
			f(L"Creatures", L"bCreatureCameraFramingEnabled", s.creatureCameraFramingEnabled);
			f(L"Creatures", L"fCreatureMaxZoomBonus", s.creatureMaxZoomBonus, 0.0f, 0.55f);

			f(L"Aim", L"bAimAssist", s.aimAssistEnabled);
			f(L"Aim", L"bSpells", s.aimSpellsEnabled);
			f(L"Aim", L"bMarker", s.aimMarkerEnabled);
			f(L"Aim", L"fRange", s.aimRange, 800.0f, 6000.0f);
			f(L"Aim", L"fSteer", s.aimSteerDegPerSec, 0.0f, 180.0f);

			f(L"Movesets", L"bEnemies", s.enemyMovesets);
			f(L"Movesets", L"bFollowPackRules", s.followPackRules);
			f(L"Movesets", L"bKeepAnimatorTiming", s.keepAnimatorTiming);
			f(L"Addons", L"bMultiHit", s.multiHit);
			f(L"Addons", L"bAttackVoiceEvent", s.attackVoiceEvent);
			f(L"Movesets", L"bSoftLockCountsAsLock", s.softLockCountsAsLock);
		}

		constexpr const wchar_t* kMovesetKeys[12] = { L"", L"sSword", L"sAxeMace", L"sDagger", L"sDualWield", L"sGreatsword", L"sHeavy", L"sFists", L"sQuickDodge", L"sRoll", L"sBlockedHits", L"sHitReactions" };

		struct Reader
		{
			const wchar_t* file;
			std::wstring   Text(const wchar_t* a_sec, const wchar_t* a_key) const
			{
				wchar_t buf[64]{};
				::GetPrivateProfileStringW(a_sec, a_key, L"", buf, 64, file);
				return buf;
			}
			void operator()(const wchar_t* a_sec, const wchar_t* a_key, bool& a_v) const { a_v = ::GetPrivateProfileIntW(a_sec, a_key, a_v ? 1 : 0, file) != 0; }
			void operator()(const wchar_t* a_sec, const wchar_t* a_key, int& a_v, int a_min, int a_max) const
			{
				a_v = std::clamp(static_cast<int>(::GetPrivateProfileIntW(a_sec, a_key, a_v, file)), a_min, a_max);
			}
			void operator()(const wchar_t* a_sec, const wchar_t* a_key, float& a_v, float a_min, float a_max) const
			{
				const auto t = Text(a_sec, a_key);
				wchar_t*   end = nullptr;
				const auto v = static_cast<float>(std::wcstod(t.c_str(), &end));
				if (end != t.c_str() && std::isfinite(v)) a_v = v;
				a_v = std::clamp(a_v, a_min, a_max);
			}
		};

		struct Writer
		{
			const wchar_t* file;
			bool           ok{ true };
			void           Put(const wchar_t* a_sec, const wchar_t* a_key, const wchar_t* a_text) { ok &= ::WritePrivateProfileStringW(a_sec, a_key, a_text, file) != 0; }
			void           operator()(const wchar_t* a_sec, const wchar_t* a_key, const bool& a_v) { Put(a_sec, a_key, a_v ? L"1" : L"0"); }
			void           operator()(const wchar_t* a_sec, const wchar_t* a_key, const int& a_v, int, int) { Put(a_sec, a_key, std::to_wstring(a_v).c_str()); }
			void           operator()(const wchar_t* a_sec, const wchar_t* a_key, const float& a_v, float, float)
			{
				wchar_t buf[64]{};
				swprintf_s(buf, L"%.3f", a_v);
				Put(a_sec, a_key, buf);
			}
		};

		std::filesystem::path IniPath()
		{
			HMODULE mod = nullptr;
			::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&IniPath), &mod);
			std::wstring buf(MAX_PATH * 4, L'\0');
			buf.resize(::GetModuleFileNameW(mod, buf.data(), static_cast<DWORD>(buf.size())));
			return std::filesystem::path(buf).parent_path() / L"FreeflowCombat.ini";
		}
	}

	const Settings& GetSettings() { return g_effective; }
	Settings&       GetMutableSettings() { return g_settings; }

	void RefreshSettings()
	{
		static_assert(std::is_trivially_copyable_v<Settings>);
		const auto now = Effective(g_settings);
		if (std::memcmp(&now, &g_effective, sizeof(now)) != 0) g_effective = now;
	}

	void ResetDefaults()
	{
		g_settings = {};
		RefreshSettings();
		logger::info("Settings: back to the defaults");
	}

	bool SaveSettings()
	{
		const auto path = IniPath().wstring();
		Writer     w{ path.c_str() };
		ForEach(static_cast<const Settings&>(g_settings), w);
		for (std::size_t i = 1; i < g_settings.movesets.size(); ++i) {
			const auto v = g_settings.movesets[i];
			wchar_t    buf[32]{};
			swprintf_s(buf, L"m%08x", v);
			w.Put(L"Movesets", kMovesetKeys[i], v == 0 ? L"built-in" : v == 1 ? L"rules" : buf);
		}
		logger::info("Settings: {}", w.ok ? "saved" : "could not be written");
		return w.ok;
	}

	void LoadSettings()
	{
		Settings        s;
		const auto      path = IniPath().wstring();
		std::error_code ec;
		if (std::filesystem::exists(path, ec)) {
			const Reader r{ path.c_str() };
			ForEach(s, r);
			s.softLockReleaseAngleDeg = std::max(s.softLockReleaseAngleDeg, s.softLockAcquireAngleDeg + 15.0f);  // or it would let go of what it has just taken
			for (std::size_t i = 1; i < s.movesets.size(); ++i) {
				// built-in, rules, or the key of a moveset such as m178eea5e
				if (const auto t = r.Text(L"Movesets", kMovesetKeys[i]); !t.empty()) s.movesets[i] = t == L"rules" ? 1 : t[0] == L'm' ? static_cast<std::uint32_t>(std::wcstoul(t.c_str() + 1, nullptr, 16)) : 0;
			}
			logger::info("Settings: read from FreeflowCombat.ini");
		} else {
			logger::info("Settings: no FreeflowCombat.ini, using the defaults");
		}
		g_settings = s;
		RefreshSettings();
	}
}
