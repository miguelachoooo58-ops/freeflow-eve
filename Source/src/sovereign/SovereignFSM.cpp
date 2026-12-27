#include "sovereign/SovereignFSM.h"
#include "sovereign/Clash.h"
#include "sovereign/Poise.h"
#include "Config.h"
#include "sovereign/AimAssist.h"
#include "sovereign/Blows.h"
#include "sovereign/Directions.h"
#include "sovereign/Movesets.h"
#include "sovereign/PlayerFacing.h"
#include "sovereign/SovereignHitEngine.h"
#include "sovereign/SovereignPairedFinisher.h"
#include "sovereign/WorldProbe.h"

#include <random>

namespace TPC::Sovereign
{
	namespace
	{
		constexpr float kPi = 3.14159265358979323846f;
		constexpr float kDeg = kPi / 180.0f;

		float Wrap(float a) { return std::remainder(a, 2.0f * kPi); }

		std::mt19937& Rng()
		{
			static std::mt19937 rng{ std::random_device{}() };
			return rng;
		}
		float Rand(float a, float b) { return std::uniform_real_distribution<float>(a, b)(Rng()); }

		// Clips drawn from a shuffle bag: every variant appears once before any repeats, and not twice in a row if there are others.
		class ClipBags
		{
		public:
			// a_kind: a pack can be chosen for this; a_else: the next best. a_base: what to ask the base moves for, if they have it under another name
			const ClipData* Draw(const std::string& a_prefix, Movesets::Body a_kind, RE::Actor* a_actor, const std::string& a_else = {}, const std::string& a_base = {})
			{
				for (const auto* prefix : { &a_prefix, &a_else }) {
					if (prefix->empty()) continue;
					const auto now = Movesets::Get().PackClips(a_kind, *prefix, a_actor);
					if (now.empty()) continue;
					auto& bag = _packs[*prefix + now.front()->id];  // the packs can give everybody something else
					if (bag.all != now) bag = { now, {}, nullptr };
					return Next(bag);
				}
				const auto& clips = ClipBank::Get().GetClips();
				if (clips.data() != _source) {
					_bags.clear();
					_source = clips.data();
				}
				for (const auto* prefix : { &a_base, &a_prefix, &a_else }) {
					if (prefix->empty()) continue;
					auto& bag = _bags[*prefix];
					if (bag.all.empty()) {
						for (const auto& c : clips) {
							if (c.id.starts_with(*prefix)) bag.all.push_back(&c);
						}
						if (bag.all.empty()) continue;
					}
					return Next(bag);
				}
				return nullptr;
			}

		private:
			struct Bag
			{
				std::vector<const ClipData*> all, left;
				const ClipData*              last{ nullptr };
			};
			static const ClipData* Next(Bag& bag)
			{
				if (bag.left.empty()) {
					bag.left = bag.all;
					std::shuffle(bag.left.begin(), bag.left.end(), Rng());
					if (bag.left.size() > 1 && bag.left.back() == bag.last) std::swap(bag.left.back(), bag.left.front());
				}
				bag.last = bag.left.back();
				bag.left.pop_back();
				return bag.last;
			}
			std::unordered_map<std::string, Bag> _bags, _packs;
			const ClipData*                      _source{ nullptr };
		};
		ClipBags g_bags;

		const ClipData* Find(const std::string& a_id) { return ClipBank::Get().FindClip(a_id); }

		bool IsAttack(CombatState s)
		{
			return s == CombatState::kLightAttack || s == CombatState::kHeavyAttack || s == CombatState::kGuardCounter || s == CombatState::kDodgeAttack;
		}

		// The base moves for a weapon (GameBase), for whoever no installed pack speaks for
		std::string BaseMoveset(WeaponClassId a_class) { return "sky" + std::to_string(a_class == WeaponClassId::kAny ? 1 : static_cast<int>(a_class)); }

		std::string MovesetFor(RE::Actor* a_actor, WeaponClassId a_class) { return Movesets::Get().For(a_actor, a_class, BaseMoveset(a_class).c_str()); }

		const ClipData* ChainClip(const std::string& a_set, char a_kind, int a_index)
		{
			int n = 0;
			while (n < 6 && Find(a_set + "_" + a_kind + std::to_string(n + 1))) ++n;
			return n ? Find(a_set + "_" + a_kind + std::to_string(a_index % n + 1)) : nullptr;
		}

		// "PIE.@SGVI|MCO_nextattack|3", "BFCO_NextIsPowerAttack2": 1 for a light attack, 2 for a heavy one, 0 for anything else
		int NextMark(const std::string& a_text, int& a_n)
		{
			std::string s(a_text);
			std::ranges::transform(s, s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			for (const auto& [word, kind] : { std::pair("nextattack|", 1), std::pair("nextpowerattack|", 2), std::pair("nextisattack", 1), std::pair("nextispowerattack", 2) }) {
				const auto at = s.find(word);
				if (at == std::string::npos) continue;
				a_n = std::atoi(s.c_str() + at + std::strlen(word));
				return a_n > 0 ? kind : 0;
			}
			return 0;
		}

		// Where the player steers, for the packs' rules. a_side: seen from the way to the target
		void Steer(Movesets::Moment& a_moment, RE::PlayerCharacter* a_player, const InputSnapshot& a_in, float a_side)
		{
			std::tie(a_moment.way, a_moment.waySide) = a_in.hasMoveInput ? Directions::Quarter(a_side) : std::pair(0, 0);
			std::tie(a_moment.key, a_moment.keySide) = SovereignFSM::StickOnScreen(a_player, a_in);
		}

		// The attack the packs' own rules pick for this swing, nothing if they are not to be followed or have none
		const ClipData* FromRules(RE::Actor* a_actor, ActorCombatState& a_st, char a_kind, const Movesets::Moment& a_moment, bool a_special)
		{
			if (!GetSettings().followPackRules && a_kind != 'W') return nullptr;
			// Marks in the running animation may say which branch the string takes next. The rules below ask for that, so they are sent first.
			if (const auto marks = SovereignPoseDriver::Get().TakeRouteMarks(a_actor->GetFormID()); !marks.empty()) {
				SovereignFSM::Loose u;
				for (const auto& m : marks) SovereignHitEngine::EmitAnnotation(a_actor, m);
			}
			const bool light = a_kind == 'L', heavy = a_kind == 'P';
			// Many packs change that while the attack runs: a press after a pause goes on with another string than one at once. What was said last counts.
			if (light || heavy) {
				float           t = 0.0f, dur = 0.0f, said[2]{ -1.0f, -1.0f };
				bool            finished = false, later = false;
				const ClipData* now = nullptr;
				if (IsAttack(a_st.state) && SovereignPoseDriver::Get().GetPlaybackStatus(a_actor->GetFormID(), t, dur, finished, now) && now) {
					for (const auto& a : now->annotations) {
						int n = 0;
						const int k = NextMark(a.text, n);
						if (a.time > t) later |= k == 2;
						else if (k && a.time > said[k - 1]) {
							said[k - 1] = a.time;
							a_st.packNext[k - 1] = n;
						}
					}
					// Held into a heavy one before the light one has come to its word on what follows: that is still the heavy from before
					if (heavy && later && said[1] < 0.0f && t < now->impactTime) a_st.packNext[1] = a_st.packHeavy;
				}
			}
			const int  n = light ? a_st.packNext[0] : heavy ? a_st.packNext[1] : 1;
			const auto r = Movesets::Get().Attack(a_actor, a_st.weaponClass, a_kind, n, a_moment, a_special);
			if (a_special && !r.clip) return nullptr;
			a_st.packPlayed = r.n;
			a_st.packHeavy = a_st.packNext[1];
			a_st.packLight = a_st.packNext[0];
			// Files that do not say how the string goes on: the next number, and an unknown one starts again
			if (!light && !heavy && !r.clip) return nullptr;  // nothing of it was played
			if (light || r.light) a_st.packNext[0] = r.light ? r.light : n + 1;
			if (heavy || r.heavy) a_st.packNext[1] = r.heavy ? r.heavy : n + 1;
			return r.clip;
		}

		const char* BlockFamily(RE::Actor* a_actor, WeaponClassId a_class)
		{
			if (SovereignFSM::HasShield(a_actor)) return "shield";
			if (a_class == WeaponClassId::kDualWield) return "dual";
			if (a_class == WeaponClassId::kGreatsword2H || a_class == WeaponClassId::kHeavy2H) return "two";
			return "sword";
		}

	}

	SovereignFSM& SovereignFSM::Get()
	{
		static SovereignFSM instance;
		return instance;
	}

	namespace
	{
		// A sidestep, a stance, a part of a charged attack: nothing of it hits. _evade: its author calls it a dodge.
		bool IsStep(const ClipData& a_clip) { return Movesets::Hitless(a_clip); }

		// Marked by its author for the attack frameworks, but with no mark for a blow. With a wand in the hand that means: this one casts, it does not
		// strike. With a sword it means nothing, whole packs leave that mark to Precision.
		bool HasNoBlowMark(const ClipData& a_clip)
		{
			if (a_clip.id.starts_with("sky")) return false;
			bool theirs = false;
			for (const auto& a : a_clip.annotations) {
				const char* s = a.text.c_str();
				if (_strnicmp(s, "HitFrame", 8) == 0) return false;
				theirs |= _strnicmp(s, "PIE", 3) == 0 || _strnicmp(s, "MCO_", 4) == 0 || _strnicmp(s, "BFCO_", 5) == 0;
			}
			return theirs;
		}

		thread_local int                                t_held = 0;
		thread_local std::vector<std::function<void()>> t_afterwards;

		float PerfectDodgeSec() { return std::clamp(GetSettings().perfectDodgeWindowSec, 0.08f, 0.40f); }

		// Never shorter than the time in which a dodge counts as perfect: whoever asks for a generous window must not be hit inside it
		bool Untouchable(const ActorCombatState& a_st)
		{
			if (a_st.state == CombatState::kDodgeStep) return a_st.stateElapsed >= 0.02f && a_st.stateElapsed <= std::max(0.28f, PerfectDodgeSec());
			if (a_st.state == CombatState::kDodgeRoll) return a_st.stateElapsed >= 0.02f && a_st.stateElapsed <= std::max(0.42f, PerfectDodgeSec());
			if (a_st.evades) return a_st.stateElapsed >= 0.02f && a_st.stateElapsed <= 0.28f;
			if (a_st.safeTo > 0.0f && IsAttack(a_st.state)) return a_st.stateElapsed >= a_st.safeFrom && a_st.stateElapsed <= a_st.safeTo;
			return a_st.state == CombatState::kPairedFinisher;
		}

		// SpecialFrames_Invincible{"Duration":0.4}: the mark of IFrame Generator RE. Its author lets nothing hit during a part of the attack.
		void SafePart(const ClipData& a_clip, float a_tempo, float& a_from, float& a_to)
		{
			constexpr float kLongest = 1.2f;
			for (const auto& a : a_clip.annotations) {
				if (!a.text.starts_with("SpecialFrames_Invincible")) continue;
				const auto  at = a.text.find(':');
				const float sec = at == std::string::npos ? 0.0f : static_cast<float>(std::atof(a.text.c_str() + at + 1));
				if (sec <= 0.0f) continue;
				a_from = a.time / a_tempo;
				a_to = a_from + std::min(sec, kLongest);
				return;
			}
		}
	}

	SovereignFSM::Hold::Hold(SovereignFSM& a_fsm) : _fsm(a_fsm)
	{
		_fsm._lock.lock();
		++t_held;
	}

	SovereignFSM::Hold::~Hold()
	{
		if (t_held > 1) {
			--t_held;
			_fsm._lock.unlock();
			return;
		}
		const auto it = _fsm._states.find(0x14);
		_fsm._playerSafe.store(it != _fsm._states.end() && Untouchable(it->second), std::memory_order_release);
		float guard = -1.0f;
		if (it != _fsm._states.end()) {
			const auto& s = it->second;
			if (s.state == CombatState::kBlockGuard || s.state == CombatState::kBlockHit || s.state == CombatState::kParryDeflect) guard = s.blockStartElapsed;
			else if (s.state == CombatState::kLocomotion && s.gameGuardSec > 0.0f) guard = s.gameGuardSec + s.guardLate;
		}
		_fsm._playerGuard.store(guard, std::memory_order_release);
		t_held = 0;
		_fsm._lock.unlock();
		for (const auto& it2 : std::exchange(t_afterwards, {})) it2();
	}

	void SovereignFSM::Afterwards(std::function<void()> a_do)
	{
		if (t_held > 0) t_afterwards.push_back(std::move(a_do));
		else a_do();
	}

	SovereignFSM::Loose::Loose() : _held(std::exchange(t_held, 0))
	{
		if (_held) Get()._loose.fetch_add(1);
		for (int i = 0; i < _held; ++i) Get()._lock.unlock();
	}

	SovereignFSM::Loose::~Loose()
	{
		for (int i = 0; i < _held; ++i) Get()._lock.lock();
		if (_held) Get()._loose.fetch_sub(1);
		t_held = _held;
	}

	void SovereignFSM::ClearAll()
	{
		Hold l(*this);
		if (_loose.load() == 0) return _states.clear();
		for (auto& [id, st] : _states) st = {};
	}

	void SovereignFSM::PruneStaleActors()
	{
		Hold l(*this);
		if (_loose.load() > 0) return;  // next time
		std::erase_if(_states, [](const auto& kv) {
			if (kv.first == 0x14) return false;
			auto* act = RE::TESForm::LookupByID<RE::Actor>(kv.first);
			return !act || act->IsDead() || !act->Is3DLoaded();
		});
	}

	// ---- helpers ---------------------------------------------------------------------------------------------------------

	float SovereignFSM::GetActorStamina(RE::Actor* a_actor)
	{
		auto* avo = a_actor ? a_actor->AsActorValueOwner() : nullptr;
		return avo ? avo->GetActorValue(RE::ActorValue::kStamina) : 100.0f;
	}

	void SovereignFSM::ModifyActorStamina(RE::Actor* a_actor, float a_delta)
	{
		auto* avo = a_actor ? a_actor->AsActorValueOwner() : nullptr;
		if (!avo || std::abs(a_delta) < 0.01f) return;
		if (a_delta < 0.0f) {
			const float take = std::min(avo->GetActorValue(RE::ActorValue::kStamina), -a_delta);
			if (take > 0.01f) avo->ModActorValue(RE::ACTOR_VALUE_MODIFIER::kDamage, RE::ActorValue::kStamina, -take);
		} else {
			avo->RestoreActorValue(RE::ActorValue::kStamina, a_delta);
		}
	}

	Stamina::Prices SovereignFSM::StaminaPrices()
	{
		const auto& cfg = GetSettings();
		return { cfg.staminaAttackCost, cfg.staminaDodgeCost, cfg.staminaBlockCost, RE::PlayerCharacter::IsGodMode() };
	}

	namespace
	{
		// With our stamina rules switched off, a power attack and a bash cost what the game asks for them, perks included
		float GamePrice(RE::Actor* a_player, Stamina::Move a_move)
		{
			if (RE::PlayerCharacter::IsGodMode()) return 0.0f;
			const auto number = [](const char* a_name, float a_else) {
				auto*       all = RE::GameSettingCollection::GetSingleton();
				const auto* s = all ? all->GetSetting(a_name) : nullptr;
				return s ? s->data.f : a_else;
			};
			if (a_move == Stamina::Move::kBash) return std::max(0.0f, number("fStaminaBashBase", 35.0f));
			if (a_move != Stamina::Move::kHeavy) return 0.0f;
			auto* eq = a_player->GetEquippedObject(false);
			auto* w = eq ? eq->As<RE::TESObjectWEAP>() : nullptr;
			float cost = (number("fStaminaAttackWeaponBase", 20.0f) + (w ? w->GetWeight() : 0.0f) * number("fStaminaAttackWeaponMult", 1.0f)) * number("fPowerAttackStaminaPenalty", 2.0f);
			if (w) {
				SovereignFSM::Loose u;
				RE::BGSEntryPoint::HandleEntryPoint(RE::BGSEntryPoint::ENTRY_POINT::kModPowerAttackStamina, a_player, w, std::addressof(cost));
			}
			return std::max(0.0f, cost);
		}
	}

	void SovereignFSM::Spend(RE::Actor* a_player, Stamina::Move a_move)
	{
		if (!GetSettings().staminaEnabled) return ModifyActorStamina(a_player, -GamePrice(a_player, a_move));
		const float cost = Stamina::Cost(a_move, StaminaPrices());
		if (cost <= 0.0f) return;
		ModifyActorStamina(a_player, -cost);
		Hold l(*this);
		_recovery.Spent();
	}

	bool SovereignFSM::CanAfford(RE::Actor* a_player, Stamina::Move a_move)
	{
		if (!GetSettings().staminaEnabled) return GetActorStamina(a_player) > 0.0f || GamePrice(a_player, a_move) <= 0.0f;  // the game's rule: anything left will do
		return GetActorStamina(a_player) >= Stamina::Least(a_move, StaminaPrices());
	}

	void SovereignFSM::RecoverStamina(RE::PlayerCharacter* a_player, float a_dt)
	{
		auto* avo = a_player && !a_player->IsDead() ? a_player->AsActorValueOwner() : nullptr;
		if (!avo) return;
		using AV = RE::ActorValue;
		static const float combat = [] {
			auto*       all = RE::GameSettingCollection::GetSingleton();
			const auto* s = all ? all->GetSetting("fCombatStaminaRegenRateMult") : nullptr;
			return s ? std::clamp(s->data.f, 0.0f, 1.0f) : 0.35f;
		}();
		const float missing = -a_player->GetActorValueModifier(RE::ACTOR_VALUE_MODIFIER::kDamage, AV::kStamina);
		const float most = avo->GetPermanentActorValue(AV::kStamina) + a_player->GetActorValueModifier(RE::ACTOR_VALUE_MODIFIER::kTemporary, AV::kStamina);
		const float base = most * 0.01f * avo->GetActorValue(AV::kStaminaRate) * 0.01f * avo->GetActorValue(AV::kStaminaRateMult);
		// While the game holds recovery back after a complete exhaustion, all of it comes from here
		const float games = a_player->GetRegenDelay(AV::kStamina) > 0.0f ? 0.0f : a_player->IsInCombat() ? combat : 1.0f;
		const auto  st = GetState(a_player->GetFormID());
		const bool  busy = IsAttack(st) || st == CombatState::kBash || st == CombatState::kDodgeStep || st == CombatState::kDodgeRoll || a_player->AsActorState()->IsSprinting();
		const float add = [&] {
			Hold l(*this);
			return _recovery.Step(a_dt, missing, base, games, GetSettings().staminaRecovery, busy, st == CombatState::kBlockGuard || st == CombatState::kBlockHit);
		}();
		if (add > 0.0f) avo->RestoreActorValue(AV::kStamina, add);
	}

	WeaponClassId SovereignFSM::ClassifyWeapon(RE::Actor* a_actor)
	{
		if (!a_actor) return WeaponClassId::kUnarmed;
		auto* r = a_actor->GetEquippedObject(false);
		auto* l = a_actor->GetEquippedObject(true);
		auto* wR = r ? r->As<RE::TESObjectWEAP>() : nullptr;
		auto* wL = l ? l->As<RE::TESObjectWEAP>() : nullptr;
		if (!wR || wR->GetWeaponType() == RE::WEAPON_TYPE::kHandToHandMelee) return WeaponClassId::kUnarmed;
		const auto t = wR->GetWeaponType();
		if (t == RE::WEAPON_TYPE::kTwoHandSword) return WeaponClassId::kGreatsword2H;
		if (t == RE::WEAPON_TYPE::kTwoHandAxe) return WeaponClassId::kHeavy2H;
		// One weapon that takes both hands (a wand, for example) is found in either hand, and is no pair. Two of the same are.
		if (wL == wR && wR->GetEquipSlot() && wR->GetEquipSlot()->GetFormID() == 0x00013F45) wL = nullptr;
		if (wL && wL->IsMelee() && !wL->IsTwoHandedSword() && !wL->IsTwoHandedAxe() && wL->GetWeaponType() != RE::WEAPON_TYPE::kHandToHandMelee) {
			return WeaponClassId::kDualWield;
		}
		if (t == RE::WEAPON_TYPE::kOneHandDagger) return WeaponClassId::kDagger;
		if (t == RE::WEAPON_TYPE::kOneHandAxe || t == RE::WEAPON_TYPE::kOneHandMace) return WeaponClassId::kAxeMace1H;
		return WeaponClassId::kSword1H;
	}

	// How fast this actor swings compared with an ordinary weapon of the same kind: the weapon's own speed (an iron sword and an
	// iron warhammer are each 1.0 in their class, a mace is slower than an axe) times the WeaponSpeedMult actor value, which is what
	// perks, enchantments, potions and overhaul mods change. The engine reads a value of 0 as "not set".
	float SovereignFSM::WeaponSpeed(RE::Actor* a_actor)
	{
		if (!a_actor) return 1.0f;
		const auto hand = [&](bool a_left) {
			auto* eq = a_actor->GetEquippedObject(a_left);
			auto* w = eq ? eq->As<RE::TESObjectWEAP>() : nullptr;
			float own = 1.0f;
			if (w && w->GetSpeed() > 0.05f) {
				float usual = 0.0f;
				switch (w->GetWeaponType()) {
				case RE::WEAPON_TYPE::kOneHandSword:  usual = 1.0f; break;
				case RE::WEAPON_TYPE::kOneHandDagger: usual = 1.3f; break;
				case RE::WEAPON_TYPE::kOneHandAxe:
				case RE::WEAPON_TYPE::kOneHandMace:   usual = 0.9f; break;
				case RE::WEAPON_TYPE::kTwoHandSword:
				case RE::WEAPON_TYPE::kTwoHandAxe:    usual = 0.7f; break;
				default: break;
				}
				if (usual > 0.0f) own = std::clamp(w->GetSpeed() / usual, 0.75f, 1.35f);
			}
			if (!GetSettings().weaponSpeedMultEnabled) return own;
			const float av = a_actor->AsActorValueOwner()->GetActorValue(a_left ? RE::ActorValue::kLeftWeaponSpeedMultiply : RE::ActorValue::kWeaponSpeedMult);
			return own * (av < 0.01f ? 1.0f : std::clamp(av, 0.40f, 2.50f));
		};
		const float right = hand(false);
		return std::clamp(ClassifyWeapon(a_actor) == WeaponClassId::kDualWield ? 0.5f * (right + hand(true)) : right, 0.45f, 2.0f);
	}

	float SovereignFSM::GetWeaponReachUnits(RE::Actor* a_actor)
	{
		if (auto* eq = a_actor ? a_actor->GetEquippedObject(false) : nullptr) {
			if (auto* w = eq->As<RE::TESObjectWEAP>()) return std::clamp(w->GetReach() * 98.0f, 70.0f, 170.0f);
		}
		return 80.0f;
	}

	bool SovereignFSM::HoldsWand(RE::Actor* a_actor)
	{
		auto* eq = a_actor ? a_actor->GetEquippedObject(false) : nullptr;
		auto* w = eq ? eq->As<RE::TESObjectWEAP>() : nullptr;
		return w && w->IsMelee() && w->HasKeywordID(0x0001E716);  // WeapTypeStaff
	}

	bool SovereignFSM::Casts(RE::Actor* a_actor, const ClipData& a_clip)
	{
		return Movesets::Spell(a_clip) || (HoldsWand(a_actor) && HasNoBlowMark(a_clip));
	}

	bool SovereignFSM::HasShield(RE::Actor* a_actor)
	{
		auto* l = a_actor ? a_actor->GetEquippedObject(true) : nullptr;
		auto* arm = l ? l->As<RE::TESObjectARMO>() : nullptr;
		return arm && arm->IsShield();
	}

	bool SovereignFSM::IsHumanoidActor(RE::Actor* a_actor)
	{
		if (!a_actor) return false;
		if (a_actor->IsPlayerRef()) return true;
		static auto* npc = RE::TESForm::LookupByID<RE::BGSKeyword>(0x00013794);  // ActorTypeNPC
		auto*        race = a_actor->GetRace();
		return race && npc && race->HasKeyword(npc);
	}

	bool SovereignFSM::CanOwnPose(RE::Actor* a_actor)
	{
		if (!a_actor || a_actor->IsDead() || a_actor->IsDisabled() || !a_actor->Is3DLoaded()) return false;
		if (a_actor->IsInRagdollState() || a_actor->IsInKillMove() || a_actor->IsOnMount() || Clash::Holds(a_actor->GetFormID())) return false;
		auto* st = a_actor->AsActorState();
		return st->GetLifeState() == RE::ACTOR_LIFE_STATE::kAlive && !st->IsBleedingOut() && !st->IsUnconscious() && !st->IsSwimming() &&
		       st->GetKnockState() == RE::KNOCK_STATE_ENUM::kNormal && st->GetSitSleepState() == RE::SIT_SLEEP_STATE::kNormal;
	}

	void SovereignFSM::PublishGraphVars(RE::Actor* a_actor, const ActorCombatState& a_st)
	{
		if (!a_actor) return;
		const bool safe = Untouchable(a_st) || (a_actor->IsPlayerRef() && SovereignPairedFinisher::Get().IsPending());
		Afterwards([a_actor, state = a_st.state, hits = a_st.hitWindowActive, safe] {
			a_actor->SetGraphVariableInt("TPC_State", static_cast<std::int32_t>(state));
			a_actor->SetGraphVariableBool("TPC_ActiveHit", hits);
			a_actor->SetGraphVariableBool("TPC_InPaired", state == CombatState::kPairedFinisher);
			a_actor->SetGraphVariableBool("bIFrame", safe);
		});
	}

	void SovereignFSM::TransitionState(RE::Actor* a_actor, ActorCombatState& a_st, CombatState a_newState, float a_releaseHalfLife)
	{
		if (a_st.prevHitWindowActive && a_actor) {
			Afterwards([a_actor] { SovereignHitEngine::Get().OnSwingWindowEnd(a_actor); });
			a_st.prevHitWindowActive = false;
		}
		const bool guardish = a_newState == CombatState::kBlockGuard || a_newState == CombatState::kBlockHit || a_newState == CombatState::kParryDeflect;
		if (a_actor && a_st.vanillaBlockMirrored && !guardish) {
			Afterwards([a_actor] {
				a_actor->SetGraphVariableBool("IsBlocking", false);
				a_actor->NotifyAnimationGraph("blockStop");
			});
			a_st.vanillaBlockMirrored = false;
			if (a_actor->IsPlayerRef()) _ourGuard = false;
		}
		// The string is over. In the game's own attacks this is heard then, and scripts wait for it to put things away.
		if (a_actor && IsAttack(a_st.state) && !IsAttack(a_newState)) {
			Afterwards([a_actor] { SovereignPoseDriver::TellOthers(a_actor, "attackStop"); });
		}
		a_st.state = a_newState;
		a_st.stateElapsed = 0.0f;
		a_st.stateLimit = 0.0f;
		a_st.hitWindowActive = false;
		a_st.isBashSwing = a_newState == CombatState::kBash;
		a_st.isShieldSwing = a_st.isLimbSwing = a_st.ownTiming = a_st.evades = false;
		a_st.safeFrom = a_st.safeTo = 0.0f;
		a_st.airAttack = a_st.sprintAttack = false;
		a_st.chargeN = 0;
		a_st.chargeTo = -1;
		if (!IsAttack(a_newState)) {
			if (a_st.isPerilous && a_actor) SovereignHitEngine::Get().EndTelegraph(a_actor);
			a_st.isPerilous = false;
		}
		if (a_newState == CombatState::kLocomotion) SovereignPoseDriver::Get().ReleaseToLocomotion(a_actor, a_releaseHalfLife);
		PublishGraphVars(a_actor, a_st);
	}

	// Somebody else takes over this body, and may have raised its guard already: end what we do with it, and leave that guard up
	void SovereignFSM::LetGo(RE::Actor* a_actor)
	{
		if (!a_actor) return;
		Hold       l(*this);
		const auto it = _states.find(a_actor->GetFormID());
		if (it == _states.end()) return;
		auto& st = it->second;
		st.vanillaBlockMirrored = false;
		if (a_actor->IsPlayerRef()) _ourGuard = false;  // theirs now
		st.enemyChainRemaining = 0;
		st.guardRemain = 0.0f;
		if (st.state == CombatState::kLocomotion || st.state == CombatState::kPairedFinisher) return;
		if (st.state == CombatState::kGuardBroken) ResetPostureAfterBreak(a_actor->GetFormID());
		TransitionState(a_actor, st, CombatState::kLocomotion, 0.08f);
	}

	void SovereignFSM::UpdateHitWindow(RE::Actor* a_actor, ActorCombatState& a_st, const ClipData* a_clip, float a_clipTime, bool a_bash)
	{
		const bool player = a_actor->IsPlayerRef();
		int        blow = -1;
		if (a_clip && !IsStep(*a_clip) && (a_bash || !Casts(a_actor, *a_clip))) {
			if (player && !a_bash && GetSettings().multiHit) blow = Blows::At(Blows::Of(*a_clip), a_clipTime);
			else if (a_clipTime >= a_clip->activeStart - 0.02f && a_clipTime <= a_clip->activeEnd + 0.03f) blow = 0;
		}
		const bool on = blow >= 0;
		const bool next = on && a_st.prevHitWindowActive && a_st.blow >= 0 && blow != a_st.blow;  // one blow runs straight into the next
		a_st.hitWindowActive = on;
		if (a_st.prevHitWindowActive && (!on || next)) {
			Afterwards([a_actor] { SovereignHitEngine::Get().OnSwingWindowEnd(a_actor); });
			if (a_clip && !a_bash) {  // one line per blow, so a playtest log shows who missed and from where
				auto* tgt = a_st.lockedTargetID ? RE::TESForm::LookupByID<RE::Actor>(a_st.lockedTargetID) : nullptr;
				logger::info("{} swing {} blow {} -> {} hit(s), target dist={:.0f} (plant {:.0f})", player ? "Player" : "NPC", a_clip->id, a_st.blow + 1,
					a_st.hitTargetsThisSwing.size(), tgt ? a_actor->GetPosition().GetDistance(tgt->GetPosition()) : -1.0f, a_clip->idealStrikeDist);
			}
		}
		if (on && (!a_st.prevHitWindowActive || next)) {
			const bool first = a_st.blow < 0;
			if (!first && blow != a_st.blow) a_st.hitTargetsThisSwing.clear();  // a new cut may hit the same enemy again
			a_st.blow = blow;
			Afterwards([=] { SovereignHitEngine::Get().OnSwingWindowBegin(a_actor, a_bash); });
			// Once per attack. The attack data set just before tells a light attack from a power attack.
			if (first && player && !a_bash && GetSettings().attackVoiceEvent) {
				Afterwards([a_actor] { SovereignHitEngine::DispatchGraphEvent(a_actor, "weaponSwing", ""); });
			}
		}
		a_st.prevHitWindowActive = on;
	}

	namespace
	{
		// An enemy's blow takes as long as its animation, give or take a little. The same cut then always has the same rhythm and can be
		// learned; what keeps a fight unpredictable is which cut comes, how many, and from whom. Stretching every cut to one planned time
		// used to make short ones crawl.
		constexpr float kNpcSlowest = 0.80f, kNpcFastest = 1.10f, kNpcEase = 0.72f, kNpcStrikeSpeed = 1.12f;
		constexpr float kNpcShort = 0.50f;  // a very short cut that nothing longer can replace, so that it can be seen at all

		float NpcPace() { return std::clamp(GetSettings().enemyWindupSpeed / 0.88f, 0.6f, 1.4f); }  // the player's slider
		float NpcMinSpeed() { return kNpcSlowest * std::min(NpcPace(), 1.0f); }

		// Clip time at which a wind-up has to be at full speed: before the body leaves the ground (TPC_Air), or shortly before the cut.
		// Something in the air cannot take its time. 0 = nothing to stretch.
		float EaseFull(const ClipData& a_clip)
		{
			float full = 0.85f * a_clip.strikeStart;
			for (const auto& a : a_clip.annotations) {
				if (a.text == "TPC_Air") full = std::min(full, a.time);
			}
			return full < 0.06f ? 0.0f : full;
		}

		// The longest an enemy can take over this blow without freezing
		float SlowestImpact(const ClipData& a_clip)
		{
			PosePlayRequest r;
			r.clip = &a_clip;
			r.strikeStart = a_clip.strikeStart;
			r.windupSpeed = NpcMinSpeed();
			r.easeFull = EaseFull(a_clip);
			r.easeFrom = r.easeFull > 0.0f ? kNpcEase : 1.0f;
			return SovereignPoseDriver::WindupSec(r) + (std::max(a_clip.impactTime, a_clip.strikeStart + 0.02f) - a_clip.strikeStart) / kNpcStrikeSpeed;
		}

		// How slowly a wind-up may run so that the blow can be read: as always, or slower if the cut would otherwise land before a_least
		float SlowEnough(const ClipData& a_clip, float a_least)
		{
			const float strike = (std::max(a_clip.impactTime, a_clip.strikeStart + 0.02f) - a_clip.strikeStart) / kNpcStrikeSpeed;
			const float has = SlowestImpact(a_clip) - strike, needs = a_least - strike;
			return needs <= has ? NpcMinSpeed() : std::max(std::min(kNpcShort, NpcMinSpeed()), NpcMinSpeed() * has / needs);
		}
	}

	namespace
	{
		// The player wants the installed movesets at the speed their animators gave them. The game's own moves stay ours to time.
		bool OwnTiming(const ClipData& a_clip) { return GetSettings().keepAnimatorTiming && !a_clip.id.starts_with("sky"); }
	}

	// One speed from the first frame to the last
	void SovereignFSM::PlayAsMade(AttackPlan& a_plan, float a_tempo)
	{
		a_plan.maxSpeed = a_plan.minSpeed = a_plan.strikeSpeed = a_plan.recoverSpeed = a_tempo;
		a_plan.impactSec = std::max(a_plan.clip->impactTime, a_plan.clip->strikeStart + 0.02f) / a_tempo;
		a_plan.easeFrom = 0.0f;
	}

	// Turns "hit at this many seconds" into clip phases. The strike keeps its natural speed: too little time trims the start of
	// the windup, too much time slows it and then holds its top.
	PosePlayRequest SovereignFSM::BuildAttack(RE::Actor* a_actor, const AttackPlan& a_plan) const
	{
		const auto& c = *a_plan.clip;
		const float s = c.strikeStart, h = std::max(c.impactTime, s + 0.02f);
		const float strikeReal = (h - s) / a_plan.strikeSpeed;
		const float budget = std::max(0.05f, a_plan.impactSec - strikeReal);
		float       speed = s / budget, start = 0.0f, hold = 0.0f;
		if (speed > a_plan.maxSpeed) {
			speed = a_plan.maxSpeed;
			start = std::max(0.0f, s - budget * speed);
		} else if (speed < a_plan.minSpeed) {
			speed = a_plan.minSpeed;
			if (a_plan.easeFrom <= 0.0f) hold = budget - s / speed;
		}

		PosePlayRequest r;
		r.clip = &c;
		r.startTime = start;
		r.blendHalfLife = a_plan.blend;
		r.blowSec = a_plan.impactSec;
		r.strikeStart = s;
		r.strikeEnd = std::max(c.activeEnd, h + 0.06f);
		r.windupSpeed = speed;
		if (a_plan.easeFrom > 0.0f && s / speed < budget - 0.005f) {
			r.easeFull = EaseFull(c);
			r.easeFrom = 1.0f;
			if (r.easeFull > 0.0f) {
				float lo = a_plan.easeFrom, hi = 1.0f;
				for (int i = 0; i < 12; ++i) {  // the start speed that fills the time
					r.easeFrom = 0.5f * (lo + hi);
					(SovereignPoseDriver::WindupSec(r) > budget ? lo : hi) = r.easeFrom;
				}
				r.easeFrom = hi;
			}
		}
		r.strikeSpeed = a_plan.strikeSpeed;
		r.recoverSpeed = a_plan.recoverSpeed;
		r.impactTime = h;
		r.trackUntil = a_plan.commitLead <= strikeReal ? h - a_plan.commitLead * a_plan.strikeSpeed : s - (a_plan.commitLead - strikeReal) * speed;
		r.trackUntil = std::max(r.trackUntil, start + 0.02f);
		r.holdSec = hold;
		r.holdTime = std::max(start, std::min(s - 0.03f, r.trackUntil - 0.01f));  // keep tracking through the hold
		r.maxLunge = a_plan.lunge;
		r.maxTurnRate = a_plan.turnRate;
		r.strikeYaw = c.strikeYawDeg * kDeg;

		// The measurement used a reference blade; longer or shorter weapons stand off accordingly
		float blade = c.refBlade;
		if (auto* eq = a_actor->GetEquippedObject(false)) {
			if (auto* w = eq->As<RE::TESObjectWEAP>(); w && c.refBlade > 1.0f) {
				const auto  t = w->GetWeaponType();
				const float ref = t == RE::WEAPON_TYPE::kOneHandDagger ? 0.7f : (w->IsTwoHandedSword() || w->IsTwoHandedAxe()) ? 1.3f : 1.0f;
				blade *= std::clamp(w->GetReach() / ref, 0.8f, 1.35f);
			}
		}
		r.strikeDist = (c.idealStrikeDist + (blade - c.refBlade) * 0.8f) * std::clamp(a_actor->GetScale(), 0.8f, 1.4f);
		return r;
	}

	// ---- player ----------------------------------------------------------------------------------------------------------

	void SovereignFSM::StartPlayerAttack(
		RE::PlayerCharacter* a_player, ActorCombatState& a_st, const InputSnapshot& a_in, bool a_heavy, bool a_guardCounter, bool a_dodgeAttack, bool a_sprint, bool a_air, bool a_skill)
	{
		// A heavy one out of a dodge, also if the button made a light one of it at first
		const bool outOfDodge = a_heavy && (a_st.state == CombatState::kDodgeStep || a_st.state == CombatState::kDodgeRoll ||
			(a_st.state == CombatState::kDodgeAttack && !a_st.sprintAttack && !a_st.airAttack && !a_st.isHeavySwing && a_st.stateElapsed <= 0.48f));
		a_st.weaponClass = ClassifyWeapon(a_player);
		if (a_heavy && !a_guardCounter && !CanAfford(a_player, Stamina::Move::kHeavy)) a_heavy = false;  // exhausted: a light instead of nothing
		const bool chained = IsAttack(a_st.state) && a_st.comboResetTimer > 0.0f;
		if (a_st.comboResetTimer <= 0.0f && !a_guardCounter && !a_dodgeAttack) a_st.comboIndex = 0;
		if (a_st.comboResetTimer <= 0.0f) a_st.packNext[0] = a_st.packNext[1] = 1;

		auto       aim = PlayerFacing::Get().AimAttack(a_player, a_in, std::max(a_sprint || a_air ? 460.0f : 380.0f, GetSettings().softLockRange), a_guardCounter, a_air);
		float      dist = 0.0f, bearing = aim.yaw;
		if (aim.target) {
			const auto d = aim.target->GetPosition() - a_player->GetPosition();
			dist = std::hypot(d.x, d.y);
			bearing = std::atan2(d.x, d.y);
		}

		const std::string set = MovesetFor(a_player, a_st.weaponClass);
		const auto        pick = [&](const char* a_move) { return Find(set + "_" + a_move); };
		// Some packs have no running attack at all; a standing cut would look wrong out of a run or a jump
		const auto        borrow = [&](const char* a_move) { return Find(BaseMoveset(a_st.weaponClass) + "_" + a_move); };
		const auto        runCut = [&] {  // the light attack out of a run: shoulder first behind a real shield
			const auto* c = HasShield(a_player) ? pick("charge") : nullptr;
			return c ? c : pick("sprint");
		};
		const float       side = a_in.hasMoveInput ? Wrap(a_in.moveWorldYaw - bearing) / kDeg : 0.0f;
		Movesets::Moment  moment{ 0, a_dodgeAttack, a_guardCounter, a_heavy };
		Steer(moment, a_player, a_in, side);
		moment.sprint = a_sprint;
		moment.air = a_air;
		moment.target = aim.target;
		// Packs made for swords also answer for a wand, which the game takes for one. It gets its own string for counters and out of a dodge, and of
		// all other moves only those that cast.
		const bool        wand = HoldsWand(a_player);
		if (wand) moment.dodge = moment.counter = false;
		// What the packs' own rules pick, if they are to be followed
		const auto        byRules = [&](char a_kind, bool a_special) -> const ClipData* {
			const auto* c = FromRules(a_player, a_st, a_kind, moment, a_special);
			return c && wand && a_kind != 'L' && a_kind != 'P' && !HasNoBlowMark(*c) ? nullptr : c;
		};
		// The same for a moment that needs a blow, or at least a spell
		const auto        blowByRules = [&](std::string_view a_kinds) -> const ClipData* {
			for (const char k : a_kinds) {
				if (const auto* c = byRules(k, false); c && !IsStep(*c)) return c;
			}
			return nullptr;
		};
		// Then nothing is filled in from another pack: what the rules leave open is another move of theirs, or Skyrim's own
		const bool        follow = GetSettings().followPackRules && GetSettings().movesets[static_cast<std::size_t>(a_st.weaponClass)] == Movesets::kByRules;
		AttackPlan        plan;
		bool              gapCloser = false;
		if (a_guardCounter) {
			// The big wind-up is what makes a counter look like one, so it is shown. The enemy is open long enough.
			auto*      eq = a_player->GetEquippedObject(false);
			auto*      w = eq ? eq->As<RE::TESObjectWEAP>() : nullptr;
			const bool mace = w && w->GetWeaponType() == RE::WEAPON_TYPE::kOneHandMace;
			plan = { HasShield(a_player) ? pick("countersh") : mace ? pick("countermace") : (a_st.swingId & 1) ? pick("counter2") : nullptr, 0.56f, 1.45f };
			if (!plan.clip) plan.clip = pick("counter");
			if (!plan.clip) plan.clip = borrow("counter");  // an answer has to look like one
			const auto* own = wand ? nullptr : byRules(a_heavy ? 'P' : 'L', true);
			if (!own) own = blowByRules(wand ? "L" : "PL");  // no counter in the packs: the heavy one, that at least is not the next cut
			if (!own && wand) own = ChainClip(set, 'l', 0);
			if (own) plan.clip = own;
			plan.strikeSpeed = 1.15f;
			plan.lunge = 230.0f;
		} else if (a_air) {
			// The running or leaping attack out of a jump. Gravity sets the time: the blow falls as the feet touch down.
			plan = { byRules(a_heavy ? 'K' : 'J', false), AirImpactSec(a_heavy, aim.target != nullptr), 1.60f };
			if (plan.clip && IsStep(*plan.clip)) plan.clip = nullptr;
			if (!plan.clip) plan.clip = blowByRules(a_heavy ? "JTS" : "S");
			if (!plan.clip && wand) plan.clip = blowByRules("L");
			if (!plan.clip && follow) plan.clip = borrow(a_heavy ? "jumph" : "jump");
			if (!plan.clip && follow) plan.clip = borrow(a_heavy ? "leap" : "sprint");
			if (!plan.clip) plan.clip = pick(a_heavy ? "jumph" : "jump");
			if (!plan.clip) plan.clip = pick(a_heavy ? "leap" : "sprint");
			if (!plan.clip) plan.clip = pick(a_heavy ? "sprint" : "leap");
			if (!plan.clip) plan.clip = borrow(a_heavy ? "leap" : "sprint");
			plan.strikeSpeed = 1.20f;
			plan.lunge = 260.0f;
		} else if (a_sprint) {
			plan = { byRules(a_heavy ? 'T' : 'S', false), a_heavy ? 0.70f : 0.50f, 1.35f };
			if (!plan.clip && a_heavy) plan.clip = byRules('S', false);
			if (!plan.clip && wand) plan.clip = blowByRules("L");
			if (!plan.clip && follow) plan.clip = borrow(a_heavy ? "leap" : "sprint");
			if (!plan.clip) plan.clip = a_heavy ? pick("leap") : runCut();
			if (!plan.clip) plan.clip = pick("leap");
			if (!plan.clip) plan.clip = borrow(a_heavy ? "leap" : "sprint");
			plan.lunge = 260.0f;
		} else if (a_dodgeAttack && !a_heavy) {
			plan = { byRules('D', false), 0.36f, 1.45f };
			if (!plan.clip && !wand) plan.clip = byRules('L', true);
			if (!plan.clip) plan.clip = byRules('L', false);
			if (!plan.clip && !wand) plan.clip = pick("dodge");
			if (!plan.clip) plan.clip = ChainClip(set, 'l', 1);
			plan.lunge = 190.0f;
		} else if (a_heavy) {
			// Stick to the side of the target: sideways heavies (Dragon's Dogma style directional moves)
			if (a_skill) plan.clip = byRules('W', false);
			if (!plan.clip && outOfDodge) plan.clip = byRules('E', false);
			if (!plan.clip) plan.clip = byRules('P', false);
			if (!plan.clip && aim.target && std::abs(side) > 50.0f && std::abs(side) < 135.0f) plan.clip = pick(side < 0.0f ? "hL" : "hR");
			if (!plan.clip && aim.target && std::abs(side) >= 135.0f) plan.clip = pick("hB");  // the stick points away from him
			if (!plan.clip) plan.clip = ChainClip(set, 'h', a_st.comboIndex);
			plan.impactSec = 0.72f;
			plan.maxSpeed = 1.30f;
			plan.lunge = 160.0f;
		} else {
			gapCloser = aim.target && !wand && dist > 255.0f && dist <= 400.0f;
			if (gapCloser && follow) {  // whoever has a spell for it does not run there
				const auto next = Movesets::Get().Attack(a_player, a_st.weaponClass, 'L', a_st.packNext[0], moment, false, true);
				if (next.clip && Movesets::Spell(*next.clip)) gapCloser = false;
			}
			if (gapCloser) {
				plan = { byRules('S', false), 0.50f, 1.35f };
				if (!plan.clip && !follow) plan.clip = runCut();
				if (!plan.clip && !follow) plan.clip = pick("leap");
				if (!plan.clip && !follow) plan.clip = borrow("sprint");
				plan.lunge = 240.0f;
			}
			if (!plan.clip) plan.clip = byRules('L', false);
			if (!plan.clip && aim.target && std::abs(side) >= 135.0f) plan.clip = pick("lB");
			if (!plan.clip && aim.target && std::abs(side) > 50.0f && std::abs(side) < 135.0f) plan.clip = pick(side < 0.0f ? "lL" : "lR");
			if (!plan.clip) plan.clip = ChainClip(set, 'l', a_st.comboIndex);
			if (!gapCloser) plan.impactSec = chained ? 0.42f : 0.40f;
		}
		if (!plan.clip) plan.clip = ChainClip(set, 'l', 0);
		if (!plan.clip) {
			logger::warn("SovereignFSM: no attack clip for moveset '{}', the press is lost", set);
			return;
		}
		const bool step = IsStep(*plan.clip), evades = step && plan.clip->id.ends_with("_evade");
		const bool casts = !step && Casts(a_player, *plan.clip);  // from where one stands: no step in, no blow
		if (casts && !aim.target) {  // it flies further than a blade reaches
			aim.target = PlayerFacing::Get().AimShot(a_player, std::clamp(GetSettings().aimRange, 500.0f, 8000.0f), aim.yaw);
			bearing = aim.yaw;
			if (aim.target) {
				const auto d = aim.target->GetPosition() - a_player->GetPosition();
				dist = std::hypot(d.x, d.y);
				bearing = std::atan2(d.x, d.y);
			}
		}
		Spend(a_player, evades ? Stamina::Move::kStep : a_guardCounter ? Stamina::Move::kCounter : a_heavy ? Stamina::Move::kHeavy : Stamina::Move::kLight);

		// Two-handers and axes keep their weight
		const float weight = a_st.weaponClass == WeaponClassId::kHeavy2H ? 1.22f : a_st.weaponClass == WeaponClassId::kGreatsword2H ? 1.15f :
		                     a_st.weaponClass == WeaponClassId::kDagger ? 0.90f : 1.0f;
		// The attack speed slider and the weapon's speed act on the whole swing: wind-up, cut and recovery
		const float tempo = std::clamp(GetSettings().playerWindupSpeed, 0.50f, 1.35f) * WeaponSpeed(a_player);
		const bool authored = (step || Movesets::Spell(*plan.clip) || OwnTiming(*plan.clip)) && !a_air;
		if (authored) {
			PlayAsMade(plan, tempo);
		} else {
			if (!a_air) plan.impactSec *= weight / tempo;
			// However fast the weapon, the feet still have to cover the ground
			if (aim.target && !a_air && !casts) plan.impactSec = std::max(plan.impactSec, std::min((dist - plan.clip->idealStrikeDist) / 480.0f, 0.60f));
			plan.maxSpeed *= std::max(1.0f, tempo);
			plan.minSpeed *= std::min(1.0f, tempo);
			plan.strikeSpeed *= std::clamp(std::sqrt(tempo), 0.80f, 1.25f);
			plan.recoverSpeed *= tempo;
		}
		plan.lunge *= std::clamp(GetSettings().lungeStrength, 0.0f, 1.0f);

		a_st.lockedTargetID = aim.target ? aim.target->GetFormID() : 0;
		a_st.isHeavySwing = a_heavy;
		a_st.isCounterSwing = a_guardCounter || a_dodgeAttack;
		a_st.isPerilous = false;
		a_st.swingId++;
		a_st.hitTargetsThisSwing.clear();
		a_st.blow = -1;
		a_st.guardCounterWindow = 0.0f;
		a_st.perfectDodgeWindow = 0.0f;
		TransitionState(a_player, a_st, a_guardCounter ? CombatState::kGuardCounter : (a_dodgeAttack || a_sprint || a_air) ? CombatState::kDodgeAttack :
		                                a_heavy ? CombatState::kHeavyAttack : CombatState::kLightAttack);
		a_st.airAttack = a_air;
		a_st.sprintAttack = a_sprint;
		a_st.isShieldSwing = plan.clip->id.ends_with("_charge");
		a_st.isLimbSwing = plan.clip->id.ends_with("_kick");
		a_st.ownTiming = authored;
		a_st.evades = evades;
		SafePart(*plan.clip, authored ? tempo : 1.0f, a_st.safeFrom, a_st.safeTo);
		if (a_heavy && plan.clip->id.ends_with("_draw")) {
			a_st.chargeN = std::max(1, a_st.packPlayed);
			a_st.chargeSec = a_st.chargeWait = 0.0f;
		}
		a_st.comboResetTimer = authored ? std::max(1.15f, plan.clip->recoveryEnd / tempo + 0.35f) : 1.15f;
		a_st.comboIndex = (a_st.comboIndex + 1) % 12;
		if (a_guardCounter) logger::info("SovereignFSM: triggered TPC_GuardCounter (clip={})", plan.clip->id);

		auto req = BuildAttack(a_player, plan);
		req.air = a_air;
		// Out of lunge range: swing where the player asked instead of homing across the room
		if (aim.target && !step && !casts && dist <= (a_air ? 460.0f : req.strikeDist + plan.lunge + 60.0f)) {
			req.warpTargetID = a_st.lockedTargetID;
			// If this blow will kill, let the wind-up end where the killmove starts
			bool broken = false;
			if (!a_air && SovereignHitEngine::Get().PredictKill(aim.target, a_st, broken)) {
				req.strikeDist = SovereignPairedFinisher::Get().Plan(a_player, aim.target, broken, req.strikeDist);
			}
			// Stick to the side: go around him instead of straight in. A counter goes straight at the opening.
			if (a_in.hasMoveInput && !a_guardCounter && !a_air) {
				SetFlank(a_player, aim.target, req, Wrap(a_in.moveWorldYaw - bearing) / kDeg,
					GetSettings().flankAngleDeg * (a_sprint || gapCloser ? 0.6f : a_heavy ? 1.35f : 1.0f));
			}
		} else {
			req.useTurnTo = true;
			req.turnToYaw = (aim.target ? bearing : aim.yaw) - req.strikeYaw;
		}
		if (!IsAttack(a_st.state)) return;  // hit while we were looking for room
		if (casts) {
			AimAssist::Get().AimCast(aim.target, plan.clip->duration / std::max(0.3f, authored ? tempo : 1.0f));
			logger::info("Player casts with {}, target dist={:.0f}", plan.clip->id, aim.target ? dist : -1.0f);
		}
		if (step) logger::info("Player step {}{}, next attack from {:.2f} s on", plan.clip->id, evades ? ", an evasion" : "", plan.clip->cancelStart / tempo);
		PlayerFacing::Get().Tick(a_player, 0.0f);  // take the yaw before the first turn
		SovereignPoseDriver::Get().PlayClip(a_player, req);
	}

	// A charged attack of a pack (MCO_ChargedAttack): its start, the loop while the button is held, and an ending once it is let go.
	// What is written into the parts casts the spells and fills the charge, and the packs' conditions pick the next part by that.
	bool SovereignFSM::UpdateCharge(RE::PlayerCharacter* a_player, ActorCombatState& a_st, const InputSnapshot& a_in, const ClipData& a_clip, float a_t, float a_dt)
	{
		constexpr float kLongest = 8.0f, kReading = 0.30f;
		a_st.chargeSec += a_dt;
		// BFCO: one pose with up to three marks, and an attack for each. Let go before the first mark, it waits for that one; the third strikes by itself.
		bool  stages = false;
		int   reached = 0;
		for (const auto& a : a_clip.annotations) {
			if (a.text.size() < 17 || _strnicmp(a.text.c_str(), "BFCO_ChargeStage", 16) != 0) continue;
			if (const char c = a.text[16]; c == 'S' || c == 's') stages = true;
			else if (c >= '1' && c <= '3' && a_t >= a.time) reached = std::max(reached, c - '0');
		}
		if (stages) {
			const bool full = reached == 3 || a_t >= a_clip.duration - 0.03f;
			if (!full && (!reached || a_in.attackHeld || a_in.powerHeld)) return true;
			if (PlayChargePart(a_player, a_st, a_in, 'C', std::max(1, reached))) return true;
			if ((a_st.chargeWait += a_dt) < 2.0f * kReading) return true;
			logger::info("Player charge: the pack has no attack for stage {}", reached);
			a_st.chargeN = 0;
			return false;
		}
		const bool loop = a_clip.id.ends_with("_hold");
		if (!loop && a_t < std::min(a_clip.cancelStart, a_clip.duration - 0.02f)) return true;
		const bool held = (a_in.attackHeld || a_in.powerHeld) && a_st.chargeSec < kLongest;
		if (held && loop && a_t < a_clip.duration - 0.02f) return true;
		// A folder that is wanted for the first time is still being read: the pose waits for it, not for long
		if (held && a_st.chargeWait < kReading) {
			if (PlayChargePart(a_player, a_st, a_in, 'H', a_st.chargeN)) a_st.chargeWait = 0.0f;
			else a_st.chargeWait += a_dt;
			return true;
		}
		if (PlayChargePart(a_player, a_st, a_in, 'O', a_st.chargeN)) return true;
		if ((a_st.chargeWait += a_dt) < 2.0f * kReading) return true;
		a_st.chargeN = 0;
		return false;
	}

	std::pair<int, int> SovereignFSM::StickOnScreen(RE::PlayerCharacter* a_player, const InputSnapshot& a_in)
	{
		if (!a_in.hasMoveInput) return { 0, 0 };
		float cam = a_player->data.angle.z;
		(void)PlayerFacing::CameraYaw(cam);
		return Directions::Quarter(Wrap(a_in.moveWorldYaw - cam) / kDeg);
	}

	// Packs put a charged attack behind a light one: its first moment opens the way for it, and whoever holds the attack button gets the charge. The power
	// button leaves the light one out, so it only ever got the plain heavy. Held, it now opens that way too, as long as the plain one has not struck yet.
	bool SovereignFSM::HoldIntoCharge(RE::PlayerCharacter* a_player, ActorCombatState& a_st, const InputSnapshot& a_in, const ClipData& a_clip, float a_t)
	{
		if (!a_st.chargeTo || a_in.powerHoldSec < 0.12f || a_in.powerHoldSec + 0.05f < a_st.stateElapsed || a_t >= a_clip.impactTime - 0.01f) return false;
		if (a_st.chargeTo < 0 && a_in.powerHoldSec < std::clamp(GetSettings().heavyHoldSec, 0.12f, 0.40f) && a_t < a_clip.impactTime - 0.09f) return false;
		auto*            target = a_st.lockedTargetID ? RE::TESForm::LookupByID<RE::Actor>(a_st.lockedTargetID) : nullptr;
		Movesets::Moment moment;
		float            yaw = a_player->data.angle.z;
		if (target) {
			const auto d = target->GetPosition() - a_player->GetPosition();
			yaw = std::atan2(d.x, d.y);
		} else if (a_in.hasMoveInput) {
			yaw = a_in.moveWorldYaw;
		}
		Steer(moment, a_player, a_in, a_in.hasMoveInput ? Wrap(a_in.moveWorldYaw - yaw) / kDeg : 0.0f);
		moment.target = target;
		auto& packs = Movesets::Get();
		if (a_st.chargeTo < 0) {
			a_st.chargeTo = 0;
			const auto first = packs.Attack(a_player, a_st.weaponClass, 'L', a_st.packLight, moment, false, true);
			if (!first.clip) return false;
			int n = a_st.packHeavy;
			for (const auto& a : first.clip->annotations) {
				int next = 0;
				if (a.time <= 0.10f && NextMark(a.text, next) == 2) n = next;
			}
			moment.heavy = true;
			if (!packs.Charges(a_player, a_st.weaponClass, n, moment)) return false;
			a_st.chargeTo = n;
			const auto marks = Movesets::Opening(*first.clip);
			Loose      u;
			for (const auto& m : marks) SovereignHitEngine::EmitAnnotation(a_player, m);
		}
		moment.heavy = true;
		const auto r = packs.Attack(a_player, a_st.weaponClass, 'P', a_st.chargeTo, moment, false, true);
		return r.clip && r.clip->id.ends_with("_draw") && PlayChargePart(a_player, a_st, a_in, 'P', a_st.chargeTo);
	}

	bool SovereignFSM::PlayChargePart(RE::PlayerCharacter* a_player, ActorCombatState& a_st, const InputSnapshot& a_in, char a_part, int a_n)
	{
		if (const auto marks = SovereignPoseDriver::Get().TakeRouteMarks(a_player->GetFormID()); !marks.empty()) {
			Loose u;
			for (const auto& m : marks) SovereignHitEngine::EmitAnnotation(a_player, m);
		}
		auto* target = a_st.lockedTargetID ? RE::TESForm::LookupByID<RE::Actor>(a_st.lockedTargetID) : nullptr;
		if (target && target->IsDead()) target = nullptr;
		float yaw = a_player->data.angle.z;
		if (target) {
			const auto d = target->GetPosition() - a_player->GetPosition();
			yaw = std::atan2(d.x, d.y);
		} else if (a_in.hasMoveInput) {
			yaw = a_in.moveWorldYaw;
		}
		const float      side = a_in.hasMoveInput ? Wrap(a_in.moveWorldYaw - yaw) / kDeg : 0.0f;
		Movesets::Moment moment{ 0, false, false, true };
		Steer(moment, a_player, a_in, side);
		moment.target = target;
		const auto r = Movesets::Get().Attack(a_player, a_st.weaponClass, a_part, a_n, moment, false);
		if (!r.clip) return false;
		const bool ending = a_part != 'H', blow = !IsStep(*r.clip) && !Casts(a_player, *r.clip);
		if (ending) {  // the charge is over, what follows is an attack like any other
			a_st.packNext[0] = r.light ? r.light : 1;
			a_st.packNext[1] = r.heavy ? r.heavy : 1;
			a_st.swingId++;
			a_st.hitTargetsThisSwing.clear();
			a_st.blow = -1;
			TransitionState(a_player, a_st, CombatState::kHeavyAttack);
			if (a_st.state != CombatState::kHeavyAttack) return true;
			a_st.isLimbSwing = r.clip->id.ends_with("_kick");
		}
		const float tempo = std::clamp(GetSettings().playerWindupSpeed, 0.50f, 1.35f) * WeaponSpeed(a_player);
		AttackPlan  plan;
		plan.clip = r.clip;
		plan.lunge = blow ? 160.0f * std::clamp(GetSettings().lungeStrength, 0.0f, 1.0f) : 0.0f;
		PlayAsMade(plan, tempo);
		a_st.ownTiming = true;
		a_st.comboResetTimer = std::max(1.15f, r.clip->recoveryEnd / tempo + 0.35f);
		auto req = BuildAttack(a_player, plan);
		if (ending) SafePart(*r.clip, tempo, a_st.safeFrom, a_st.safeTo);
		if (blow && target) req.warpTargetID = target->GetFormID();
		else {
			req.useTurnTo = true;
			req.turnToYaw = yaw - req.strikeYaw;
		}
		if (!blow && !target) {
			target = PlayerFacing::Get().AimShot(a_player, std::clamp(GetSettings().aimRange, 500.0f, 8000.0f), req.turnToYaw);
			if (target) {
				const auto d = target->GetPosition() - a_player->GetPosition();
				req.turnToYaw = std::atan2(d.x, d.y);
			}
			req.turnToYaw -= req.strikeYaw;
		}
		if (!blow) AimAssist::Get().AimCast(target, r.clip->duration / std::max(0.3f, tempo));
		if (a_part == 'P') {
			a_st.chargeN = std::max(1, r.n);
			a_st.chargeSec = a_st.chargeWait = 0.0f;
			logger::info("Player charge begins, the power button is held: {}", r.clip->id);
		} else if (ending) logger::info("Player charge let go after {:.2f} s: {}", a_st.chargeSec, r.clip->id);
		SovereignPoseDriver::Get().PlayClip(a_player, req);
		return true;
	}

	// Where should a sideways attack end? At strike distance, moved around the target towards the side the stick points to, as far as the
	// time with free feet, the walls and the ground allow. Without a useful arc the attack stays an ordinary one.
	void SovereignFSM::SetFlank(RE::PlayerCharacter* a_player, RE::Actor* a_target, PosePlayRequest& a_req, float a_sideDeg, float a_arcDeg) const
	{
		const float side = std::abs(a_sideDeg);
		const auto  smooth = [](float lo, float hi, float v) {
			const float x = std::clamp((v - lo) / (hi - lo), 0.0f, 1.0f);
			return x * x * (3.0f - 2.0f * x);
		};
		float           arc = a_arcDeg * smooth(20.0f, 65.0f, side) * (1.0f - smooth(120.0f, 150.0f, side));
		constexpr float kLeast = 8.0f, kFreeSpeed = 330.0f;
		if (arc < kLeast) return;

		const auto  me = a_player->GetPosition(), him = a_target->GetPosition();
		const float dx = him.x - me.x, dy = him.y - me.y, dist = std::max(1.0f, std::hypot(dx, dy));
		const float ux = dx / dist, uy = dy / dist, sign = a_sideDeg < 0.0f ? -1.0f : 1.0f;
		const float reach = kFreeSpeed * SovereignPoseDriver::FreeFootTime(a_req);
		float       ex = 0.0f, ey = 0.0f, path = 0.0f;
		const auto  spot = [&] {
			const float c = std::cos(arc * kDeg), s = std::sin(arc * kDeg) * sign;
			ex = -c * ux + s * uy;
			ey = -c * uy - s * ux;
			path = std::hypot(dx + ex * a_req.strikeDist, dy + ey * a_req.strikeDist);
		};
		for (spot(); path > reach; spot()) {
			if ((arc *= 0.8f) < kLeast) return;
		}
		// Room for it? No wall or other body on the way, and ground under the last step
		for (int tries = 0;; ++tries) {
			const RE::NiPoint3 end{ him.x + ex * a_req.strikeDist, him.y + ey * a_req.strikeDist, me.z };
			const float        lx = (end.x - me.x) / std::max(path, 1.0f), ly = (end.y - me.y) / std::max(path, 1.0f);
			float              f = 1.0f;
			Loose              u;
			const bool         blocked = ProbeRay(a_player, { me.x, me.y, me.z + 60.0f }, { end.x + lx * 24.0f, end.y + ly * 24.0f, me.z + 60.0f }, f);
			const bool         ground = ProbeRay(a_player, { end.x, end.y, end.z + 60.0f }, { end.x, end.y, end.z - 90.0f }, f);
			if (!blocked && ground) break;
			if (tries == 1 || (arc *= 0.5f) < kLeast) {
				logger::info("Player flank: no room ({}), straight in", blocked ? "blocked" : "no ground");
				return;
			}
			spot();
		}
		a_req.flank = true;
		a_req.flankX = ex;
		a_req.flankY = ey;
		a_req.maxLunge += 70.0f * std::clamp(GetSettings().lungeStrength, 0.0f, 1.0f);
		logger::info("Player flank: stick {:.0f} deg off, {:.0f} deg around the target, path {:.0f} of {:.0f}", a_sideDeg, arc * sign, path, reach);
	}

	constexpr float kAirStrikeHeight = 18.0f;  // feet above the ground when a light jump attack lands its blow

	void SovereignFSM::TrackAir(RE::PlayerCharacter* a_player, float a_dt)
	{
		const bool mid = a_player->IsInMidair();
		_air.landed = _air.on && !mid;
		if (!mid) {
			_air = AirTime{ .landed = _air.landed, .jumped = _air.landed && _air.jumped, .gravity = _air.gravity };
			return;
		}
		alignas(16) float v[4]{};
		if (auto* ctrl = a_player->GetCharController()) {
			RE::hkVector4 hv{};
			ctrl->GetLinearVelocityImpl(hv);
			_mm_store_ps(v, hv.quad);
		}
		const float vz = v[2] * 69.99125f;
		if (_air.on && a_dt > 0.002f) {
			const float g = (_air.vz - vz) / a_dt;
			if (g > 250.0f && g < 2500.0f) _air.gravity += 0.15f * (g - _air.gravity);
		}
		// Sinking slowly without speeding up: something else carries the player (a paraglider, a levitation spell). That is not a jump.
		if (_air.on && a_dt > 0.002f) _air.carried = vz < 40.0f && vz > -450.0f && (_air.vz - vz) / a_dt < 0.35f * _air.gravity ? _air.carried + a_dt : 0.0f;
		_air.on = true;
		_air.sec += a_dt;
		_air.vz = vz;
		if (vz > 120.0f || _air.sec > 0.15f) _air.jumped = true;
		const float h = HeightAboveGround(a_player, 1500.0f);
		const auto  fall = [&](float a_h) { return a_h <= 0.0f && vz <= 0.0f ? 0.0f : (vz + std::sqrt(std::max(0.0f, vz * vz + 2.0f * _air.gravity * a_h))) / _air.gravity; };
		_air.toGround = fall(h);
		_air.toStrike = fall(h - kAirStrikeHeight);
	}

	// Seconds until a jump attack should land its blow
	// With somebody below, a light one also waits until the blade can reach him; swinging at nobody it does not hang in the air for long.
	float SovereignFSM::AirImpactSec(bool a_heavy, bool a_target) const
	{
		return a_heavy ? std::clamp(_air.toGround + 0.02f, 0.42f, 1.60f) : std::clamp(_air.toStrike, 0.36f, a_target ? 1.60f : 0.75f);
	}

	void SovereignFSM::StartPlayerBash(RE::PlayerCharacter* a_player, ActorCombatState& a_st, const InputSnapshot& a_in)
	{
		if (!CanAfford(a_player, Stamina::Move::kBash)) {
			RE::HUDMenu::FlashMeter(RE::ActorValue::kStamina);
			return;
		}
		a_st.weaponClass = ClassifyWeapon(a_player);
		const bool two = a_st.weaponClass == WeaponClassId::kGreatsword2H || a_st.weaponClass == WeaponClassId::kHeavy2H;
		const auto aim = PlayerFacing::Get().AimAttack(a_player, a_in, 260.0f);
		// The bash of an installed pack for this weapon, else the game's
		Movesets::Moment moment;
		moment.bash = true;
		moment.target = aim.target;
		const auto* clip = Movesets::Get().Attack(a_player, a_st.weaponClass, 'B', 1, moment, false).clip;
		const bool  packs = clip != nullptr;
		if (!clip) clip = Find(HasShield(a_player) ? "bash_shield" : two ? "bash_2h" : "bash_1h");
		if (!clip) return;
		Spend(a_player, Stamina::Move::kBash);
		a_st.lockedTargetID = aim.target ? aim.target->GetFormID() : 0;
		a_st.isHeavySwing = a_st.isCounterSwing = a_st.isPerilous = false;
		a_st.swingId++;
		a_st.hitTargetsThisSwing.clear();
		a_st.blow = -1;
		TransitionState(a_player, a_st, CombatState::kBash);

		AttackPlan plan{ clip, 0.22f, 1.3f };
		if (packs) {  // as it was made, a little quicker: a bash answers something
			const float tempo = GetSettings().keepAnimatorTiming ? 1.0f : 1.15f;
			PlayAsMade(plan, tempo);
			if (!GetSettings().keepAnimatorTiming) plan.impactSec = std::min(plan.impactSec, 0.42f), plan.maxSpeed = 1.6f;
		}
		a_st.ownTiming = packs;
		plan.lunge = 110.0f * std::clamp(GetSettings().lungeStrength, 0.0f, 1.0f);
		auto req = BuildAttack(a_player, plan);
		if (aim.target) {
			req.warpTargetID = a_st.lockedTargetID;
		} else {
			req.useTurnTo = true;
			req.turnToYaw = aim.yaw;
		}
		SovereignPoseDriver::Get().PlayClip(a_player, req);
		logger::info("SovereignFSM: player BASH started (clip={})", clip->id);
	}

	void SovereignFSM::StartPlayerDodge(RE::PlayerCharacter* a_player, ActorCombatState& a_st, const InputSnapshot& a_in, bool a_roll)
	{
		if (a_st.dodgeCooldown > 0.0f) return;
		const auto price = a_roll ? Stamina::Move::kRoll : Stamina::Move::kStep;
		if (!CanAfford(a_player, price)) {
			RE::HUDMenu::FlashMeter(RE::ActorValue::kStamina);  // a button that does nothing has to say why
			logger::info("Dodge refused: {:.0f} stamina left", GetActorStamina(a_player));
			return;
		}
		const float yaw = a_player->data.angle.z;
		const char* dir = a_roll ? "f" : "b";  // neutral: step back, roll through
		float       residual = 0.0f;
		int         slot = 0;
		if (a_in.hasMoveInput) {
			static constexpr const char* kDirs[8] = { "f", "rf", "r", "rb", "b", "lb", "l", "lf" };
			const float rel = Wrap(a_in.moveWorldYaw - yaw);
			const int   idx = static_cast<int>(std::lround(rel / (kPi / 4.0f)));
			slot = (idx + 8) % 8;
			dir = kDirs[slot];
			residual = Wrap(rel - static_cast<float>(idx) * kPi / 4.0f);  // up to 22.5 deg: turned into the dodge so it goes exactly where the stick points
		}
		auto&       packs = Movesets::Get();
		const auto  kind = a_roll ? Movesets::kRoll : Movesets::kStep;
		const auto  id = [&](const char* a_dir) { return std::string(a_roll ? "dodge_roll_" : "dodge_step_") + a_dir; };
		const auto* clip = packs.FromPack(kind, id(dir), a_player);
		if (!clip && a_roll && slot % 2 == 1 && SovereignInput::Get().ShouldOwnPlayerCombat()) {
			// The pack only rolls four ways: roll forward or back and turn the body by the missing 45 degrees
			const bool back = slot == 3 || slot == 5;
			if ((clip = packs.FromPack(kind, id(back ? "b" : "f"), a_player))) residual += (slot == 1 || slot == 5 ? 45.0f : -45.0f) * kDeg;
		}
		if (!clip) clip = Find(id(dir));
		if (!clip) return;
		Spend(a_player, price);
		a_st.dodgeChainTimer = a_roll ? 0.0f : 0.60f;
		a_st.dodgeCooldown = a_roll ? 0.20f : 0.08f;
		a_st.perfectDodgeWindow = std::max(0.35f, GetSettings().perfectDodgeWindowSec + 0.28f);
		TransitionState(a_player, a_st, a_roll ? CombatState::kDodgeRoll : CombatState::kDodgeStep);

		PosePlayRequest req;
		req.clip = clip;
		req.speed = a_roll ? 1.05f : 1.15f;
		req.blendHalfLife = 0.06f;
		req.impactTime = req.trackUntil = 0.14f;
		req.useTurnTo = SovereignInput::Get().ShouldOwnPlayerCombat();  // with a bow or a spell the body is what aims: it keeps its direction
		req.turnToYaw = yaw + residual;
		SovereignPoseDriver::Get().PlayClip(a_player, req);
		SovereignHitEngine::PlayDodgeSound(a_player, a_roll);
	}

	void SovereignFSM::PlayGuard(RE::Actor* a_actor, const ActorCombatState& a_st)
	{
		const bool  gs = a_st.weaponClass == WeaponClassId::kGreatsword2H, hw = a_st.weaponClass == WeaponClassId::kHeavy2H;
		const auto* clip = Find(HasShield(a_actor) ? "guard_shield" : hw ? "guard_2hw" : gs ? "guard_2h" : "guard_1h");
		if (!clip) clip = Find("guard_1h");
		if (!clip) return;
		PosePlayRequest req;
		req.clip = clip;
		req.looping = true;
		req.upperBodyOnly = true;
		req.gamePose = a_st.guardPose.Game();
		req.blendHalfLife = a_actor->IsPlayerRef() ? 0.075f : 0.09f;
		req.extractRootMotion = false;
		SovereignPoseDriver::Get().PlayClip(a_actor, req);
	}

	void SovereignFSM::StartPlayerBlock(RE::PlayerCharacter* a_player, ActorCombatState& a_st)
	{
		SovereignInput::Get().ClearAttackIntents();  // a stale click must not cancel the guard that was just raised
		SovereignInput::Get().EndSprintForGuard();
		a_st.weaponClass = ClassifyWeapon(a_player);
		const int lost = a_st.guardTaps.Raise(GetSettings().parrySpam);
		a_st.blockStartElapsed = GuardTaps::Age(lost, GetSettings().perfectParrySec, GetSettings().normalParrySec);
		if (lost) logger::info("Player guard: {} short ones before it met nothing, so {}", a_st.guardTaps.wasted, lost == 1 ? "no perfect parry" : "no parry");
		TransitionState(a_player, a_st, CombatState::kBlockGuard);
		if (!a_st.vanillaBlockMirrored) {
			Afterwards([a_player] { a_player->NotifyAnimationGraph("blockStart"); });
			a_st.vanillaBlockMirrored = _ourGuard = true;
			a_st.guardPose = {};
			a_st.guardWatch.NewGuard();
		}
		PlayGuard(a_player, a_st);
	}

	// Bow, crossbow, staff or spells in hand: the game does everything except the dodge. A drawn bow stays drawn through it.
	void SovereignFSM::TickRangedDodge(RE::PlayerCharacter* a_player, float a_dt)
	{
		auto& input = SovereignInput::Get();
		auto& st = _states[a_player->GetFormID()];
		st.formID = a_player->GetFormID();
		st.stateElapsed += a_dt;
		for (float* t : { &st.dodgeChainTimer, &st.dodgeCooldown, &st.perfectDodgeWindow, &st.poise }) *t = std::max(0.0f, *t - a_dt);
		if (st.state == CombatState::kPairedFinisher || SovereignPairedFinisher::Get().IsPending()) return input.NoteDodge("a killmove");

		const bool step = st.state == CombatState::kDodgeStep, roll = st.state == CombatState::kDodgeRoll;
		if (st.state != CombatState::kLocomotion && !step && !roll) TransitionState(a_player, st, CombatState::kLocomotion);
		const bool free = st.state == CombatState::kLocomotion || (step && st.stateElapsed >= 0.26f) || (roll && st.stateElapsed >= 0.46f);
		if (free && !a_player->IsInMidair() && input.ConsumeSpecificIntent(CombatIntent::kDodge)) {
			StartPlayerDodge(a_player, st, input.GetSnapshot(), step || st.dodgeChainTimer > 0.0f);
			PublishGraphVars(a_player, st);
			return;
		}
		if (!step && !roll) return;
		float           t = 0.0f, dur = 0.0f;
		bool            finished = false;
		const ClipData* clip = nullptr;
		const bool      playing = SovereignPoseDriver::Get().GetPlaybackStatus(a_player->GetFormID(), t, dur, finished, clip);
		const bool      moving = input.GetSnapshot().hasMoveInput;
		if (!playing || finished || st.stateElapsed >= (step ? (moving ? 0.40f : 0.56f) : (moving ? 0.62f : 0.78f))) TransitionState(a_player, st, CombatState::kLocomotion, 0.10f);
		PublishGraphVars(a_player, st);
	}

	// Two things that may never outlast their reason, because both keep every blow away from the player. A guard: a game loaded in the middle of a
	// block, or somebody else ending it, left the graph saying "blocking" with nobody holding a guard. And the state of a killmove that is over.
	void SovereignFSM::KeepPlayerHonest(RE::PlayerCharacter* a_player, bool a_gameBlocks, float a_dt)
	{
		const auto it = _states.find(a_player->GetFormID());
		const bool guard = it != _states.end() && it->second.vanillaBlockMirrored;
		_strayGuard = _ourGuard && !guard ? _strayGuard + a_dt : 0.0f;
		if (_strayGuard > 0.25f) {
			_ourGuard = false;
			_strayGuard = 0.0f;
			if (a_gameBlocks) {
				logger::warn("Player: the game still blocked for a guard of ours that is long down, ended it");
				Afterwards([a_player] {
					a_player->SetGraphVariableBool("IsBlocking", false);
					a_player->NotifyAnimationGraph("blockStop");
				});
			}
		}
		if (it != _states.end() && it->second.state == CombatState::kPairedFinisher && !SovereignPairedFinisher::Get().IsActive() && !SovereignPairedFinisher::Get().IsPending()) {
			it->second.stateElapsed += a_dt;
			if (it->second.stateElapsed < 0.30f) return;
			logger::warn("Player: still in a killmove that is over, ended it");
			TransitionState(a_player, it->second, CombatState::kLocomotion, 0.14f);
		}
	}

	void SovereignFSM::TickPlayer(RE::PlayerCharacter* a_player, float a_dt)
	{
		if (!a_player || !ClipBank::Get().IsLoaded()) return;
		auto& input = SovereignInput::Get();
		TrackAir(a_player, a_dt);
		bool gameBlocks = false;
		a_player->GetGraphVariableBool("IsBlocking", gameBlocks);
		Hold l(*this);
		KeepPlayerHonest(a_player, gameBlocks, a_dt);
		if (!input.ShouldOwnPlayerCombat() && input.ShouldOwnDodge()) {
			TickRangedDodge(a_player, a_dt);
			return;
		}
		if (!input.ShouldOwnPlayerCombat()) {
			auto it = _states.find(a_player->GetFormID());
			if (it != _states.end() && it->second.state != CombatState::kLocomotion && it->second.state != CombatState::kPairedFinisher) {
				TransitionState(a_player, it->second, CombatState::kLocomotion);
			}
			return;
		}
		const InputSnapshot in = input.GetSnapshot();
		auto& st = _states[a_player->GetFormID()];
		st.formID = a_player->GetFormID();
		st.stateElapsed += a_dt;
		for (float* t : { &st.comboResetTimer, &st.dodgeChainTimer, &st.dodgeCooldown, &st.guardCounterWindow,
				 &st.perfectDodgeWindow, &st.postureBreakCooldown, &st.poise }) {
			*t = std::max(0.0f, *t - a_dt);
		}
		if (st.state == CombatState::kBlockHit || st.state == CombatState::kParryDeflect || st.state == CombatState::kBlockGuard) st.blockStartElapsed += a_dt;
		// How the arms hang without a guard, to tell later whether the game has raised one. Not right after a block: they are still on their way down.
		const auto arms = [&] { return 2 * static_cast<int>(ClassifyWeapon(a_player)) + (HasShield(a_player) ? 1 : 0); };
		st.sinceBlock = gameBlocks ? 0.0f : st.sinceBlock + a_dt;
		st.guardTaps.Tick(a_dt);
		const float theirs = st.gameGuardSec;
		st.gameGuardSec = gameBlocks && !_ourGuard ? st.gameGuardSec + a_dt : 0.0f;
		// The key of another mod raises a guard that can parry too, so tapping that one costs the same
		if (theirs >= 0.08f && st.gameGuardSec <= 0.0f && !_ourGuard) st.guardTaps.Lower(theirs, GetSettings().perfectParrySec, GetSettings().normalParrySec, GetSettings().parryCooldownSec);
		else if (theirs <= 0.0f && st.gameGuardSec > 0.0f) st.guardLate = GuardTaps::Age(st.guardTaps.Raise(GetSettings().parrySpam), GetSettings().perfectParrySec, GetSettings().normalParrySec);
		if (st.state == CombatState::kLocomotion && st.sinceBlock >= 0.6f && !a_player->IsInMidair() && !a_player->AsActorState()->IsSprinting()) {
			st.guardWatch.Rest(a_dt, arms(), SovereignPoseDriver::Get().GameHands());
		}

		const auto& cfg = GetSettings();
		st.maxPosture = std::max(40.0f, cfg.basePosturePool);
		if (st.postureRegenDelay > 0.0f) st.postureRegenDelay -= a_dt;
		else st.posture = std::min(st.maxPosture, st.posture + st.maxPosture * cfg.postureRegenPctPerSec * a_dt);

		if (st.state == CombatState::kPairedFinisher) {
			input.NoteDodge("a killmove");
			PublishGraphVars(a_player, st);
			return;
		}
		// Another mod staggers the player: no way out of it but its end. Presses wait in the buffer, a dodge until that end.
		if (Poise::Others() && Poise::Reeling(a_player)) {
			input.NoteDodge("staggered, and another mod decides how long", true);
			if (st.state == CombatState::kGuardBroken) ResetPostureAfterBreak(a_player->GetFormID());
			if (st.state != CombatState::kLocomotion) TransitionState(a_player, st, CombatState::kLocomotion, 0.06f);
			PublishGraphVars(a_player, st);
			return;
		}

		float           t = 0.0f, dur = 0.0f;
		bool            finished = false;
		const ClipData* clip = nullptr;
		const bool      playing = SovereignPoseDriver::Get().GetPlaybackStatus(a_player->GetFormID(), t, dur, finished, clip);
		const bool      attack = IsAttack(st.state), bash = st.state == CombatState::kBash;
		UpdateHitWindow(a_player, st, (attack || bash) && playing ? clip : nullptr, t, bash);

		// The blow that kills has landed and a killmove follows within half a second. The body belongs to that now: no chaining,
		// blocking or walking out of it. Presses stay in the buffer.
		if (SovereignPairedFinisher::Get().IsPending()) {
			input.NoteDodge("the killing blow, a killmove follows");
			PublishGraphVars(a_player, st);
			return;
		}

		const float impact = clip ? clip->impactTime : 0.0f;
		// An animation with several cuts is not left by chaining or walking before its last one has landed. Block and dodge still cancel.
		const float lastImpact = clip && attack && cfg.multiHit ? Blows::Of(*clip).back().impact : impact;
		const float cutsDone = lastImpact > impact + 0.01f ? lastImpact + 0.05f : 0.0f;
		// Recovery before the next swing: about two thirds of a second per light, a longer breath after every third hit and after heavies.
		// Block and dodge are not affected, they cancel 0.08 s after impact as before.
		const float chainAt = !clip ? 0.0f : std::max(cutsDone, st.ownTiming ? std::max(clip->cancelStart, impact + 0.02f) :
			impact + (st.isHeavySwing || st.state == CombatState::kGuardCounter ? 0.36f : st.comboIndex % 3 == 0 ? 0.42f : 0.26f));
		const bool  bashDone = bash && (st.ownTiming ? !clip || t >= impact + 0.10f : st.stateElapsed >= 0.25f);  // a pack's bash lands when it lands
		const bool  beforeHit = attack && clip && t < clip->strikeStart + 0.02f;
		const bool  afterHit = attack && (!clip || t >= impact + 0.08f);

		const bool canDefend = st.state == CombatState::kLocomotion || st.state == CombatState::kBlockGuard ||
			bashDone || (st.state == CombatState::kBlockHit && st.stateElapsed >= 0.06f) ||
			(st.state == CombatState::kParryDeflect && st.stateElapsed >= 0.06f) || (st.state == CombatState::kStagger && st.stateElapsed >= 0.16f) ||
			(st.state == CombatState::kGuardBroken && st.stateElapsed >= 0.40f) || beforeHit || afterHit ||
			(st.state == CombatState::kDodgeStep && st.stateElapsed >= 0.26f) || (st.state == CombatState::kDodgeRoll && st.stateElapsed >= 0.46f);
		const bool canAttack = st.state == CombatState::kLocomotion || st.state == CombatState::kBlockGuard ||
			bashDone || (st.state == CombatState::kBlockHit && st.stateElapsed >= 0.08f) ||
			(st.state == CombatState::kParryDeflect && st.stateElapsed >= 0.05f) || (st.state == CombatState::kStagger && st.stateElapsed >= 0.24f) ||
			(attack && (!clip || t >= chainAt)) || (st.state == CombatState::kDodgeStep && st.stateElapsed >= 0.24f) ||
			(st.state == CombatState::kDodgeRoll && st.stateElapsed >= 0.40f);

		// ---- off the ground ----
		if (_air.landed && in.blockHeld && st.state == CombatState::kLocomotion) input.QueueIntent(CombatIntent::kBlock);
		if (st.airAttack && attack && clip && t < clip->strikeStart) {
			// The wind-up holds its top until the ground is close, and lets go at once on touchdown
			SovereignPoseDriver::Get().RetimeImpact(a_player->GetFormID(), !_air.on ? 0.0f : st.isHeavySwing ? _air.toGround + 0.02f :
				st.lockedTargetID ? _air.toStrike : std::min(_air.toStrike, std::max(0.0f, 0.75f - st.stateElapsed)));
			if (_air.on && !st.isHeavySwing && st.stateElapsed <= 0.32f && input.ConsumeSpecificIntent(CombatIntent::kHeavyAttack)) {
				StartPlayerAttack(a_player, st, in, true, false, false, false, true);  // held: the leaping heavy instead
				PublishGraphVars(a_player, st);
				return;
			}
		}
		if (_air.on && _air.jumped) {
			if (st.state != CombatState::kLocomotion && !st.airAttack) {
				// Jumped out of something else. An attack that had barely begun was meant for the jump.
				if (attack && beforeHit && st.stateElapsed < 0.28f) input.QueueIntent(st.isHeavySwing ? CombatIntent::kHeavyAttack : CombatIntent::kLightAttack);
				TransitionState(a_player, st, CombatState::kLocomotion, 0.10f);
			}
			if (st.state == CombatState::kLocomotion && !_air.used && _air.carried < 0.15f) {
				const bool heavy = input.ConsumeSpecificIntent(CombatIntent::kHeavyAttack) || input.ConsumeSpecificIntent(CombatIntent::kSkill);
				if (heavy || input.ConsumeSpecificIntent(CombatIntent::kLightAttack)) {
					_air.used = true;
					input.EndSprintForAttack();
					StartPlayerAttack(a_player, st, in, heavy, false, false, false, true);
					logger::info("Player jump attack ({}): ground in {:.2f} s, speed up {:.0f}, gravity {:.0f}", heavy ? "heavy" : "light", _air.toGround, _air.vz, _air.gravity);
					// `playing` above is from before this attack: looking at it now would end the attack in the frame it starts
					PublishGraphVars(a_player, st);
					return;
				}
			}
			// Block, dodge and bash wait for the ground
			input.NoteDodge("in the air", true);
			if (st.airAttack && (!playing || finished || (clip && t >= clip->recoveryEnd))) TransitionState(a_player, st, CombatState::kLocomotion, 0.14f);
			PublishGraphVars(a_player, st);
			return;
		}

		// Holding the button turns the light into a heavy while it is still winding up, out of a sprint or a dodge as well
		const bool light = st.state == CombatState::kLightAttack || (st.state == CombatState::kDodgeAttack && !st.airAttack && !st.isHeavySwing);
		if (light && clip && t < impact - 0.02f && st.stateElapsed <= std::max(0.28f, cfg.heavyHoldSec + 0.08f) && input.ConsumeSpecificIntent(CombatIntent::kHeavyAttack)) {
			StartPlayerAttack(a_player, st, in, true, false, false, st.sprintAttack);
			PublishGraphVars(a_player, st);
			return;
		}

		if (st.state == CombatState::kHeavyAttack && playing && clip && !st.chargeN && !st.airAttack && !st.sprintAttack && HoldIntoCharge(a_player, st, in, *clip, t)) {
			PublishGraphVars(a_player, st);
			return;
		}

		auto next = input.PeekIntent();
		// Holding the button goes on with light attacks, one as soon as the last one lets it
		if (next == CombatIntent::kNone && cfg.holdAttack == 1 && in.attackHeld && !in.blockHeld && in.attackHoldSec >= 0.20f && canAttack) next = CombatIntent::kLightAttack;
		if (!canDefend) {
			input.NoteDodge(attack ? "the blow is landing" : bash ? "the bash is landing" : st.state == CombatState::kGuardBroken ? "the guard was just broken" :
				st.state == CombatState::kDodgeStep || st.state == CombatState::kDodgeRoll ? "still in the last dodge" : "a hit just landed",
				st.state == CombatState::kGuardBroken);
		}
		// Attack while the guard is still held is a bash, except in the window after a parry or block: there it is the counter.
		// It used to bash every time, so holding block a moment too long ate the riposte.
		const bool counterReady = st.guardCounterWindow > 0.0f;
		if (next == CombatIntent::kBash && counterReady && canAttack) {
			input.ConsumeSpecificIntent(CombatIntent::kBash);
			StartPlayerAttack(a_player, st, in, false, true, false, false);
			PublishGraphVars(a_player, st);
			return;
		}
		if (next == CombatIntent::kBlock && canDefend) {
			input.ConsumeSpecificIntent(CombatIntent::kBlock);
			StartPlayerBlock(a_player, st);
			PublishGraphVars(a_player, st);
			return;
		}
		if (next == CombatIntent::kBash && canDefend) {
			input.ConsumeSpecificIntent(CombatIntent::kBash);
			StartPlayerBash(a_player, st, in);
			PublishGraphVars(a_player, st);
			return;
		}
		if (next == CombatIntent::kDodge && canDefend) {
			input.ConsumeSpecificIntent(CombatIntent::kDodge);
			StartPlayerDodge(a_player, st, in, st.state == CombatState::kDodgeStep || st.dodgeChainTimer > 0.0f);
			PublishGraphVars(a_player, st);
			return;
		}
		if (st.chargeN > 0 && attack && clip && UpdateCharge(a_player, st, in, *clip, t, a_dt)) {
			PublishGraphVars(a_player, st);
			return;
		}
		const bool skill = next == CombatIntent::kSkill;
		const bool wantAttack = next == CombatIntent::kHeavyAttack || next == CombatIntent::kLightAttack || skill;
		if (wantAttack && canAttack && (st.state != CombatState::kBlockGuard || !in.blockHeld || counterReady || skill)) {
			input.ConsumeSpecificIntent(next);
			const bool heavy = next == CombatIntent::kHeavyAttack || skill;
			const bool counter = counterReady && !heavy;
			const bool dodgeAtk = !counter && !heavy && (st.state == CombatState::kDodgeStep || st.state == CombatState::kDodgeRoll || st.perfectDodgeWindow > 0.0f);
			const bool sprint = !counter && !dodgeAtk && !skill && st.state == CombatState::kLocomotion &&
				(input.IsSprintingOverride() || a_player->AsActorState()->IsSprinting());
			if (sprint) input.EndSprintForAttack();
			StartPlayerAttack(a_player, st, in, heavy, counter, dodgeAtk, sprint, false, skill);
			PublishGraphVars(a_player, st);
			return;
		}

		if (st.state == CombatState::kBlockGuard) {
			if (!in.blockHeld || input.IsSprintingOverride()) {
				st.guardTaps.Lower(st.stateElapsed, cfg.perfectParrySec, cfg.normalParrySec, cfg.parryCooldownSec);
				TransitionState(a_player, st, CombatState::kLocomotion);
			} else if (st.guardPose.Step(a_dt, gameBlocks, gameBlocks && st.guardWatch.Up(a_dt, arms(), SovereignPoseDriver::Get().GameHands()))) {
				SovereignPoseDriver::Get().ShowGamePose(a_player, st.guardPose.Game());
				if (st.guardPose.Alone()) Afterwards([a_player] { a_player->SetGraphVariableBool("IsBlocking", true); });  // the graph does not say it, so we do: other mods ask for it
				logger::info("Player guard after {:.2f} s: {}", st.stateElapsed, st.guardPose.Game() ? "the block pose of the game and its replacers" :
					st.guardPose.Alone() ? "the game does not block, our own pose" : std::format("the game blocks but lets the arms hang ({:.0f} units from the usual), our own pose, {}", st.guardWatch.Away(), in.hasMoveInput ? "moving" : "standing"));
			}
			PublishGraphVars(a_player, st);
			return;
		}

		if (st.state != CombatState::kLocomotion) {
			// The stick takes over as soon as the cut is done; otherwise leave before the clip freezes in its follow-through
			const bool moveOut = in.hasMoveInput && ((attack && clip && t >= (st.ownTiming ? chainAt : std::max(cutsDone, impact + (st.isHeavySwing ? 0.30f : 0.20f)))) ||
				((st.state == CombatState::kParryDeflect || st.state == CombatState::kBlockHit) && !in.blockHeld && st.stateElapsed >= 0.20f) ||
				(st.state == CombatState::kDodgeStep && st.stateElapsed >= 0.40f) || (st.state == CombatState::kDodgeRoll && st.stateElapsed >= 0.62f));
			const bool over = !playing || finished || (attack && clip && t >= clip->recoveryEnd) || (st.stateLimit > 0.0f && st.stateElapsed >= st.stateLimit) ||
				(bash && (st.ownTiming ? st.stateElapsed >= 1.6f || (clip && t >= clip->recoveryEnd) : st.stateElapsed >= 0.46f)) || (st.state == CombatState::kDodgeStep && st.stateElapsed >= 0.56f) ||
				(st.state == CombatState::kDodgeRoll && st.stateElapsed >= 0.78f) || (st.state == CombatState::kParryDeflect && st.stateElapsed >= 0.40f) ||
				(st.state == CombatState::kBlockHit && st.stateElapsed >= 0.34f);
			if (moveOut || over) {
				if (st.state == CombatState::kGuardBroken) {
					st.posture = st.maxPosture;
					st.postureBreakCooldown = 2.0f;
				}
				if (in.blockHeld && st.state != CombatState::kDodgeRoll) {
					const float age = st.blockStartElapsed;
					const bool  wasGuard = st.state == CombatState::kBlockHit || st.state == CombatState::kParryDeflect;
					StartPlayerBlock(a_player, st);
					if (wasGuard) {
						st.blockStartElapsed = std::max(age, std::max(cfg.perfectParrySec, cfg.normalParrySec) + 0.01f);  // a held guard does not earn a fresh parry window
						st.guardTaps.Blocked();
					}
				} else {
					TransitionState(a_player, st, CombatState::kLocomotion, attack ? 0.14f : 0.10f);
				}
			}
		}
		PublishGraphVars(a_player, st);
	}

	// ---- NPCs ------------------------------------------------------------------------------------------------------------

	float SovereignFSM::NPCCommitRange(RE::Actor* a_npc)
	{
		const auto  wc = ClassifyWeapon(a_npc);
		const auto* c = ChainClip(MovesetFor(a_npc, wc), 'l', 0);
		return (c ? c->idealStrikeDist : 95.0f) + 165.0f;
	}

	void SovereignFSM::PlayNPCSwing(RE::Actor* a_npc, RE::Actor* a_target, ActorCombatState& a_st, SwingKind a_kind, float a_impact)
	{
		const std::string set = MovesetFor(a_npc, a_st.weaponClass);
		const bool        a_heavy = a_kind == SwingKind::kHeavy, run = a_kind == SwingKind::kGapClose;
		const ClipData*   clip = run && HasShield(a_npc) ? Find(set + "_charge") : nullptr;
		if (run && !clip) clip = Find(set + "_sprint");
		// Load orders hand enemies all sorts of weapon speeds. A little of it shows, but no blow may land faster than one can react.
		const float raw = WeaponSpeed(a_npc), tempo = std::clamp(raw, 0.75f, 1.10f);
		// A reaction takes a quarter of a second, a parry has to be pressed before the blow: these are floors, whatever sliders and weapons say.
		const float least = a_heavy ? 0.90f : run ? 0.76f : a_kind == SwingKind::kQuick ? 0.52f : a_st.chained ? 0.56f : 0.66f;
		if (run && (!clip || SlowestImpact(*clip) < least - 0.12f)) {
			if (const auto* leap = Find(set + "_leap")) clip = leap;
		}
		if (run && !clip) clip = Find(BaseMoveset(a_st.weaponClass) + "_sprint");
		if (!a_st.chained) a_st.packNext[0] = a_st.packNext[1] = 1;
		Movesets::Moment moment{ 0, false, a_kind == SwingKind::kQuick, a_heavy };
		moment.sprint = run;
		moment.target = a_target;
		if (const auto* c = FromRules(a_npc, a_st, run ? 'S' : a_heavy ? 'P' : 'L', moment, false); c && SlowestImpact(*c) >= least - 0.12f) clip = c;
		if (!clip) {
			// A cut that is over too soon to be read is passed over for a slower one
			const int first = a_heavy ? static_cast<int>(Rng()() % 3) : a_st.comboIndex;
			float     best = 0.0f;
			for (int i = 0; i < (a_heavy ? 3 : 4); ++i) {
				const auto* c = ChainClip(set, a_heavy ? 'h' : 'l', first + i);
				const float sec = c ? SlowestImpact(*c) : 0.0f;
				if (sec > best) {
					best = sec;
					clip = c;
				}
				if (sec >= least - 0.12f) break;
			}
		}
		if (!clip) return;
		a_st.comboIndex = (a_st.comboIndex + 1) % 12;
		a_st.swingId++;
		a_st.hitTargetsThisSwing.clear();
		a_st.blow = -1;
		a_st.isHeavySwing = a_heavy;
		a_st.isCounterSwing = false;
		a_st.lockedTargetID = a_target->GetFormID();
		const auto from = a_npc->GetPosition(), goal = a_target->GetPosition();
		a_st.swingX = from.x;
		a_st.swingY = from.y;
		a_st.swingNeed = std::hypot(goal.x - from.x, goal.y - from.y) - clip->idealStrikeDist;
		TransitionState(a_npc, a_st, a_heavy ? CombatState::kHeavyAttack : CombatState::kLightAttack);
		a_st.isShieldSwing = clip->id.ends_with("_charge");
		a_st.isLimbSwing = clip->id.ends_with("_kick");

		a_st.isPerilous = a_heavy && GetSettings().unblockableHeavyEnemies &&
			(Poise::Boss(a_npc) || a_st.weaponClass == WeaponClassId::kGreatsword2H || a_st.weaponClass == WeaponClassId::kHeavy2H);

		AttackPlan plan;
		plan.clip = clip;
		plan.impactSec = a_impact = std::max(least, a_impact / tempo);
		plan.maxSpeed = kNpcFastest * std::max(1.0f, NpcPace());
		plan.minSpeed = SlowEnough(*clip, least);
		plan.easeFrom = kNpcEase;  // gathers a little for the blow, never stops; see EaseFull
		plan.strikeSpeed = kNpcStrikeSpeed;
		plan.recoverSpeed = 1.10f * tempo;
		// As its animator timed it, unless that leaves no time to answer
		if ((OwnTiming(*clip) || Movesets::Spell(*clip)) && std::max(clip->impactTime, clip->strikeStart + 0.02f) / tempo >= least) {
			PlayAsMade(plan, tempo);
			a_impact = plan.impactSec;
		}
		plan.lunge = run ? 430.0f : 210.0f;
		plan.turnRate = 8.0f;
		plan.commitLead = 0.25f;   // stops tracking here, so a sidestep on reaction works
		plan.blend = 0.10f;
		auto req = BuildAttack(a_npc, plan);
		req.warpTargetID = a_target->GetFormID();
		SovereignPoseDriver::Get().PlayClip(a_npc, req);
		SovereignHitEngine::Get().PlayTelegraph(a_npc, a_heavy, a_st.isPerilous, SovereignPoseDriver::Get().RealTimeTo(a_npc->GetFormID(), clip->impactTime));
		logger::info("NPC swing {:08X} {} dist={:.0f} impact={:.2f}s more={} weapon speed {:.2f}", a_npc->GetFormID(), clip->id, a_npc->GetPosition().GetDistance(a_target->GetPosition()), SovereignPoseDriver::Get().RealTimeTo(a_npc->GetFormID(), clip->impactTime), a_st.enemyChainRemaining, raw);
	}

	bool SovereignFSM::StartNPCAttack(RE::Actor* a_npc, RE::Actor* a_target, SwingKind a_kind, int a_chainMore)
	{
		if (!a_npc || !a_target || !CanOwnPose(a_npc) || !IsHumanoidActor(a_npc) || !ClipBank::Get().IsLoaded()) return false;
		if (Poise::Others() && Poise::Reeling(a_npc)) return false;
		if (const auto hands = a_npc->AsActorState()->GetWeaponState(); hands != RE::WEAPON_STATE::kDrawn) {
			// Not in the hand yet: whoever strikes now strikes with an invisible weapon
			if (hands == RE::WEAPON_STATE::kSheathed) {
				if (auto* tasks = SKSE::GetTaskInterface()) tasks->AddTask([h = a_npc->GetHandle()] {
					if (const auto a = h.get(); a && !a->IsDead()) a->DrawWeaponMagicHands(true);
				});
			}
			return false;
		}
		Hold l(*this);
		auto& st = _states[a_npc->GetFormID()];
		st.formID = a_npc->GetFormID();
		if (st.state != CombatState::kLocomotion && st.state != CombatState::kBlockGuard && st.state != CombatState::kBlockHit) return false;
		st.weaponClass = ClassifyWeapon(a_npc);
		st.enemyChainRemaining = std::clamp(a_chainMore, 0, 3);
		st.guardRemain = 0.0f;
		st.blockedInRow = 0;
		st.staggerCount = 0;
		Afterwards([a_npc] { a_npc->NotifyAnimationGraph("blockStop"); });
		st.chained = false;
		static constexpr float kImpact[] = { 0.74f, 1.02f, 0.58f, 0.86f };  // aims only: the cut's own length decides
		PlayNPCSwing(a_npc, a_target, st, a_kind, kImpact[static_cast<int>(a_kind)] * Rand(0.97f, 1.03f) / NpcPace());
		return IsAttack(st.state);
	}

	void SovereignFSM::StartNPCGuard(RE::Actor* a_npc, float a_durationSec)
	{
		if (!a_npc || !CanOwnPose(a_npc) || !IsHumanoidActor(a_npc) || !ClipBank::Get().IsLoaded()) return;
		if (Poise::Others() && Poise::Reeling(a_npc)) return;
		Hold l(*this);
		auto& st = _states[a_npc->GetFormID()];
		st.formID = a_npc->GetFormID();
		if (st.state != CombatState::kLocomotion) return;
		st.weaponClass = ClassifyWeapon(a_npc);
		if (st.weaponClass == WeaponClassId::kUnarmed) return;
		st.blockStartElapsed = 0.50f;
		st.guardRemain = a_durationSec;
		st.blockedInRow = 0;
		TransitionState(a_npc, st, CombatState::kBlockGuard);
		PlayGuard(a_npc, st);
	}

	void SovereignFSM::StartNPCEvade(RE::Actor* a_npc)
	{
		if (!a_npc || !CanOwnPose(a_npc) || !IsHumanoidActor(a_npc) || !ClipBank::Get().IsLoaded()) return;
		if (Poise::Others() && Poise::Reeling(a_npc)) return;
		Hold l(*this);
		auto& st = _states[a_npc->GetFormID()];
		st.formID = a_npc->GetFormID();
		if (st.state != CombatState::kLocomotion && st.state != CombatState::kBlockGuard) return;
		static constexpr const char* kDirs[] = { "b", "b", "lb", "rb" };
		const auto* clip = Movesets::Get().FindBody(Movesets::kStep, std::string("dodge_step_") + kDirs[Rng()() % 4], a_npc);
		if (!clip) return;
		st.staggerCount = 0;
		st.guardRemain = 0.0f;
		TransitionState(a_npc, st, CombatState::kDodgeStep);
		PosePlayRequest req;
		req.clip = clip;
		req.speed = 1.10f;
		req.blendHalfLife = 0.07f;
		SovereignPoseDriver::Get().PlayClip(a_npc, req);
	}

	bool SovereignFSM::StartNPCHop(RE::Actor* a_npc)
	{
		if (!a_npc || !CanOwnPose(a_npc) || !IsHumanoidActor(a_npc) || !ClipBank::Get().IsLoaded()) return false;
		if (Poise::Others() && Poise::Reeling(a_npc)) return false;
		Hold l(*this);
		auto& st = _states[a_npc->GetFormID()];
		st.formID = a_npc->GetFormID();
		if (st.state != CombatState::kLocomotion) return false;
		const auto* clip = Movesets::Get().FindBody(Movesets::kStep, "dodge_step_f", a_npc);
		if (!clip) return false;
		TransitionState(a_npc, st, CombatState::kDodgeStep);
		PosePlayRequest req;
		req.clip = clip;
		req.speed = 0.90f;
		req.blendHalfLife = 0.09f;
		SovereignPoseDriver::Get().PlayClip(a_npc, req);
		return true;
	}

	bool SovereignFSM::KeepNPCDucked(RE::Actor* a_npc)
	{
		if (!a_npc || !CanOwnPose(a_npc) || !IsHumanoidActor(a_npc) || !ClipBank::Get().IsLoaded()) return false;
		if (Poise::Others() && Poise::Reeling(a_npc)) return false;
		Hold l(*this);
		auto& st = _states[a_npc->GetFormID()];
		st.formID = a_npc->GetFormID();
		if (st.state != CombatState::kDuck) {
			if (st.state != CombatState::kLocomotion && st.state != CombatState::kBlockGuard) return false;
			const auto* clip = Find("duck");
			if (!clip) return false;
			TransitionState(a_npc, st, CombatState::kDuck);
			PosePlayRequest req;
			req.clip = clip;
			req.startTime = Rand(0.0f, 0.5f);  // not everybody breathing in step
			req.blendHalfLife = 0.10f;
			SovereignPoseDriver::Get().PlayClip(a_npc, req);
		}
		st.guardRemain = 0.15f;
		return true;
	}

	void SovereignFSM::SetCreaturePeril(RE::FormID a_id, bool a_on)
	{
		Hold l(*this);
		if (!a_on && !_states.contains(a_id)) return;
		auto& st = _states[a_id];
		st.formID = a_id;
		st.isPerilous = st.isHeavySwing = a_on;
	}

	void SovereignFSM::SetCreatureArmour(RE::FormID a_id, int a_level)
	{
		Hold l(*this);
		if (a_level == 0 && !_states.contains(a_id)) return;
		auto& st = _states[a_id];
		st.formID = a_id;
		st.armour = a_level;
	}

	void SovereignFSM::ForgetStaggers(RE::FormID a_id)
	{
		Hold l(*this);
		if (auto it = _states.find(a_id); it != _states.end()) it->second.staggerCount = 0;
	}

	void SovereignFSM::DropNPCGuard(RE::Actor* a_npc)
	{
		if (!a_npc) return;
		Hold l(*this);
		auto it = _states.find(a_npc->GetFormID());
		if (it == _states.end() || it->second.state != CombatState::kBlockGuard) return;
		it->second.guardRemain = 0.0f;
		TransitionState(a_npc, it->second, CombatState::kLocomotion);
	}

	void SovereignFSM::TickNPCs(RE::PlayerCharacter* a_player, float a_dt)
	{
		if (!a_player || !ClipBank::Get().IsLoaded()) return;
		Hold l(*this);
		std::vector<RE::FormID> ids;  // the list may grow while the lock is loose
		ids.reserve(_states.size());
		for (const auto& [id, st] : _states) ids.push_back(id);
		const auto open = [&](RE::Actor* a_npc) {
			Loose u;
			return WayClear(a_npc, a_player, 70.0f);
		};
		for (const auto id : ids) {
			const auto found = _states.find(id);
			if (id == a_player->GetFormID() || found == _states.end()) continue;
			auto& st = found->second;
			auto* npc = RE::TESForm::LookupByID<RE::Actor>(id);
			if (!npc) continue;
			st.stateElapsed += a_dt;
			for (float* t : { &st.postureBreakCooldown, &st.guardRemain, &st.staggerWindow, &st.openWindow, &st.wayBlocked }) *t = std::max(0.0f, *t - a_dt);
			// A creature's stagger is the game's and may take longer than the poise lasts: it counts from the end of it
			if (st.poise > 0.0f && (IsHumanoidActor(npc) || !npc->IsStaggering())) st.poise = std::max(0.0f, st.poise - a_dt);
			if (st.staggerWindow <= 0.0f) st.staggerCount = 0;
			if (st.postureRegenDelay > 0.0f) st.postureRegenDelay -= a_dt;
			else if (st.state != CombatState::kGuardBroken) st.posture = std::min(st.maxPosture, st.posture + st.maxPosture * 0.12f * a_dt);
			if (st.state == CombatState::kLocomotion || st.state == CombatState::kPairedFinisher) continue;

			// Bleeding out, knocked down, ragdolled, grabbed by another animation: hand the body back at once.
			// This used to be skipped for enemies that left the director's list, which left them standing in stale poses.
			if (!CanOwnPose(npc)) {
				if (st.prevHitWindowActive) Afterwards([npc] { SovereignHitEngine::Get().OnSwingWindowEnd(npc); });
				st.prevHitWindowActive = st.hitWindowActive = false;
				st.state = CombatState::kLocomotion;
				SovereignPoseDriver::Get().ForceReleaseImmediate(npc);
				continue;
			}
			// Another mod staggers this enemy: its stagger is the one to be seen, whatever we were playing
			if (Poise::Others() && !SovereignPairedFinisher::Get().IsDoomed(id) && Poise::Reeling(npc)) {
				st.enemyChainRemaining = 0;
				st.guardRemain = 0.0f;
				if (st.state == CombatState::kGuardBroken) ResetPostureAfterBreak(id);
				TransitionState(npc, st, CombatState::kLocomotion, 0.06f);
				continue;
			}

			float           t = 0.0f, dur = 0.0f;
			bool            finished = false;
			const ClipData* clip = nullptr;
			const bool      playing = SovereignPoseDriver::Get().GetPlaybackStatus(id, t, dur, finished, clip);
			const bool      attack = IsAttack(st.state);
			UpdateHitWindow(npc, st, attack && playing ? clip : nullptr, t, false);

			// A lunge that is stuck behind a rock or at an edge would end in a blow at thin air. Broken off in time it reads as a feint.
			if (attack && playing && clip && st.swingNeed > 60.0f && t < clip->impactTime && SovereignPoseDriver::Get().RealTimeTo(id, clip->impactTime) <= 0.28f) {
				const auto  me = npc->GetPosition(), pl = a_player->GetPosition();
				const float moved = std::hypot(me.x - st.swingX, me.y - st.swingY), need = st.swingNeed;
				st.swingNeed = 0.0f;
				if (SovereignPoseDriver::Get().Stuck(id) && std::hypot(pl.x - me.x, pl.y - me.y) > clip->idealStrikeDist + 60.0f) {
					logger::info("NPC swing {:08X} {} broken off: moved {:.0f} of {:.0f} units, way {}, {}", id, clip->id, moved, need, open(npc) ? "clear" : "blocked", SovereignPoseDriver::MotionState(npc));
					st.enemyChainRemaining = 0;
					st.wayBlocked = 2.5f;
					TransitionState(npc, st, CombatState::kLocomotion, 0.17f);
					continue;
				}
			}

			if (attack && clip && st.enemyChainRemaining > 0 && t >= clip->cancelStart) {
				const float d = npc->GetPosition().GetDistance(a_player->GetPosition());
				if (d <= NPCCommitRange(npc) + 70.0f && !a_player->IsDead() && (d <= clip->idealStrikeDist + 40.0f || open(npc)) && IsAttack(st.state)) {  // a combo follows a retreating player
					--st.enemyChainRemaining;
					const bool heavy = st.enemyChainRemaining == 0 && Rng()() % 3 == 0;
					st.chained = true;
					PlayNPCSwing(npc, a_player, st, heavy ? SwingKind::kHeavy : SwingKind::kLight, (heavy ? 0.94f : 0.62f) * Rand(0.97f, 1.03f) / NpcPace());
					PublishGraphVars(npc, st);
					continue;
				}
				st.enemyChainRemaining = 0;
			}

			bool over = !playing || finished || (attack && clip && t >= clip->recoveryEnd) || (st.stateLimit > 0.0f && st.stateElapsed >= st.stateLimit);
			if (st.state == CombatState::kBlockGuard || st.state == CombatState::kDuck) over = st.guardRemain <= 0.0f;
			if (st.state == CombatState::kDodgeStep) over = over || st.stateElapsed >= 0.56f;
			if (st.state == CombatState::kBlockHit) over = over || st.stateElapsed >= 0.42f;
			if (over && SovereignPairedFinisher::Get().IsDoomed(id)) over = false;  // stay in the hit until the killmove takes over
			if (over) {
				if (st.state == CombatState::kGuardBroken) {
					st.posture = st.maxPosture;
					st.postureRegenDelay = 0.0f;
					st.postureBreakCooldown = 2.2f;
				}
				if (st.state == CombatState::kBlockHit && st.guardRemain > 0.0f) {
					const int blocked = st.blockedInRow;
					TransitionState(npc, st, CombatState::kBlockGuard);
					st.blockedInRow = blocked;
					PlayGuard(npc, st);
				} else {
					TransitionState(npc, st, CombatState::kLocomotion, attack ? 0.17f : 0.14f);
				}
			}
			PublishGraphVars(npc, st);
		}
	}

	// ---- reactions -------------------------------------------------------------------------------------------------------

	namespace
	{
		// The game's own stagger, for everybody who is not built like a person
		void NativeStagger(RE::Actor* a_actor, const HitPush& a_push, float a_size)
		{
			const float from = Wrap(std::atan2(-a_push.x, -a_push.y) - a_actor->data.angle.z) / (2.0f * kPi);  // 0 = hit from the front, 0.5 = from behind
			a_actor->SetGraphVariableFloat("staggerDirection", from < 0.0f ? from + 1.0f : from);
			a_actor->SetGraphVariableFloat("staggerMagnitude", a_size);
			a_actor->NotifyAnimationGraph("staggerStart");
		}

		// Once staggered, light hits only make it flinch for this long. Whoever is hard to stagger also stays so for longer.
		float PoiseSec(RE::Actor* a_actor) { return GetSettings().enemyPoiseSec * (Poise::Bulk(a_actor) > 0 || Poise::Boss(a_actor) ? 1.7f : 1.0f); }
	}

	bool SovereignFSM::ShrugsHeavy(RE::FormID a_id)
	{
		Hold l(*this);
		auto& st = _states[a_id];
		st.formID = a_id;
		if (st.poise <= 0.0f) st.heavyRow = 0;
		if (++st.heavyRow < 3) return false;
		st.heavyRow = 0;
		return true;
	}

	bool SovereignFSM::HalfwayBroken(RE::FormID a_id)
	{
		Hold l(*this);
		auto it = _states.find(a_id);
		return it != _states.end() && std::exchange(it->second.halfGone, false);
	}

	void SovereignFSM::Flinch(RE::Actor* a_actor, const HitPush& a_push)
	{
		if (!a_actor || a_actor->IsDead()) return;
		SovereignPoseDriver::Get().TriggerHitSpring(a_actor, a_push.x, a_push.y, 0.55f + 0.40f * static_cast<float>(a_push.tier), a_push.twist);
		if (a_actor->IsPlayerRef()) return;
		Hold l(*this);
		auto& st = _states[a_actor->GetFormID()];
		st.formID = a_actor->GetFormID();
		st.staggerWindow = 2.5f;
		++st.staggerCount;
	}

	bool SovereignFSM::EnterReaction(RE::Actor* a_actor, const HitPush& a_hit)
	{
		if (!a_actor || a_actor->IsDead()) return false;
		HitPush a_push = a_hit;
		a_push.tier = std::max(0, a_hit.tier - Poise::Bulk(a_actor));
		auto& pose = SovereignPoseDriver::Get();
		// Every body shows every hit
		pose.TriggerHitSpring(a_actor, a_hit.x, a_hit.y, 0.55f + 0.40f * static_cast<float>(a_hit.tier), a_hit.twist);
		if (!IsHumanoidActor(a_actor)) {
			if (SovereignPairedFinisher::Get().IsDoomed(a_actor->GetFormID())) return false;  // in the middle of a stagger the game refuses the killmove
			{
				Hold l(*this);
				auto& st = _states[a_actor->GetFormID()];
				st.formID = a_actor->GetFormID();
				st.staggerWindow = 2.5f;
				++st.staggerCount;  // as with people: after a few it strikes back through the next one
				if (a_push.tier <= 0 || (a_push.tier == 1 && st.poise > 0.0f)) return false;
				st.poise = PoiseSec(a_actor);
			}
			// The game picks one of its staggers by size, the next one from 0.25, 0.5 and 0.75 on. A draugr's take 1.2, 2.0 and 3.0 seconds, a
			// person's 0.5 to 1.25: an ordinary blow may only ask for the first, or the next blow always comes before the end.
			static constexpr float kSize[4] = { 0.0f, 0.15f, 0.24f, 0.45f };
			NativeStagger(a_actor, a_push, kSize[std::min(a_push.tier, 3)]);
			return true;
		}
		if (a_push.tier <= 0 || !CanOwnPose(a_actor) || !ClipBank::Get().IsLoaded()) return false;
		const bool player = a_actor->IsPlayerRef();
		if (player && (!SovereignInput::Get().ShouldOwnPlayerCombat() || a_actor->IsInMidair())) return false;  // in the air a hit only shakes the body

		Hold l(*this);
		auto& st = _states[a_actor->GetFormID()];
		st.formID = a_actor->GetFormID();
		if (st.state == CombatState::kPairedFinisher) return false;
		if (!player) {
			st.staggerWindow = 2.5f;
			++st.staggerCount;  // every hit counts, also the ones shrugged off; the director reads this to break up a beating
		}
		if (a_push.tier == 1 && st.poise > 0.0f) return false;
		if (player && a_push.tier == 1 && (st.state == CombatState::kHeavyAttack || st.state == CombatState::kGuardCounter)) return false;  // committed heavies and counters go through light hits
		st.poise = player ? 0.55f : PoiseSec(a_actor);
		st.enemyChainRemaining = 0;
		st.guardRemain = 0.0f;
		st.guardCounterWindow = 0.0f;

		const float len = std::max(1e-3f, std::hypot(a_push.x, a_push.y));
		const float px = a_push.x / len, py = a_push.y / len;
		const float yaw = a_actor->data.angle.z;
		const float rel = std::abs(Wrap(std::atan2(px, py) - yaw));  // 0 = pushed forward, pi = pushed back
		const bool  forward = rel < 65.0f * kDeg;
		const char  size = a_push.tier >= 3 ? 'h' : a_push.tier == 2 ? 'm' : 'l';
		const auto  slot = std::string(forward ? "rf_" : "rb_") + size;
		const bool  two = std::string_view(BlockFamily(a_actor, ClassifyWeapon(a_actor))) == "two";
		const auto* clip = g_bags.Draw(slot, Movesets::kHitReaction, a_actor, {}, two ? "two_" + slot : std::string{});  // both hands stay on the shaft
		if (!clip) return false;
		if (!player) Afterwards([a_actor] { a_actor->NotifyAnimationGraph("blockStop"); });
		TransitionState(a_actor, st, CombatState::kStagger);
		static constexpr float kNpcTime[4] = { 0.0f, 0.50f, 0.90f, 1.25f }, kPlayerTime[4] = { 0.0f, 0.34f, 0.52f, 0.80f };
		static constexpr float kKick[4] = { 0.0f, 120.0f, 250.0f, 400.0f }, kTau[4] = { 0.1f, 0.12f, 0.15f, 0.19f };
		const int tier = std::clamp(a_push.tier, 1, 3);
		st.stateLimit = player ? kPlayerTime[tier] : kNpcTime[tier] * Rand(0.92f, 1.10f);

		PosePlayRequest req;
		req.clip = clip;
		req.speed = player ? 1.30f : 1.10f;
		req.blendHalfLife = 0.055f;  // the first frames of a hit have to read
		// Turn so the authored back (or front) step runs along the real push, but never spin a body more than 60 degrees
		req.useTurnTo = !player;
		const float goal = std::atan2(px, py) + (forward ? 0.0f : kPi);
		req.turnToYaw = yaw + std::clamp(Wrap(goal - yaw), -60.0f * kDeg, 60.0f * kDeg);
		req.trackUntil = req.impactTime = 0.30f;
		req.maxTurnRate = 9.0f;
		req.kickX = px * kKick[tier] * (player ? 0.7f : 1.0f);
		req.kickY = py * kKick[tier] * (player ? 0.7f : 1.0f);
		req.kickTau = kTau[tier];
		pose.PlayClip(a_actor, req);
		return true;
	}

	void SovereignFSM::EnterBlockHit(RE::Actor* a_actor, bool a_heavy, const HitPush& a_push)
	{
		if (!a_actor || !CanOwnPose(a_actor) || !ClipBank::Get().IsLoaded()) return;
		if (a_actor->IsPlayerRef() && !SovereignInput::Get().ShouldOwnPlayerCombat()) return;
		Hold l(*this);
		auto& st = _states[a_actor->GetFormID()];
		st.formID = a_actor->GetFormID();
		st.weaponClass = ClassifyWeapon(a_actor);
		st.guardCounterWindow = std::clamp(GetSettings().counterWindowSec, 0.45f, 1.10f);
		const float guard = st.guardRemain;
		const int   blocked = st.blockedInRow + 1;
		st.guardTaps.Blocked();
		TransitionState(a_actor, st, CombatState::kBlockHit);
		st.guardRemain = std::max(guard, 0.75f);  // keep the guard up while the pressure lasts
		st.blockedInRow = blocked;
		const auto  family = std::string("bh_") + BlockFamily(a_actor, st.weaponClass);
		const auto* clip = g_bags.Draw(family + (a_heavy ? "_p" : "_n"), Movesets::kBlockHit, a_actor, a_heavy ? family + "_n" : std::string{});
		if (clip) {
			PosePlayRequest req;
			req.clip = clip;
			req.speed = 1.15f;
			req.blendHalfLife = 0.05f;
			const float len = std::max(1e-3f, std::hypot(a_push.x, a_push.y));
			req.kickX = a_push.x / len * (a_heavy ? 210.0f : 90.0f);
			req.kickY = a_push.y / len * (a_heavy ? 210.0f : 90.0f);
			req.kickTau = 0.12f;
			SovereignPoseDriver::Get().PlayClip(a_actor, req);
		}
		SovereignPoseDriver::Get().TriggerHitSpring(a_actor, a_push.x, a_push.y, a_heavy ? 0.7f : 0.4f, a_push.twist);
	}

	void SovereignFSM::EnterParryDeflect(RE::Actor* a_defender, bool a_perfect)
	{
		if (!a_defender || !ClipBank::Get().IsLoaded()) return;
		if (a_defender->IsPlayerRef() && !SovereignInput::Get().ShouldOwnPlayerCombat()) return;
		Hold l(*this);
		auto& st = _states[a_defender->GetFormID()];
		st.formID = a_defender->GetFormID();
		st.weaponClass = ClassifyWeapon(a_defender);
		st.guardCounterWindow = std::clamp(GetSettings().counterWindowSec, 0.45f, 1.10f) + (a_perfect ? 0.45f : 0.0f);
		if (a_perfect && a_defender->IsPlayerRef()) ModifyActorStamina(a_defender, 10.0f);
		st.guardTaps.Parried();
		TransitionState(a_defender, st, CombatState::kParryDeflect);
		const auto* clip = g_bags.Draw(std::string("parry_") + BlockFamily(a_defender, st.weaponClass) + "_", Movesets::kBlockHit, a_defender, std::string("deflect_") + BlockFamily(a_defender, st.weaponClass) + "_");  // the second: a stand-in from a pack without parries of its own
		if (!clip) return;
		PosePlayRequest req;
		req.clip = clip;
		req.speed = 1.35f;
		req.blendHalfLife = 0.055f;
		SovereignPoseDriver::Get().PlayClip(a_defender, req);
	}

	void SovereignFSM::EnterGuardBroken(RE::Actor* a_actor, const HitPush& a_push)
	{
		if (!a_actor || a_actor->IsDead() || !ClipBank::Get().IsLoaded()) return;
		SovereignPoseDriver::Get().TriggerHitSpring(a_actor, a_push.x, a_push.y, 1.4f, a_push.twist);
		if (!IsHumanoidActor(a_actor)) {
			{
				Hold l(*this);
				auto& st = _states[a_actor->GetFormID()];
				st.formID = a_actor->GetFormID();
				st.openWindow = std::clamp(GetSettings().guardBrokenWindowSec, 1.2f, 2.4f);
				st.posture = st.maxPosture;  // full again at once and safe for a while, or every following hit would break it anew
				st.postureRegenDelay = 0.0f;
				st.postureBreakCooldown = st.openWindow + 2.2f;
				st.poise = PoiseSec(a_actor);
			}
			NativeStagger(a_actor, a_push, Poise::Bulk(a_actor) > 0 ? 1.0f : 0.45f);
			return;
		}
		if (!CanOwnPose(a_actor)) return;
		const bool player = a_actor->IsPlayerRef();
		if (player && (!SovereignInput::Get().ShouldOwnPlayerCombat() || a_actor->IsInMidair())) return;
		Hold l(*this);
		auto& st = _states[a_actor->GetFormID()];
		st.formID = a_actor->GetFormID();
		if (st.state == CombatState::kPairedFinisher) return;
		st.weaponClass = ClassifyWeapon(a_actor);
		st.enemyChainRemaining = 0;
		st.guardRemain = 0.0f;
		st.posture = 0.0f;
		st.postureRegenDelay = player ? 1.4f : 2.4f;
		if (!player) Afterwards([a_actor] { a_actor->NotifyAnimationGraph("blockStop"); });
		TransitionState(a_actor, st, CombatState::kGuardBroken);
		st.stateLimit = player ? 0.85f : std::clamp(GetSettings().guardBrokenWindowSec, 1.2f, 2.4f) * 0.75f;

		// The player only reels. An enemy is thrown open, stands there dazed if a pack has that, or stumbles away from the parry.
		const std::string family = BlockFamily(a_actor, st.weaponClass);
		const auto        thrown = [&] { return g_bags.Draw(family == "shield" ? "thrown_shield_" : "thrown_weapon_", Movesets::kBlockHit, a_actor, {}, "thrown_" + family + "_"); };
		const ClipData*   clip = nullptr;
		if (player) {
			clip = g_bags.Draw("rb_m", Movesets::kHitReaction, a_actor, {}, family == "two" ? "two_rb_m" : "");
		} else if (Rng()() % 3 == 0) {
			clip = Movesets::Get().FindBody(Movesets::kBlockHit, "open_groggy_" + family, a_actor);
		}
		if (!clip && Rng()() % 4 == 0) clip = Movesets::Get().FindBody(Movesets::kHitReaction, "open_parried", a_actor);
		if (!clip) clip = thrown();
		if (!clip) return;
		const float     len = std::max(1e-3f, std::hypot(a_push.x, a_push.y));
		PosePlayRequest req;
		req.clip = clip;
		req.speed = 1.20f;
		req.blendHalfLife = 0.06f;
		req.kickX = a_push.x / len * 260.0f;
		req.kickY = a_push.y / len * 260.0f;
		req.kickTau = 0.16f;
		SovereignPoseDriver::Get().PlayClip(a_actor, req);
	}

	// ---- queries and bookkeeping ------------------------------------------------------------------------------------------

	ActorCombatState SovereignFSM::GetStateCopy(RE::FormID a_id) const
	{
		std::scoped_lock l(_lock);
		auto it = _states.find(a_id);
		return it != _states.end() ? it->second : ActorCombatState{};
	}

	CombatState SovereignFSM::GetState(RE::FormID a_id) const
	{
		std::scoped_lock l(_lock);
		auto it = _states.find(a_id);
		return it != _states.end() ? it->second.state : CombatState::kLocomotion;
	}

	bool SovereignFSM::IsOpen(RE::FormID a_id) const
	{
		std::scoped_lock l(_lock);
		auto it = _states.find(a_id);
		return it != _states.end() && (it->second.state == CombatState::kGuardBroken || it->second.openWindow > 0.0f);
	}

	bool SovereignFSM::IsInIFrames(RE::FormID a_id) const
	{
		// Asked in the middle of the game's physics as well, so for the player it never waits.
		// From the killing blow until the killmove is over nobody can hit the player.
		if (a_id == 0x14) return _playerSafe.load(std::memory_order_acquire) || SovereignPairedFinisher::Get().IsPending();
		std::scoped_lock l(_lock);
		const auto it = _states.find(a_id);
		return it != _states.end() && Untouchable(it->second);
	}

	bool SovereignFSM::IsPerfectDodgeActive(RE::FormID a_id) const
	{
		std::scoped_lock l(_lock);
		auto it = _states.find(a_id);
		if (it == _states.end()) return false;
		const auto& st = it->second;
		return (st.state == CombatState::kDodgeStep || st.state == CombatState::kDodgeRoll) &&
		       st.stateElapsed <= PerfectDodgeSec();
	}

	bool SovereignFSM::IsGuardingOrParrying(RE::FormID a_id, float& a_outBlockAge) const
	{
		std::scoped_lock l(_lock);
		auto it = _states.find(a_id);
		if (it == _states.end()) return false;
		const auto& st = it->second;
		if (st.state != CombatState::kBlockGuard && st.state != CombatState::kBlockHit && st.state != CombatState::kParryDeflect) return false;
		a_outBlockAge = st.blockStartElapsed;
		return true;
	}

	void SovereignFSM::EnterPairedFinisher(RE::Actor* a_actor)
	{
		if (!a_actor) return;
		Hold l(*this);
		auto& st = _states[a_actor->GetFormID()];
		st.formID = a_actor->GetFormID();
		st.enemyChainRemaining = 0;
		st.guardRemain = 0.0f;
		TransitionState(a_actor, st, CombatState::kPairedFinisher);
		SovereignPoseDriver::Get().PlayInPlace(a_actor);  // the swing follows through until the killmove really runs, see SovereignPairedFinisher::Tick
	}

	void SovereignFSM::ExitPairedFinisher(RE::Actor* a_actor, bool a_blend)
	{
		if (!a_actor) return;
		Hold l(*this);
		auto it = _states.find(a_actor->GetFormID());
		if (it == _states.end()) return;
		if (!a_blend) SovereignPoseDriver::Get().ForceReleaseImmediate(a_actor);  // after a vanilla paired animation there is nothing of ours to blend from
		TransitionState(a_actor, it->second, CombatState::kLocomotion, 0.14f);
	}

	void SovereignFSM::ResetPostureAfterBreak(RE::FormID a_targetID)
	{
		Hold l(*this);
		auto it = _states.find(a_targetID);
		if (it == _states.end()) return;
		it->second.posture = it->second.maxPosture;
		it->second.postureRegenDelay = 0.0f;
		it->second.postureBreakCooldown = 2.2f;
		it->second.openWindow = 0.0f;
	}

	bool SovereignFSM::RegisterSwingHit(RE::FormID a_attackerID, RE::FormID a_targetID)
	{
		Hold l(*this);
		auto it = _states.find(a_attackerID);
		return it != _states.end() && it->second.hitTargetsThisSwing.insert(a_targetID).second;
	}

	bool SovereignFSM::ApplyPostureDamage(RE::FormID a_targetID, float a_amount, bool& a_outBroken)
	{
		a_outBroken = false;
		const auto& cfg = GetSettings();
		if (!cfg.postureEnabled) return false;
		Hold l(*this);
		auto& st = _states[a_targetID];
		st.formID = a_targetID;
		if (auto* act = RE::TESForm::LookupByID<RE::Actor>(a_targetID)) {
			const float want = std::max(40.0f, cfg.basePosturePool) * Poise::PostureMult(act);
			if (std::abs(st.maxPosture - want) > 1.0f) {
				st.posture = std::clamp(st.posture / std::max(1.0f, st.maxPosture), 0.0f, 1.0f) * want;
				st.maxPosture = want;
			}
		}
		if (st.state == CombatState::kGuardBroken || st.postureBreakCooldown > 0.0f) return false;
		st.postureRegenDelay = std::clamp(cfg.postureRegenDelaySec, 1.0f, 5.0f);
		const float half = 0.5f * st.maxPosture, before = st.posture;
		st.posture = std::max(0.0f, st.posture - a_amount);
		a_outBroken = st.posture <= 0.01f;
		st.halfGone = !a_outBroken && ((before > half && st.posture <= half) || (st.halfGone && st.posture <= half));
		return a_outBroken;
	}
}
