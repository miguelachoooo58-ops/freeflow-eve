#include "sovereign/Clash.h"
#include "sovereign/GameText.h"
#include "sovereign/SovereignEnemyDirector.h"
#include "sovereign/Poise.h"
#include "sovereign/AimAssist.h"
#include "sovereign/BodyMotion.h"
#include "sovereign/CreatureMotion.h"
#include "sovereign/GameVersion.h"
#include "sovereign/SovereignEngine.h"
#include "sovereign/SovereignFSM.h"
#include "sovereign/SovereignHitEngine.h"
#include "sovereign/SovereignPoseDriver.h"
#include "sovereign/SovereignCamera.h"
#include "sovereign/SovereignPairedFinisher.h"
#include "Config.h"

#include "sovereign/PlayerFacing.h"
#include "sovereign/WorldProbe.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstring>
#include <random>
#include <shared_mutex>
#include <string>
#include <unordered_set>
#include <vector>

namespace TPC::Sovereign
{
	namespace
	{
		using Clock = std::chrono::steady_clock;

		// GetAdvanceRadii (1.6 and later) and the four functions that ask it how close an enemy should walk
		constexpr std::uint64_t                kAdvanceRadii = 50643;
		constexpr std::array<std::uint64_t, 4> kAdvanceRadiiCallers{ 47891, 47898, 47904, 47920 };

		struct SharedDirectorGate
		{
			std::mutex                                         lock;
			std::unordered_set<RE::FormID>                     turns;
			std::unordered_map<RE::FormID, float>              waiterRingU;
			std::unordered_map<RE::FormID, Clock::time_point>  lastBashAt;
			struct RangedGate
			{
				bool              isCrossbow{ false };
				bool              isMage{ false };
				bool              holdingShot{ false };
				bool              casting{ false };  // lastCast was a real one, not the first sight of him
				std::string       heldEventName{ "bowRelease" };
				Clock::time_point heldSince{};
				Clock::time_point lastCast{};  // mages
				Clock::time_point lastSeen{};
			};
			std::unordered_map<RE::FormID, RangedGate>         ranged;
			Clock::time_point                                  nextAllowedImpact{};
			std::unordered_set<std::string>                    eventsSeen;  // logged once each
			std::atomic<bool>                                  finisherActive{ false };
			float                                              volleyInterval{ 8.0f };
			int                                                volleyPhase{ 0 };  // 1 archers may draw; they loose only through g_bypassRangedGate
			// one shock wave waiting for the next tick (parries are resolved on Precision's thread)
			bool                                               repel{ false };
			RE::FormID                                         repelSkip{ 0 };
			float                                              repelRadius{ 0.0f }, repelCalm{ 0.0f };
			// Creatures: what an attack of their own choice is judged by, the attacks that began, the blows that reached the player
			struct Creature
			{
				std::string model;
				float       dist{ 0.0f }, away{ 0.0f }, flee{ 0.0f }, strike{ 0.0f };
				bool        busy{ false };
			};
			std::unordered_map<RE::FormID, Creature>           creatures;
			std::unordered_map<RE::FormID, std::string>        started;
			std::unordered_map<RE::FormID, float>              contacts;
			std::unordered_set<RE::FormID>                     mute;    // creatures that may not spit right now
				};

		CreatureAttacks g_attacks;  // written once, before the first hook looks at it

		// Slow creatures in a hurry move their legs faster too
		struct Tempo
		{
			float             by{ 1.0f };
			Clock::time_point until{};
		};
		std::shared_mutex                     g_tempoLock;
		std::unordered_map<RE::FormID, Tempo> g_tempo;
		std::atomic<bool>                     g_anyTempo{ false };

		void SetTempo(RE::FormID a_id, float a_by)
		{
			std::unique_lock l(g_tempoLock);
			g_tempo[a_id] = { a_by, Clock::now() + std::chrono::milliseconds(80) };
			g_anyTempo.store(true, std::memory_order_relaxed);
		}
		void DropTempos()
		{
			if (!g_anyTempo.load(std::memory_order_relaxed)) return;
			std::unique_lock l(g_tempoLock);
			std::erase_if(g_tempo, [now = Clock::now()](const auto& kv) { return now > kv.second.until; });
			g_anyTempo.store(!g_tempo.empty(), std::memory_order_relaxed);
		}

		SharedDirectorGate g_gate;
		thread_local bool  g_bypassRangedGate{ false };

		bool EqualsIC(std::string_view a, std::string_view b)
		{
			if (a.size() != b.size()) return false;
			for (std::size_t i = 0; i < a.size(); ++i) {
				if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) return false;
			}
			return true;
		}

		bool StartsWithIC(std::string_view a, std::string_view pfx)
		{
			if (a.size() < pfx.size()) return false;
			for (std::size_t i = 0; i < pfx.size(); ++i) {
				if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(pfx[i]))) return false;
			}
			return true;
		}

		bool IsBashStartEvent(std::string_view sv)
		{
			return StartsWithIC(sv, "bashstart") || StartsWithIC(sv, "bashpowerstart");
		}

		bool IsAttackStartEvent(std::string_view sv)
		{
			return StartsWithIC(sv, "attackstart") ||
			       StartsWithIC(sv, "attackpowerstart") ||
			       StartsWithIC(sv, "bashstart") ||
			       StartsWithIC(sv, "bashpowerstart") ||
			       StartsWithIC(sv, "scar_combo");
		}

		bool IsRangedReleaseEvent(std::string_view sv, bool isCrossbow)
		{
			if (StartsWithIC(sv, "bowrelease") ||
			    StartsWithIC(sv, "arrowrelease") ||
			    StartsWithIC(sv, "attackrelease") ||
			    StartsWithIC(sv, "crossbowattack") ||
			    StartsWithIC(sv, "mrh_spellfire") ||
			    StartsWithIC(sv, "mlh_spellfire") ||
			    StartsWithIC(sv, "dualmagic_spellfire")) {
				return true;
			}
			if (isCrossbow && StartsWithIC(sv, "attackstart")) {
				return true;
			}
			return false;
		}

		bool IsAimedCastStart(std::string_view sv)
		{
			return StartsWithIC(sv, "mrh_spellaimedstart") || StartsWithIC(sv, "mlh_spellaimedstart") || StartsWithIC(sv, "dualmagic_spellaimedstart");
		}

		bool IsRangedForm(RE::TESForm* a_form, bool* a_outIsCrossbow = nullptr)
		{
			if (!a_form) return false;
			if (auto* w = a_form->As<RE::TESObjectWEAP>()) {
				const auto wt = w->GetWeaponType();
				if (wt == RE::WEAPON_TYPE::kCrossbow) {
					if (a_outIsCrossbow) *a_outIsCrossbow = true;
					return true;
				}
				return wt == RE::WEAPON_TYPE::kBow || wt == RE::WEAPON_TYPE::kStaff;
			}
			return a_form->As<RE::SpellItem>() != nullptr;
		}

		// A creature that fights with its body and carries a spit, a breath or a spark on top. It has no blade, so its hands look like those of a mage.
		bool IsBiter(RE::Actor* a_actor)
		{
			if (SovereignFSM::IsHumanoidActor(a_actor)) return false;
			auto* race = a_actor->GetRace();
			if (!race) return false;
			const auto  model = TextOf(race->behaviorGraphs[0].GetModel());
			static constexpr const char* kBodies[] = { "FrostbiteSpider", "Chaurus", "DwarvenSpider", "SteamCenturion", "IceWraith", "Troll", "Wolf", "Bear", "SabreCat", "Giant",
				"Mammoth", "Skeever", "MudCrab", "Gargoyle", "BenthicLurker", "Scrib", "Horker", "Boar", "AtronachFrost", "Slaughterfish", "Canine" };
			const bool  known = std::ranges::any_of(kBodies, [&](const char* b) { return HasText(model, b); });
			const auto* base = a_actor->GetActorBase();
			const auto* style = base ? base->combatStyle : nullptr;
			return Spitting::Biter(known, style ? style->generalData.meleeScoreMult : 0.0f, style ? style->generalData.magicScoreMult : 1.0f);
		}

		bool IsRangedEnemy(RE::Actor* a_actor, bool* a_outIsMage = nullptr, bool* a_outIsCrossbow = nullptr)
		{
			if (!a_actor) return false;
			if (a_outIsMage) *a_outIsMage = false;
			if (a_outIsCrossbow) *a_outIsCrossbow = false;
			auto* r = a_actor->GetEquippedObject(false);
			auto* l = a_actor->GetEquippedObject(true);
			// A sword with a ward or a healing hand is still a sword fighter. Without a blade any spell makes a mage: he must not box.
			const auto blade = [](RE::TESForm* f) {
				const auto* w = f ? f->As<RE::TESObjectWEAP>() : nullptr;
				return w && w->IsMelee() && w->GetWeaponType() != RE::WEAPON_TYPE::kHandToHandMelee;
			};
			const auto idle = [](RE::TESForm* f) {
				const auto* s = f ? f->As<RE::SpellItem>() : nullptr;
				return s && !AimAssist::Harmful(s);
			};
			if ((blade(r) && idle(l)) || (blade(l) && idle(r))) return false;
			if (IsRangedForm(r, a_outIsCrossbow) || IsRangedForm(l, a_outIsCrossbow)) {
				const auto spell = [](RE::TESForm* f) { return !f || f->Is(RE::FormType::Spell); };
				if (spell(r) && spell(l) && IsBiter(a_actor)) return false;
				if (a_outIsMage) {
					const bool rm = r && (r->As<RE::SpellItem>() || (r->As<RE::TESObjectWEAP>() && r->As<RE::TESObjectWEAP>()->IsStaff()));
					const bool lm = l && (l->As<RE::SpellItem>() || (l->As<RE::TESObjectWEAP>() && l->As<RE::TESObjectWEAP>()->IsStaff()));
					*a_outIsMage = rm || lm;
				}
				return true;
			}
			const auto ast = a_actor->AsActorState()->GetAttackState();
			if (ast >= RE::ATTACK_STATE_ENUM::kBowDraw && ast <= RE::ATTACK_STATE_ENUM::kBowFollowThrough) {
				return true;
			}
			return false;
		}

		bool HasConcentrationSpellEquipped(RE::Actor* a_actor)
		{
			if (!a_actor) return false;
			for (bool left : { false, true }) {
				if (auto* eq = a_actor->GetEquippedObject(left)) {
					if (auto* sp = eq->As<RE::SpellItem>()) {
						if (sp->GetCastingType() == RE::MagicSystem::CastingType::kConcentration) {
							return true;
						}
					}
				}
			}
			return false;
		}

		// STRICT player-hostile + combat-target filter:
		// Followers, city guards, Civil War allies, and enemies currently dueling your follower are NEVER hijacked!
		bool IsHostileTargetingPlayer(RE::Actor* a_actor, RE::PlayerCharacter* a_player)
		{
			if (!a_actor || !a_player || a_actor == a_player) return false;
			if (a_actor->IsPlayerTeammate()) return false;
			if (!a_actor->IsHostileToActor(a_player)) return false;
			const auto tgtHandle = a_actor->GetActorRuntimeData().currentCombatTarget;
			if (tgtHandle) {
				if (auto tgtPtr = tgtHandle.get(); tgtPtr && !tgtPtr->IsDead() && tgtPtr.get() != a_player) {
					return false;  // Fighting a follower/guard/other NPC -> let native AI handle NPC-vs-NPC!
				}
			}
			return true;
		}

		// Is there a spell under way in one of its hands? Asking the game for the caster would make one if there is none yet, in the middle of whatever
		// other threads do with the same body, so this only looks.
		bool CastsNow(RE::Actor* a_actor)
		{
			for (const auto* caster : { a_actor->GetActorRuntimeData().magicCasters[0], a_actor->GetActorRuntimeData().magicCasters[1] }) {
				if (caster && caster->currentSpell && caster->state.get() != RE::MagicCaster::State::kNone) return true;
			}
			return false;
		}

		bool IsActorCombatCapable(RE::Actor* a_actor)
		{
			if (!a_actor || a_actor->IsDead() || a_actor->IsDisabled() || !a_actor->Is3DLoaded()) return false;
			if (a_actor->IsInRagdollState() || a_actor->IsInKillMove()) return false;
			if (auto* st = a_actor->AsActorState()) {
				if (st->GetLifeState() != RE::ACTOR_LIFE_STATE::kAlive) return false;
				if (st->IsBleedingOut() || st->IsUnconscious() || st->IsSwimming()) return false;
				if (st->GetKnockState() != RE::KNOCK_STATE_ENUM::kNormal) return false;
			}
			return true;
		}

		std::mt19937& Rng()
		{
			static std::mt19937 rng{ std::random_device{}() };
			return rng;
		}

		// ActionRightAttack 13005, ActionRightPowerAttack 13383, ActionRightRelease 13454: the AI's own way of starting and ending an attack
		bool RunAction(RE::Actor* a_actor, RE::FormID a_actionID)
		{
			if (!IsActorCombatCapable(a_actor)) return false;
			if (auto* action = RE::TESForm::LookupByID<RE::BGSAction>(a_actionID)) {
				if (std::unique_ptr<RE::TESActionData> data(RE::TESActionData::Create()); data) {
					data->source = RE::NiPointer<RE::TESObjectREFR>(a_actor);
					data->action = action;
					return data->Process();
				}
			}
			return false;
		}

		// The graph of a troll, a giant and others has a peaceful half and one for fighting, and only the second knows any attack. The way over is the
		// animation of getting ready. If that is broken off (by a stagger, or because the body was crouching), the game believes it is done or
		// under way and never tries again: the creature follows the player round without ever striking. So: stand up, get ready, from the start.
		void MakeReady(RE::Actor* a_actor)
		{
			auto*      st = a_actor->AsActorState();
			const auto weapon = st->GetWeaponState();
			const bool stood = RunAction(a_actor, 0x00018BA8);  // ActionIdleStop
			bool       drew = RunAction(a_actor, 0x000132AF);   // ActionDraw
			if (!drew && weapon != RE::WEAPON_STATE::kDrawn) {
				st->actorState2.weaponState = RE::WEAPON_STATE::kSheathed;
				a_actor->DrawWeaponMagicHands(true);
				drew = st->GetWeaponState() != RE::WEAPON_STATE::kSheathed;
			}
			logger::info("Creature {:08X} takes no attack: weapon state {} -> {}, attack state {}, sitting {}, staggered {}, stood up {}, got ready {}", a_actor->GetFormID(), static_cast<int>(weapon),
				static_cast<int>(st->GetWeaponState()), static_cast<int>(st->GetAttackState()), static_cast<int>(st->GetSitSleepState()), a_actor->IsStaggering(), stood, drew);
		}

		// Creatures keep their own animations and are not in the clip bank. What they lacked was variety: the general attack action always
		// gives a race's default attack, so a giant did the same swipe all day. The race record lists every attack it has, with a weight, the side it goes to
		// and whether it is a power attack. Names say which ones carry the body forward, and which weapon they need.
		bool CarriesForward(std::string_view a_event) { return HasText(a_event, "Forward") || HasText(a_event, "Lunge") || HasText(a_event, "Rush") || HasText(a_event, "Running") || HasText(a_event, "Dive"); }

		Swing SwingOf(const std::string& a_model, std::string_view a_event)
		{
			auto s = g_attacks.Find(a_model, a_event);
			if (!s.known && CarriesForward(a_event)) s.travel = 200.0f;
			return s;
		}

		bool LandsOn(float a_dist, float a_away, float a_flee, float a_strike, const Swing& a_s) { return Approach::Lands(a_dist, Approach::Expect(a_away, a_flee, a_s.hit), a_strike, a_s); }

		struct Aim
		{
			float              bearing{ 0.0f };  // where the target is, seen from the creature, in degrees, right positive
			const std::string& model;
			float              dist{ 0.0f }, away{ 0.0f }, flee{ 0.0f }, strike{ 0.0f };  // flee 0: he does not shoot and run
			bool               still{ false };   // no way to it: only what lands from where it stands
		};
		struct Choice
		{
			RE::BGSAttackData* data{ nullptr };
			Swing              swing;
		};

		// One of the attacks that will reach him, going by when they land, how far they carry and where he is off to
		Choice PickCreatureAttack(RE::Actor* a_actor, const Aim& a_aim, const RE::BSFixedString& a_last, const RE::BSFixedString& a_before)
		{
			auto* race = a_actor->GetRace();
			auto* map = race ? race->attackDataMap.get() : nullptr;
			if (map && map->attackDataMap.empty() && map->defaultDataRace) map = map->defaultDataRace->attackDataMap.get();
			if (!map) return {};
			static constexpr const char* kTokens[] = { "1HM", "2HM", "GS", "H2H" };
			const auto  token = [](std::string_view s) {
				for (const char* t : kTokens) {
					if (HasText(s, t)) return t;
				}
				return static_cast<const char*>(nullptr);
			};
			const auto* held = a_actor->GetEquippedObject(false);
			const auto* w = held ? held->As<RE::TESObjectWEAP>() : nullptr;
			const char* mine = !w || w->IsHandToHandMelee() ? "H2H" : w->IsTwoHandedSword() ? "GS" : w->IsTwoHandedAxe() ? "2HM" : "1HM";
			bool        byWeapon = false;
			for (const auto& [name, data] : map->attackDataMap) byWeapon = byWeapon || token(TextOf(name.c_str()));
			std::vector<std::pair<Choice, float>> fit;
			for (const auto& [name, ptr] : map->attackDataMap) {
				auto* data = ptr.get();
				if (!data || data->data.attackChance <= 0.0f || data->data.flags.any(RE::AttackData::AttackFlag::kBashAttack)) continue;
				const auto  text = TextOf(name.c_str());
				const char* need = token(text);
				if (text.empty() || HasText(text, "Swim") || (need ? need != std::string_view(mine) : byWeapon && !w)) continue;
				const float off = std::abs(std::remainder(a_aim.bearing - data->data.attackAngle, 360.0f));
				if (off > std::clamp(data->data.strikeAngle, 25.0f, 180.0f) + 10.0f) continue;
				const auto swing = SwingOf(a_aim.model, text);
				if (a_aim.still ? swing.travel > 60.0f || a_aim.dist > a_aim.strike : a_aim.dist > 520.0f || !LandsOn(a_aim.dist, a_aim.away, a_aim.flee, a_aim.strike, swing)) continue;
				float weight = data->data.attackChance * (data->data.flags.any(RE::AttackData::AttackFlag::kPowerAttack) ? 0.7f : 1.0f);
				if (swing.travel > 60.0f) weight *= Approach::GapAtBlow(a_aim.dist, a_aim.away, swing) < 0.0f ? 0.3f : 1.4f;  // a charge past him looks silly
				if (name == a_before) weight *= 0.35f;
				fit.emplace_back(Choice{ data, swing }, weight);
			}
			if (fit.size() > 1) std::erase_if(fit, [&](const auto& x) { return x.first.data->event == a_last; });
			float all = 0.0f;
			for (const auto& x : fit) all += x.second;
			if (all <= 0.0f) return {};
			float roll = std::uniform_real_distribution<float>(0.0f, all)(Rng());
			for (const auto& [choice, weight] : fit) {
				if ((roll -= weight) <= 0.0f) return choice;
			}
			return fit.back().first;
		}

		// The attack that was started; empty if there was none
		RE::BSFixedString StartCreatureAttack(RE::Actor* a_actor, RE::BGSAttackData* a_attack, bool a_power)
		{
			if (!IsActorCombatCapable(a_actor)) return {};
			g_bypassRangedGate = true;
			RE::BSFixedString done;
			auto*             proc = a_actor->GetActorRuntimeData().currentProcess;
			if (a_attack && proc && proc->high) {
				const auto saved = proc->high->attackData;
				proc->high->attackData.reset(a_attack);  // damage, stagger and side of the blow come from here
				if (a_actor->NotifyAnimationGraph(a_attack->event)) done = a_attack->event;
				else proc->high->attackData = saved;
			}
			if (done.empty()) RunAction(a_actor, a_power ? 0x00013383 : 0x00013005);  // whatever the game thinks of
			g_bypassRangedGate = false;
			std::scoped_lock l(g_gate.lock);
			if (const auto it = g_gate.started.find(a_actor->GetFormID()); it != g_gate.started.end()) {
				if (done.empty()) done = it->second;
				g_gate.started.erase(it);
			}
			return done;
		}

		constexpr RE::FormID kActRightAttack = 0x00013005, kActRightRelease = 0x00013454;
		constexpr float      kArcherRange = 4500.0f;       // archers further away than the melee ring still belong to the volley

		// The advance radius only answers "should I keep walking in?". Whether an enemy presses the attack is decided by its
		// combat style, and every combat controller has its own pointer to one. Waiting enemies get a calmer copy of theirs;
		// with a turn they get the original back. (Ported from FreeFlowCombatPrototype.)
		// Whoever hunts a shooting player gets a third one, without the circling, stalking and falling back that many styles have.
		// Whoever has the turn or looks for a way keeps his own, only without falling back.
		enum class Style { kOwn, kCalm, kEager, kSteady };
		// Each of them comes without magic too, for creatures that are to bite and not to spit.
		std::array<std::unordered_map<RE::TESCombatStyle*, RE::TESCombatStyle*>, 8> g_copies;
		std::unordered_map<RE::TESCombatStyle*, RE::TESCombatStyle*>                g_origOf;

		RE::TESCombatStyle* CopyFor(RE::TESCombatStyle* a_orig, Style a_style, bool a_mute)
		{
			if (!a_orig || (a_style == Style::kOwn && !a_mute)) return a_orig;
			const bool a_eager = a_style == Style::kEager;
			auto&      known = g_copies[static_cast<std::size_t>(a_style) * 2 + (a_mute ? 1 : 0)];
			if (auto it = known.find(a_orig); it != known.end()) return it->second;
			auto* factory = RE::IFormFactory::GetConcreteFormFactoryByType<RE::TESCombatStyle>();
			auto* copy = factory ? factory->Create() : nullptr;
			if (!copy) return nullptr;
			copy->generalData = a_orig->generalData;
			copy->meleeData = a_style != Style::kCalm ? a_orig->meleeData : decltype(copy->meleeData){};
			copy->closeRangeData = a_orig->closeRangeData;
			copy->longRangeData = a_orig->longRangeData;
			copy->flightData = a_orig->flightData;
			copy->flags = a_orig->flags;
			if (a_eager) {
				copy->generalData.offensiveMult = std::max(a_orig->generalData.offensiveMult, 0.9f);
				copy->generalData.groupOffensiveMult = std::max(a_orig->generalData.groupOffensiveMult, 0.9f);
				copy->closeRangeData.circleMult = copy->closeRangeData.fallbackMult = copy->closeRangeData.flankDistanceMult = copy->closeRangeData.stalkTimeMult = 0.0f;
				copy->longRangeData.strafeMult = 0.0f;
			} else if (a_style == Style::kCalm) {
				copy->generalData.offensiveMult = std::min(a_orig->generalData.offensiveMult, 0.14f);
				copy->closeRangeData.circleMult = std::max(a_orig->closeRangeData.circleMult, 6.0f);
			}
			// Falling back is a walk of a thousand units, a rest there, and the way back: whoever waits his turn that way is gone from the fight.
			// Close by, the ring and the steps back keep the distance.
			copy->closeRangeData.fallbackMult = 0.0f;
			if (a_mute) {
				copy->generalData.magicScoreMult = 0.0f;
				copy->generalData.meleeScoreMult = std::max(copy->generalData.meleeScoreMult, 1.0f);
				copy->generalData.unarmedScoreMult = std::max(copy->generalData.unarmedScoreMult, 1.0f);
			}
			known[a_orig] = copy;
			g_origOf[copy] = a_orig;
			return copy;
		}

		void SetStyle(RE::Actor* a_actor, Style a_style, bool a_mute = false)
		{
			auto* cc = a_actor ? a_actor->GetActorRuntimeData().combatController : nullptr;
			if (!cc) return;
			auto* orig = cc->combatStyle;
			if (auto it = g_origOf.find(orig); it != g_origOf.end()) orig = it->second;
			auto* want = CopyFor(orig, a_style, a_mute);
			if (want && cc->combatStyle != want) cc->combatStyle = want;
		}

		// Something in his hands that kills from afar. The aim assist has its own idea of this, which follows its settings.
		bool Shoots(RE::Actor* a_actor)
		{
			if (a_actor->AsActorState()->GetWeaponState() != RE::WEAPON_STATE::kDrawn) return false;
			for (const bool left : { false, true }) {
				auto*       eq = a_actor->GetEquippedObject(left);
				const auto* w = eq ? eq->As<RE::TESObjectWEAP>() : nullptr;
				if (w && (w->IsBow() || w->IsCrossbow())) return true;
				if (AimAssist::Harmful(w ? (w->IsStaff() ? w->formEnchanting : nullptr) : eq ? eq->As<RE::MagicItem>() : nullptr)) return true;
			}
			return false;
		}

		float Rand(float a, float b) { return std::uniform_real_distribution<float>(a, b)(Rng()); }

		bool IsSwinging(CombatState s) { return s == CombatState::kLightAttack || s == CombatState::kHeavyAttack; }

		// =========================================================================
		// 1) Character::KillImpl hook (vtable[0]:0x10E) — prevents Mach-1 corpse rockets!
		// =========================================================================
		struct SovereignKillImplHook
		{
			static void thunk(RE::Character* a_this, RE::Actor* a_attacker, float a_damage, bool a_sendEvent, bool a_ragdollInstant)
			{
				if (a_this && !a_this->IsPlayerRef() && SovereignEngine::InWorld()) {
					if (auto* ctrl = a_this->GetCharController()) {
						RE::hkVector4 v{};
						ctrl->GetLinearVelocityImpl(v);
						alignas(16) float vf[4]{};
						_mm_store_ps(vf, v.quad);
						const float h = std::hypot(vf[0], vf[1]);
						if (h > 1.8f || vf[2] > 0.6f) {
							const float k = (h > 1.8f && h > 0.001f) ? (1.8f / h) : 1.0f;
							ctrl->SetLinearVelocityImpl(RE::hkVector4(vf[0] * k, vf[1] * k, std::min(vf[2], 0.5f), vf[3]));
						}
					}
				}
				// The death event may come a few frames after this. Without a hand-over the body would jump out of the clip it was in.
				if (a_this && !a_this->IsPlayerRef() && !a_ragdollInstant && !a_this->IsInKillMove() &&
				    !SovereignPairedFinisher::Get().IsParticipant(a_this->GetFormID()) && !SovereignPairedFinisher::WasInKillmove(a_this->GetFormID())) {
					SovereignPoseDriver::Get().BlendIntoDeath(a_this);
				}
				func(a_this, a_attacker, a_damage, a_sendEvent, a_ragdollInstant);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// =========================================================================
		// 2) Character::NotifyAnimationGraph hook (vtable[3]:0x01)
		//    TURN-TAKING (stops 5 bandits or wolves swinging at once!),
		//    volleys of archers and mages, and limp bodies after killmoves.
		// =========================================================================
		struct SovereignNpcNotifyHook
		{
			static bool thunk(RE::IAnimationGraphManagerHolder* a_this, const RE::BSFixedString& a_event)
			{
				if (a_this && a_event.c_str() && SovereignEngine::InWorld()) {
					const std::string_view sv(a_event.c_str());
					const bool isDeathAnim = EqualsIC(sv, "DeathAnim") || EqualsIC(sv, "DeathAnimation") ||
					                         EqualsIC(sv, "DeathStart") || EqualsIC(sv, "DeathWaitStart");
					const bool isRagdoll = EqualsIC(sv, "Ragdoll");
					const bool isSprintStart = EqualsIC(sv, "SprintStart");
					const bool isBashStart = IsBashStartEvent(sv);
					const bool isAtkStart = IsAttackStartEvent(sv);
					const bool isStagger = Poise::Others() && Poise::IsStaggerEvent(sv);
					const bool maybeRanged = !g_bypassRangedGate && (
						StartsWithIC(sv, "bowrelease") || StartsWithIC(sv, "arrowrelease") ||
						StartsWithIC(sv, "attackrelease") || StartsWithIC(sv, "crossbowattack") ||
						IsAimedCastStart(sv) || StartsWithIC(sv, "attackstart") || StartsWithIC(sv, "bowattackstart") ||
						StartsWithIC(sv, "crossbowattackstart"));

					if (isStagger || isDeathAnim || isRagdoll || isSprintStart || isBashStart || isAtkStart || maybeRanged) {
						static const std::ptrdiff_t kOffset = [] {
							const auto* dummy = reinterpret_cast<const RE::Character*>(0x1000);
							const auto* base = static_cast<const RE::IAnimationGraphManagerHolder*>(dummy);
							return reinterpret_cast<const std::uint8_t*>(base) - reinterpret_cast<const std::uint8_t*>(dummy);
						}();
						auto* actor = reinterpret_cast<RE::Character*>(reinterpret_cast<std::uint8_t*>(a_this) - kOffset);
						if (actor && actor->GetFormType() == RE::FormType::ActorCharacter && !actor->IsPlayerRef()) {
							const auto fid = actor->GetFormID();
							const auto now = Clock::now();
							const bool finActive = g_gate.finisherActive.load(std::memory_order_relaxed);

							if (isStagger) {
								const bool ok = func(a_this, a_event);
								if (ok) Poise::Heard(fid, sv);
								return ok;
							}

							// a) Deaths. An ordinary one plays the death animation (Underdog through OAR), blended in from whatever pose the body
							//    was in. Whoever is or has just been in a killmove is already on the ground: ragdoll, never up again.
							if (isDeathAnim) {
								if (actor->IsInKillMove() || SovereignPairedFinisher::Get().IsParticipant(fid) || SovereignPairedFinisher::WasInKillmove(fid)) {
									logger::info("Death: {:08X} out of a killmove, ragdoll", fid);
									SovereignPoseDriver::Get().EndDeathBlend(fid);
									return func(a_this, RE::BSFixedString("Ragdoll"));
								}
								if (actor->IsInMidair() && SovereignFSM::IsHumanoidActor(actor)) {
									logger::info("Death: {:08X} in the air, ragdoll", fid);
									SovereignPoseDriver::Get().EndDeathBlend(fid);
									return func(a_this, RE::BSFixedString("Ragdoll"));
								}
								const bool ok = func(a_this, a_event);
								if (ok) SovereignPoseDriver::Get().BlendIntoDeath(actor);
								logger::info("Death: {:08X} plays its death animation (accepted={})", fid, ok);
								return ok;
							}
							if (isRagdoll) {
								SovereignPoseDriver::Get().EndDeathBlend(fid);
								return func(a_this, a_event);
							}

							// b) Never allow bystanders to sprint or swing into an active paired killmove!
							if ((isSprintStart || isAtkStart || isBashStart) && finActive &&
							    !SovereignPairedFinisher::Get().IsParticipant(fid) && !Clash::Holds(fid)) {
								return false;
							}

								// c0) A creature that is to bite does not spit
								if (IsAimedCastStart(sv)) {
									std::scoped_lock l(g_gate.lock);
									if (g_gate.mute.contains(fid)) return false;
								}
								// c) Volleys. Archers under the director draw only when the volley says so and loose only together. A mage's cast cannot be
								//    held once it is charged, so its start is gated instead; one that has waited long enough may cast on its own.
								//    Decided under the lock, sent after it: listeners of this event may send another one from inside the call, which
								//    comes back into this hook on the same thread.
								if (maybeRanged && GetSettings().enabled && GetSettings().rangedVolleyEnabled &&
								    !HasConcentrationSpellEquipped(actor)) {
									bool       firstSight = false;
									const auto decide = [&]() -> int {  // 0 not ours, 1 let it go, 2 hold it back
										std::scoped_lock l(g_gate.lock);
										auto rit = g_gate.ranged.find(fid);
										if (rit == g_gate.ranged.end()) return 0;
										auto& rg = rit->second;
										if (rg.isMage) {
											if (!IsAimedCastStart(sv)) return 0;
											firstSight = g_gate.eventsSeen.emplace(sv).second;
											const float patience = 1.5f * g_gate.volleyInterval;
											const float ago = std::chrono::duration<float>(now - rg.lastCast).count();
											const bool  otherHand = rg.casting && ago < 0.3f;
											if (g_gate.volleyPhase == 0 && ago < patience && !otherHand) return 2;
											rg.casting = true;
											rg.lastCast = now;
											return 1;
										}
										// Bows send bowAttackStart, crossbows attackStart; both shoot on the release
										const bool draw = StartsWithIC(sv, "bowattackstart") ||
										                  (rg.isCrossbow && (StartsWithIC(sv, "crossbowattackstart") || StartsWithIC(sv, "attackstart")));
										if (!draw && !IsRangedReleaseEvent(sv, false)) return 0;
										firstSight = g_gate.eventsSeen.emplace(sv).second;
										if (draw) return g_gate.volleyPhase == 1 ? 1 : 2;
										if ((rg.holdingShot && std::chrono::duration<float>(now - rg.heldSince).count() > 30.0f)) {
											rg.holdingShot = false;
											return 1;
										}
										if (!rg.holdingShot) {
											rg.holdingShot = true;
											rg.heldSince = now;
											rg.heldEventName = std::string(sv);
										}
										return 2;
									};
									const int d = decide();
									if (firstSight) logger::info("Director: volley gate sees '{}' for the first time ({:08X}, {})", sv, fid, d == 1 ? "passed" : "held back");
									if (d == 1) return func(a_this, a_event);
									if (d == 2) return false;
								}

							// d) Per-actor bash spam guard (max 1 bash per 5s!)
							if (isBashStart) {
								bool tooSoon = false;
								{
									std::scoped_lock l(g_gate.lock);
									auto bit = g_gate.lastBashAt.find(fid);
									tooSoon = bit != g_gate.lastBashAt.end() && std::chrono::duration<float>(now - bit->second).count() < 5.0f;
								}
								if (tooSoon) {
									func(a_this, RE::BSFixedString("blockStop"));
									return false;
								}
							}

							// e) one at a time (only for enemies that are after the player):
							//    Followers, city guards, Civil War allies & NPC-vs-NPC brawls are 100% untouched!
							if (isAtkStart && !g_bypassRangedGate && ClipBank::Get().IsLoaded() && GetSettings().enabled && GetSettings().threatDirectorEnabled) {
								auto* player = RE::PlayerCharacter::GetSingleton();
								if (IsHostileTargetingPlayer(actor, player)) {
									bool       mage = false, crossbow = false;
									const bool ranged = IsRangedEnemy(actor, &mage, &crossbow);
									if (SovereignFSM::IsHumanoidActor(actor) && !ranged) {
										return false;
									}
									if (crossbow) return func(a_this, a_event);  // volleys are off or he is not in the fight yet
									std::scoped_lock l(g_gate.lock);
									if (!g_gate.turns.contains(fid) || now < g_gate.nextAllowedImpact) {
										return false;
									}
									// Its own idea is as good as ours if it is not busy and the blow will get there
									if (const auto cit = g_gate.creatures.find(fid); cit != g_gate.creatures.end()) {
										const auto& c = cit->second;
										if (c.busy || !LandsOn(c.dist, c.away, c.flee, c.strike, SwingOf(c.model, sv))) return false;
									}
									const int minGapMs = static_cast<int>(std::clamp(GetSettings().minImpactSpacingSec, 0.25f, 1.5f) * 1000.0f);
									g_gate.nextAllowedImpact = now + std::chrono::milliseconds(minGapMs);
									if (isBashStart) {
										g_gate.lastBashAt[fid] = now;
									}
								}
							}
							if (isAtkStart && !SovereignFSM::IsHumanoidActor(actor)) {
								const bool ok = func(a_this, a_event);
								if (ok) {
									std::scoped_lock l(g_gate.lock);
									g_gate.started[fid] = std::string(sv);
								}
								return ok;
							}
						}
					}
				}
				return func(a_this, a_event);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// The player's own events: only to notice when another mod staggers the player
		struct PlayerNotifyHook
		{
			static bool thunk(RE::IAnimationGraphManagerHolder* a_this, const RE::BSFixedString& a_event)
			{
				if (a_event.c_str() && !Poise::Others() && EqualsIC(a_event.c_str(), "staggerStart") && SovereignHitEngine::Get().ReactedOurselves()) return false;
				const bool ok = func(a_this, a_event);
				if (ok && a_event.c_str() && Poise::Others() && Poise::IsStaggerEvent(a_event.c_str())) Poise::Heard(0x14, a_event.c_str());
				return ok;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// The time an actor's animations get in a frame
		struct PaceHook
		{
			static void thunk(RE::Character* a_this, float a_delta)
			{
				if (a_this && g_anyTempo.load(std::memory_order_relaxed)) {
					std::shared_lock l(g_tempoLock);
					if (const auto it = g_tempo.find(a_this->GetFormID()); it != g_tempo.end() && Clock::now() < it->second.until) a_delta *= it->second.by;
				}
				func(a_this, a_delta);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// =========================================================================
		// 3) GetAdvanceRadii — keeps waiting enemies on the semicircle ring!
		// =========================================================================
		struct SovereignAdvanceRadiiHook
		{
			static void thunk(RE::Actor* a_attacker, RE::Actor* a_target, float* a_inner, float* a_outer)
			{
				func(a_attacker, a_target, a_inner, a_outer);
				if (!a_attacker || !a_inner || !a_outer || a_attacker->IsPlayerRef() || !SovereignEngine::InWorld()) return;

				const auto fid = a_attacker->GetFormID();
				if (Clash::Holds(fid)) return;
				if (g_gate.finisherActive.load(std::memory_order_relaxed) && !SovereignPairedFinisher::Get().IsParticipant(fid)) {
					const float kKmRing = std::max(240.0f, GetSettings().killmoveCrowdRingUnits) + 45.0f;
					if (*a_inner < kKmRing) {
						const float add = kKmRing - *a_inner;
						*a_inner = kKmRing;
						*a_outer += add;
					}
					return;
				}

				float floorU = 0.0f;
				{
					std::scoped_lock l(g_gate.lock);
					if (auto it = g_gate.waiterRingU.find(fid); it != g_gate.waiterRingU.end()) floorU = it->second;
				}
				if (floorU > 0.0f) {
					const float radBonus = (a_attacker->Get3D() ? std::max(0.0f, a_attacker->Get3D()->worldBound.radius - 28.0f) : 0.0f);
					const float targetInner = floorU + radBonus;
					if (*a_inner < targetInner) {
						const float add = targetInner - *a_inner;
						*a_inner = targetInner;
						*a_outer += add;
					}
				}
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	namespace
	{
		// Average courage makes an actor run for its life once the fight goes badly. That suits a bandit or a wolf. What is dead already, or a machine,
		// has no such thing, and Skyrim says so for nearly all of them; the one-handed male draugr that waits in ambush (000567C8, the ones in
		// Dustman's Cairn) was forgotten. Set in memory only, on the kind and not on the save. Spells that frighten lower the value and still work.
		void NoFear(RE::Actor* a_actor)
		{
			constexpr float kFearless = static_cast<float>(RE::ACTOR_CONFIDENCE::kFoolhardy);
			auto*           values = a_actor->AsActorValueOwner();
			const float     was = values->GetBaseActorValue(RE::ActorValue::kConfidence);
			if (was >= kFearless) return;
			static auto* undead = RE::TESForm::LookupByID<RE::BGSKeyword>(0x00013796);
			static auto* machine = RE::TESForm::LookupByID<RE::BGSKeyword>(0x0001397A);
			const auto*  race = a_actor->GetRace();
			if (!race || SovereignFSM::IsHumanoidActor(a_actor) || !((undead && race->HasKeyword(undead)) || (machine && race->HasKeyword(machine)))) return;
			if (auto* base = a_actor->GetActorBase()) {
				base->aiData.confidence1 = base->aiData.confidence2 = false;  // three bits, 4 in all
				base->aiData.confidence3 = true;
			}
			const bool taken = values->GetBaseActorValue(RE::ActorValue::kConfidence) >= kFearless;
			if (!taken) values->SetActorValue(RE::ActorValue::kConfidence, kFearless);
			logger::info("Director: {:08X} knows no fear any more, courage {:.0f} -> {:.0f}{}", a_actor->GetFormID(), was, values->GetActorValue(RE::ActorValue::kConfidence), taken ? "" : " (set on the actor)");
		}
	}

	SovereignEnemyDirector& SovereignEnemyDirector::Get()
	{
		static SovereignEnemyDirector instance;
		return instance;
	}

	void SovereignEnemyDirector::Install()
	{
		if (_installed) return;
		_installed = true;

		{
			REL::Relocation<std::uintptr_t> vtbl0{ RE::VTABLE_Character[0] };
			SovereignKillImplHook::func = vtbl0.write_vfunc(0x10E, SovereignKillImplHook::thunk);
			PaceHook::func = vtbl0.write_vfunc(0x7D, PaceHook::thunk);
		}
		{
			REL::Relocation<std::uintptr_t> vtbl3{ RE::VTABLE_Character[3] };
			SovereignNpcNotifyHook::func = vtbl3.write_vfunc(0x01, SovereignNpcNotifyHook::thunk);
			REL::Relocation<std::uintptr_t> player{ RE::VTABLE_PlayerCharacter[3] };
			PlayerNotifyHook::func = player.write_vfunc(0x01, PlayerNotifyHook::thunk);
		}

		if (!REL::Module::IsAE()) {
			logger::info("SovereignEnemyDirector: this version of the game has no known place to set how close waiting enemies walk");
			return;
		}
		// Look for the call itself: its place inside the function differs between versions. A wrong match would have to point at this very function.
		const auto                    target = REL::ID(kAdvanceRadii).address();
		std::array<std::uintptr_t, 4> sites{};
		for (std::size_t i = 0; i < sites.size(); ++i) {
			const auto from = REL::ID(kAdvanceRadiiCallers[i]).address();
			for (std::uintptr_t at = from + 0x100; at < from + 0x1C0 && !sites[i]; ++at) {
				std::int32_t rel = 0;
				std::memcpy(&rel, reinterpret_cast<const void*>(at + 1), 4);
				if (*reinterpret_cast<const std::uint8_t*>(at) == 0xE8 && at + 5 + static_cast<std::intptr_t>(rel) == target) sites[i] = at;
			}
		}
		if (std::ranges::find(sites, std::uintptr_t{}) != sites.end()) {
			logger::warn("SovereignEnemyDirector: another mod decides how close waiting enemies walk, or this version of the game does it differently");
			return;
		}
		for (const auto at : sites) SovereignAdvanceRadiiHook::func = SKSE::GetTrampoline().write_call<5>(at, SovereignAdvanceRadiiHook::thunk);
		logger::info("SovereignEnemyDirector: installed");
	}

	void SovereignEnemyDirector::LoadAttacks(std::string_view a_clips, std::string_view a_sets)
	{
		const auto t0 = std::chrono::steady_clock::now();
		const auto n = g_attacks.Load(a_clips, a_sets);
		const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
		if (n) logger::info("Creatures: {} attacks of {} kinds measured in {} ms", n, g_attacks.Projects(), ms);
		else logger::warn("Creatures: the game's animation data could not be read ({} and {} bytes), their attacks are guessed", a_clips.size(), a_sets.size());
	}

	void SovereignEnemyDirector::NotifyBlow(RE::FormID a_id, float a_dist)
	{
		std::scoped_lock l(g_gate.lock);
		g_gate.contacts[a_id] = a_dist;
	}

	float SovereignEnemyDirector::StrikeOf(const Enemy& a_e) const
	{
		const auto it = _reach.find(a_e.race);
		return it != _reach.end() ? it->second.now : a_e.base;
	}

	// Where the player is off to, and once a second what the creature can do. a_dx, a_dy: from it to the player.
	void SovereignEnemyDirector::Look(RE::Actor* a_actor, Enemy& a_e, float a_dx, float a_dy, float a_pvx, float a_pvy, float a_dt)
	{
		const float flat = std::max(1.0f, std::hypot(a_dx, a_dy));
		a_e.away = std::clamp((a_pvx * a_dx + a_pvy * a_dy) / flat, -600.0f, 600.0f);
		a_e.flee += (std::clamp(a_e.away, 0.0f, 420.0f) - a_e.flee) * std::min(1.0f, a_dt / 0.9f);
		if (_clock < a_e.lookAt || SovereignFSM::IsHumanoidActor(a_actor) || a_e.endAt >= 0.0f || a_actor->AsActorState()->GetAttackState() != RE::ATTACK_STATE_ENUM::kNone) return;
		a_e.lookAt = _clock + 1.0f;
		if (const auto* proc = a_actor->GetActorRuntimeData().currentProcess; proc && proc->high) {
			using D = RE::Movement::SPEED_DIRECTIONS;
			const float run = proc->high->currentMovementType.defaultData.speeds[D::kForward][RE::Movement::MaxSpeeds::kRun] * 0.01f * a_actor->AsActorValueOwner()->GetActorValue(RE::ActorValue::kSpeedMult);
			if (run > 60.0f && run < 1500.0f) a_e.run = run;
		}
		if (!a_e.model.empty()) return;
		auto* race = a_actor->GetRace();
		if (!race) return;
		const auto* npc = a_actor->GetActorBase();
		const char* model = race->behaviorGraphs[npc && npc->IsFemale() ? 1 : 0].GetModel();
		if (!model || !*model) model = race->behaviorGraphs[0].GetModel();
		a_e.model = model && *model ? model : "?";
		a_e.race = race->GetFormID();
		const auto* held = a_actor->GetEquippedObject(false);
		const auto* w = held ? held->As<RE::TESObjectWEAP>() : nullptr;
		const float scale = std::clamp(a_actor->GetScale(), 0.4f, 3.0f);
		const float reach = w && !w->IsHandToHandMelee() ? SovereignFSM::GetWeaponReachUnits(a_actor) : race->data.unarmedReach;
		const float bound = a_actor->Get3D() ? a_actor->Get3D()->worldBound.radius : 60.0f;
		a_e.base = Approach::Strike(reach * scale, bound);
		_reach.try_emplace(a_e.race, Reach{ a_e.base, 0.0f });
		logger::info("Creature {:08X} ({}): runs {:.0f}, reach {:.0f}, size {:.0f}, strikes from {:.0f}", a_actor->GetFormID(), a_e.model, a_e.run, reach * scale, bound, StrikeOf(a_e));
	}

	// Our own way of starting a creature's attack does not tell the game that there is one: it finds out with the swing, a tenth of a second
	// before the blow. Until then it would think the creature idle and give it other ideas, and nobody would see the attack coming.
	void SovereignEnemyDirector::BeginBlow(RE::Actor* a_actor, Enemy& a_e, std::string_view a_event)
	{
		a_e.swing = SwingOf(a_e.model, a_event);
		a_e.hitAt = _clock + a_e.swing.hit;
		a_e.endAt = _clock + a_e.swing.length;
		a_e.hitDist = -1.0f;
		a_e.begun = a_e.touched = a_e.judged = a_e.dodged = a_e.answer = false;
		const auto* proc = a_actor->GetActorRuntimeData().currentProcess;
		const auto* data = proc && proc->high ? proc->high->attackData.get() : nullptr;
		a_e.power = data && data->data.flags.any(RE::AttackData::AttackFlag::kPowerAttack);
		auto* st = a_actor->AsActorState();
		if (st->GetAttackState() == RE::ATTACK_STATE_ENUM::kNone) st->actorState1.meleeAttackState = RE::ATTACK_STATE_ENUM::kDraw;
	}

	// Is it in the middle of an attack? Also learns from the outcome how far its blows really reach.
	bool SovereignEnemyDirector::InBlow(RE::Actor* a_actor, Enemy& a_e, float a_dist, float a_face)
	{
		using State = RE::ATTACK_STATE_ENUM;
		auto*      st = a_actor->AsActorState();
		const auto state = st->GetAttackState();
		const bool reels = a_actor->IsStaggering();
		if (a_e.endAt < 0.0f) return state != State::kNone && !reels;
		a_e.begun = a_e.begun || state > State::kDraw;
		if (_clock >= a_e.hitAt && a_e.hitDist < 0.0f) {
			a_e.hitDist = a_dist;
			a_e.hitFace = a_face;
			a_e.dodged = SovereignFSM::Get().IsInIFrames(0x14);
		}
		if (!a_e.judged && a_e.race && _clock >= a_e.hitAt + 0.18f) {
			a_e.judged = true;
			auto&       reach = _reach[a_e.race];
			const float strike = reach.now;
			if (!a_e.touched && !a_e.dodged && !reels && a_e.swing.known && a_e.hitFace < 0.7f && a_e.hitDist <= strike) {
				reach.now = std::max({ strike * 0.92f, 0.6f * a_e.base, 0.95f * reach.seen });
			}
			logger::info("Creature {:08X}: blow {} at {:.0f} units, reach {:.0f}{}", a_actor->GetFormID(), a_e.dodged ? "dodged" : a_e.touched ? "touched" : "missed", a_e.hitDist, strike, reach.now != strike ? std::format(" -> {:.0f}", reach.now) : "");
		}
		const bool over = reels || (a_e.begun && state == State::kNone) || _clock > a_e.endAt + (state == State::kNone ? 0.0f : 0.3f);
		if (!over) return true;
		if (state == State::kDraw) st->actorState1.meleeAttackState = State::kNone;
		a_e.endAt = a_e.hitAt = -1.0f;
		a_e.answer = false;
		return false;
	}

	void SovereignEnemyDirector::LeaveFight(RE::FormID a_id, Enemy& a_e)
	{
		auto* a = RE::TESForm::LookupByID<RE::Actor>(a_id);
		SetStyle(a, Style::kOwn);
		if (a_e.armour) SovereignFSM::Get().SetCreatureArmour(a_id, 0);
		if (a && a_e.endAt >= 0.0f && a->AsActorState()->GetAttackState() == RE::ATTACK_STATE_ENUM::kDraw) a->AsActorState()->actorState1.meleeAttackState = RE::ATTACK_STATE_ENUM::kNone;
		a_e.endAt = a_e.hitAt = -1.0f;
		a_e.armour = 0;
	}

	void SovereignEnemyDirector::RestoreStyles()
	{
		for (const auto& [id, e] : _enemies) SetStyle(RE::TESForm::LookupByID<RE::Actor>(id), Style::kOwn);
	}

	void SovereignEnemyDirector::ForgetBlows()
	{
		for (auto& [id, b] : _blows) {
			SovereignFSM::Get().SetCreaturePeril(id, false);
			if (b.watch.Shown()) SovereignHitEngine::Get().EndTelegraph(RE::TESForm::LookupByID<RE::Actor>(id));
		}
		_blows.clear();
	}

	void SovereignEnemyDirector::WatchBlows(RE::PlayerCharacter* a_player, float a_dt)
	{
		auto* lists = RE::ProcessLists::GetSingleton();
		if (!GetSettings().unblockableHeavyEnemies || !lists) {
			if (!_blows.empty()) ForgetBlows();
			return;
		}
		for (auto& [id, b] : _blows) b.seen = false;
		const auto here = a_player->GetPosition();
		for (auto& h : lists->highActorHandles) {
			const auto p = h.get();
			auto*      a = p.get();
			if (!a || SovereignFSM::IsHumanoidActor(a)) continue;
			const auto id = a->GetFormID();
			const auto state = static_cast<int>(a->AsActorState()->GetAttackState());
			const bool known = _blows.contains(id);
			if ((state == 0 && !known) || !a->Is3DLoaded()) continue;
			auto*       proc = a->GetActorRuntimeData().currentProcess;
			const auto* attack = proc && proc->high ? proc->high->attackData.get() : nullptr;
			using Flag = RE::AttackData::AttackFlag;
			const bool power = attack && attack->data.flags.any(Flag::kPowerAttack) && !attack->data.flags.any(Flag::kBashAttack) && IsActorCombatCapable(a) &&
			                   !a->IsStaggering() && !a->IsInKillMove() && here.GetDistance(a->GetPosition()) < 1200.0f && IsHostileTargetingPlayer(a, a_player);
			if (!known && !power) continue;
			auto& b = _blows[id];
			b.seen = true;
			if (!known) {
				const auto cls = SovereignFSM::ClassifyWeapon(a);
				b.strong = Overpowers(Poise::ListedStrength(a), Poise::Weight(a), cls != WeaponClassId::kUnarmed, cls == WeaponClassId::kGreatsword2H || cls == WeaponClassId::kHeavy2H, Poise::Boss(a));
			}
			switch (b.watch.Step(a_dt, state, power && b.strong, attack)) {
			case BlowWatch::Sign::kBegin:
				SovereignHitEngine::Get().PlayTelegraph(a, true, true, 2.0f, attack);
				logger::info("Creature {:08X} winds up a power attack: {}, dist {:.0f}", id, TextOf(attack->event.c_str()), here.GetDistance(a->GetPosition()));
				break;
			case BlowWatch::Sign::kEnd:
				SovereignHitEngine::Get().EndTelegraph(a);
				break;
			default:
				break;
			}
			if (b.watch.Dangerous() != b.dangerous) {
				b.dangerous = !b.dangerous;
				SovereignFSM::Get().SetCreaturePeril(id, b.dangerous);
			}
			if (!b.watch.Shown() && !b.dangerous && state == 0) b.seen = false;  // over
		}
		std::erase_if(_blows, [](auto& kv) {
			if (kv.second.seen) return false;
			if (kv.second.watch.Shown()) SovereignHitEngine::Get().EndTelegraph(RE::TESForm::LookupByID<RE::Actor>(kv.first));
			if (kv.second.dangerous) SovereignFSM::Get().SetCreaturePeril(kv.first, false);
			return true;
		});
	}

	void SovereignEnemyDirector::Clear()
	{
		ForgetBlows();
		for (auto& [id, e] : _enemies) LeaveFight(id, e);
		_volleyIds.clear();
		_archers.clear();
		_volleyDue = false;
		_volleyPhase = 0;
		_volleyNext = _volleyAt = 0.0f;
		_enemies.clear();
		_pursuit.Reset();
		_spitting.Reset();
		CreatureMotion::Clear();
		_clock = 0.0f;
		_gap = _lastSwingAt = _lastLullLog = _calmUntil = _nextStepBack = _nextSightLog = 0.0f;
		std::scoped_lock l(g_gate.lock);
		g_gate.turns.clear();
		g_gate.waiterRingU.clear();
		g_gate.ranged.clear();
		g_gate.lastBashAt.clear();
		g_gate.creatures.clear();
		g_gate.started.clear();
		g_gate.contacts.clear();
		g_gate.mute.clear();
		g_gate.repel = false;
		g_gate.volleyPhase = 0;
		g_gate.finisherActive.store(false, std::memory_order_relaxed);
	}

	void SovereignEnemyDirector::Repel(RE::FormID a_skip, float a_radius, float a_calmSec)
	{
		std::scoped_lock l(g_gate.lock);
		g_gate.repel = true;
		g_gate.repelSkip = a_skip;
		g_gate.repelRadius = a_radius;
		g_gate.repelCalm = a_calmSec;
		g_gate.nextAllowedImpact = std::max(g_gate.nextAllowedImpact, Clock::now() + std::chrono::milliseconds(static_cast<int>(a_calmSec * 1000.0f)));
	}

	void SovereignEnemyDirector::NotifyPlayerParryYield(float a_yieldSec)
	{
		_gap = std::max(_gap, std::clamp(a_yieldSec, 0.25f, 1.2f));
		std::scoped_lock l(g_gate.lock);
		g_gate.nextAllowedImpact = Clock::now() + std::chrono::milliseconds(static_cast<int>(a_yieldSec * 1000.0f));
	}

	// Up to two enemies press in, the rest circle. The next attack goes to whoever can reach the player right now, on foot or
	// with a running attack, so a slow walker never holds everybody up. Impacts are kept apart instead of whole attacks.
	void SovereignEnemyDirector::Tick(RE::PlayerCharacter* a_player, float a_dt)
	{
		const auto& cfg = GetSettings();
		if (!cfg.enabled || !cfg.threatDirectorEnabled) {
			// Switched off in the middle of a fight: nobody stays calm, ducked or with a held-back arrow
			if (!_enemies.empty() || _volleyPhase != 0) Clear();
			return;
		}
		if (!a_player || a_player->IsDead() || !ClipBank::Get().IsLoaded()) return;
		auto* pl = RE::ProcessLists::GetSingleton();
		if (!pl) return;

		WatchBlows(a_player, a_dt);
		_clock += a_dt;
		_gap = std::max(0.0f, _gap - a_dt);
		_pruneIn -= a_dt;
		if (_pruneIn <= 0.0f) {
			_pruneIn = 4.0f;
			SovereignFSM::Get().PruneStaleActors();
			SovereignPoseDriver::Get().PruneStaleActors();
		}

		auto&      fsm = SovereignFSM::Get();
		const auto now = Clock::now();
		const auto ppos = a_player->GetPosition();
		const bool finisherActive = SovereignPairedFinisher::Get().IsActive() || a_player->IsInKillMove() || Clash::Running();  // the others wait for either
		g_gate.finisherActive.store(finisherActive, std::memory_order_relaxed);

		struct Candidate
		{
			RE::Actor*  actor{ nullptr };
			float       dist{ 0.0f };
			bool        humanoid{ true }, ranged{ false }, isMage{ false }, isCrossbow{ false };
			CombatState state{ CombatState::kLocomotion };
			bool        swinging{ false };
			bool        reeling{ false };  // in a stagger that is not ours
			bool        blocked{ false };  // rock, wall or an edge between it and the player
			bool        casting{ false };  // a creature that spits
			bool        fleeing{ false };
			Carry       carry{ Carry::kNone };
			bool        Away() const { return carry == Carry::kWall || carry == Carry::kUnder; }  // nothing to be done with it until it is down again
		};
		DropTempos();
		std::unordered_map<RE::FormID, std::string> started;
		std::unordered_map<RE::FormID, float>       contacts;
		{
			std::scoped_lock l(g_gate.lock);
			started.swap(g_gate.started);
			contacts.swap(g_gate.contacts);
		}
		float pvx = 0.0f, pvy = 0.0f;
		if (!SovereignPoseDriver::Velocity(a_player, pvx, pvy)) pvx = pvy = 0.0f;
		const bool shooter = cfg.pursuitStrength > 0.0f && Shoots(a_player);
		const auto facing = [&](RE::Actor* a) {
			const auto d = ppos - a->GetPosition();
			return std::abs(std::remainder(std::atan2(d.x, d.y) - a->data.angle.z, 6.28318531f));
		};
		std::vector<Candidate>         enemies;
		std::unordered_set<RE::FormID> activeRangedIds, seen;
		int  colossalCount = 0, meleeCount = 0, rangedCount = 0;
		float blades = 0.0f;  // melee threat: 1 for everybody close enough to strike, less for those still on their way or helpless
		bool anySwing = false;
		const float maxRange = std::clamp(cfg.directorRangeUnits, 600.0f, 2000.0f);
		for (auto& h : pl->highActorHandles) {
			auto  ptr = h.get();
			auto* act = ptr.get();
			if (!act || !IsActorCombatCapable(act) || !act->IsInCombat() || !IsHostileTargetingPlayer(act, a_player)) continue;
			if (Clash::Holds(act->GetFormID()) || Clash::Reels(act->GetFormID())) continue;
			Candidate c;
			c.actor = act;
			c.dist = ppos.GetDistance(act->GetPosition());
			c.ranged = IsRangedEnemy(act, &c.isMage, &c.isCrossbow);
			NoFear(act);
			if (c.dist > (c.ranged ? kArcherRange : maxRange)) continue;
			c.carry = CreatureMotion::Look(act);
			if (const auto* cc = act->GetActorRuntimeData().combatController; cc && cc->state) c.fleeing = !c.ranged && cc->state->isFleeing;
			c.humanoid = SovereignFSM::IsHumanoidActor(act);
			c.state = fsm.GetState(act->GetFormID());
			c.reeling = (Poise::Others() && Poise::Reeling(act)) || (!c.humanoid && act->IsStaggering());
			c.swinging = c.humanoid ? IsSwinging(c.state) : (!c.ranged && act->AsActorState()->GetAttackState() != RE::ATTACK_STATE_ENUM::kNone);
			if (const auto it = _enemies.find(act->GetFormID()); it != _enemies.end() && !c.ranged) {
				auto&      e = it->second;
				const auto at = act->GetPosition();
				Look(act, e, ppos.x - at.x, ppos.y - at.y, pvx, pvy, a_dt);
				if (!c.humanoid) {
					c.casting = e.spits && CastsNow(act);
					if (!e.spits && !HasConcentrationSpellEquipped(act)) {
						for (const bool left : { false, true }) {
							auto* eq = act->GetEquippedObject(left);
							auto* sp = eq ? eq->As<RE::SpellItem>() : nullptr;
							if (sp && AimAssist::Harmful(sp)) {
								e.spits = true;
								logger::info("Creature {:08X} can spit ({}) and bites all the same", it->first, sp->GetName());
								break;
							}
						}
					}
					if (const auto s = started.find(it->first); s != started.end() && e.endAt < 0.0f) {
						BeginBlow(act, e, s->second);
						logger::info("Creature {:08X} attacks by itself: {}, dist {:.0f}", it->first, s->second, c.dist);
					}
					if (const auto h = contacts.find(it->first); h != contacts.end() && e.race) {
						e.touched = true;
						auto& reach = _reach[e.race];
						reach.seen = std::max(reach.seen, std::min(h->second, 460.0f));
						reach.now = std::max(reach.now, reach.seen);
					}
					c.swinging = InBlow(act, e, c.dist, facing(act));
				}
			}
			anySwing = anySwing || c.swinging;
			if (!c.humanoid) {
				const float rad = act->Get3D() ? act->Get3D()->worldBound.radius : 0.0f;
				if (act->GetScale() >= 1.20f || rad >= 70.0f) ++colossalCount;
			}
			if (c.ranged) {
				++rangedCount;
				activeRangedIds.insert(act->GetFormID());
				seen.insert(act->GetFormID());
			} else {
				if (c.dist <= 950.0f && !c.Away()) ++meleeCount;
				const bool out = c.reeling || c.state == CombatState::kStagger || c.state == CombatState::kGuardBroken;
				blades += c.swinging ? 1.0f : std::clamp((950.0f - c.dist) / 500.0f, 0.0f, 1.0f) * (out || (_enemies.contains(act->GetFormID()) && _enemies[act->GetFormID()].blockedSince >= 0.0f) || c.Away() || c.fleeing ? 0.35f : 1.0f);
				seen.insert(act->GetFormID());
			}
			enemies.push_back(c);
		}
		// Seeing the player is not the same as getting to him. Whoever has something in the way must not lunge at it, must not keep a turn, and
		// must not be told to stand at a distance: the game then walks it round. Those who can get there fight as if the others were not there.
		int able = 0;
		for (auto& c : enemies) {
			if (c.ranged || c.dist > 950.0f) continue;
			const auto it = _enemies.find(c.actor->GetFormID());
			if (it == _enemies.end()) {
				++able;
				continue;
			}
			auto&      e = it->second;
			const auto pos = c.actor->GetPosition();
			if (c.fleeing != (e.fledAt >= 0.0f)) {
				logger::info("Director: {:08X} {}, dist {:.0f}, {:.0f} units above him, {}", it->first, c.fleeing ? "runs away" : "no longer runs away", c.dist, pos.z - ppos.z, e.blockedSince >= 0.0f ? "no straight way" : "way clear");
				e.fledAt = c.fleeing ? _clock : -1.0f;
				if (const auto* cc = c.actor->GetActorRuntimeData().combatController; c.fleeing && cc && cc->state) {
					const auto& s = *cc->state;
					logger::info("Director:   courage {:.0f}, health {:.0f} %, courage modifier {:.2f}, marks {} {} {} {} {} {}, group flees {}", c.actor->AsActorValueOwner()->GetActorValue(RE::ActorValue::kConfidence),
						100.0f * c.actor->AsActorValueOwner()->GetActorValue(RE::ActorValue::kHealth) / std::max(1.0f, c.actor->AsActorValueOwner()->GetPermanentActorValue(RE::ActorValue::kHealth)), s.confidenceModifier, s.isDetected, s.targetLost, s.unk07, s.unk08, s.unk09, s.unk0A,
						cc->combatGroup ? cc->combatGroup->fleeCount : 0u);
				}
			}
			if (c.carry != Carry::kNone) {  // it does not walk, so what is on the ground between them does not matter
				c.blocked = c.Away();
				e.blockedSince = -1.0f;
				e.told = false;
				if (!c.blocked) ++able;
				continue;
			}
			if (_clock >= e.wayAt && !c.swinging && _clock >= e.hopUntil) {
				e.wayAt = _clock + Rand(0.20f, 0.30f);
				const bool clear = (c.dist > 640.0f || WayClear(c.actor, a_player, 70.0f)) && fsm.GetStateCopy(it->first).wayBlocked <= 0.0f;
				if (clear) {
					if (e.told) logger::info("Director: {:08X} has a way again after {:.1f} s, dist {:.0f}", it->first, _clock - e.blockedSince, c.dist);
					e.blockedSince = -1.0f;
					e.told = false;
				} else if (e.blockedSince < 0.0f) {
					e.blockedSince = e.stuckSince = _clock;
					e.stuckX = pos.x;
					e.stuckY = pos.y;
				}
			}
			c.blocked = e.blockedSince >= 0.0f;
			if (!c.blocked) {
				++able;
				continue;
			}
			if (std::hypot(pos.x - e.stuckX, pos.y - e.stuckY) > 80.0f || c.state != CombatState::kLocomotion) {
				e.stuckSince = _clock;
				e.stuckX = pos.x;
				e.stuckY = pos.y;
			}
			if (!e.told && _clock - e.blockedSince > 1.0f) {
				e.told = true;
				logger::info("Director: {:08X} has no straight way to the player, dist {:.0f}, {:.0f} units above him", it->first, c.dist, pos.z - ppos.z);
			}
			// Nobody stands on a ledge for ever: if walking round has not worked, it steps down
			if (_clock < e.hopUntil) {
				const float vx = std::sin(e.hopYaw) * e.hopSpeed, vy = std::cos(e.hopYaw) * e.hopSpeed;
				if (SovereignPoseDriver::Get().IsActorControlled(it->first)) SovereignPoseDriver::Get().Steer(c.actor, vx, vy, e.hopYaw, 0.12f);
				else SovereignPoseDriver::Get().PublishAdditiveVelocity(c.actor, vx * 0.6f, vy * 0.6f, 0.06f);
			} else if (c.humanoid && _clock - e.stuckSince > 2.0f && _clock >= e.nextHop && c.state == CombatState::kLocomotion && !finisherActive && !c.actor->IsInMidair()) {
				e.nextHop = _clock + 1.0f;
				float edge = 0.0f;
				if (FindWayDown(c.actor, a_player, e.hopYaw, edge) && fsm.StartNPCHop(c.actor)) {
					e.hopSpeed = std::clamp((edge + 50.0f) / 0.50f, 180.0f, 460.0f);
					e.hopUntil = _clock + 0.55f;
					e.nextHop = _clock + 3.0f;
					logger::info("Director: {:08X} steps off the ledge, edge {:.0f} units ahead, {:.0f} above the player", it->first, edge, pos.z - ppos.z);
				}
			}
		}
		// A player who shoots and keeps his distance is hunted: see Pursuit.h
		{
			float nearest = 1.0e9f;
			for (const auto& c : enemies) {
				if (!c.ranged && !c.blocked) nearest = std::min(nearest, c.dist);
			}
			const bool was = _pursuit.On();
			_pursuit.Step(a_dt, shooter, nearest, cfg.pursuitStrength);
			if (_pursuit.On() != was) {
				if (!was) logger::info("Director: the player keeps {} enemies away with a ranged weapon, nearest {:.0f}: they come after him", meleeCount, nearest);
				else logger::info("Director: hunt over after {:.1f} s, nearest {:.0f}", _clock - _pursuitSince, nearest);
				_pursuitSince = _clock;
			}
		}
		const bool hunt = _pursuit.On();

		bool       wave = false;
		RE::FormID waveSkip = 0;
		float      waveRadius = 0.0f;
		{
			std::scoped_lock l(g_gate.lock);
			std::erase_if(g_gate.ranged, [&](const auto& kv) { return !activeRangedIds.contains(kv.first) && now - kv.second.lastSeen > std::chrono::seconds(3); });
			if (g_gate.repel) {
				wave = true;
				waveSkip = g_gate.repelSkip;
				waveRadius = g_gate.repelRadius;
				_calmUntil = std::max(_calmUntil, _clock + g_gate.repelCalm);
				g_gate.repel = false;
			}
		}
		// A perfect parry or the start of a killmove drives everybody else back a step: they reel, their swings are broken off, and
		// nobody starts a new one until the calm is over. The closer, the harder. Bosses and heavy bodies give less ground or none.
		if (wave && waveRadius > 0.0f) {
			int hit = 0;
			for (auto& c : enemies) {
				const auto id = c.actor->GetFormID();
				if (id == waveSkip || c.dist > waveRadius || c.Away() || SovereignPairedFinisher::Get().IsDoomed(id)) continue;
				const auto  d = c.actor->GetPosition() - ppos;
				const float flat = std::max(1.0f, std::hypot(d.x, d.y));
				const HitPush push{ d.x / flat, d.y / flat, (c.dist < 190.0f ? 3 : 2) - (Poise::Boss(c.actor) ? 1 : 0), 0.0f };
				fsm.EnterReaction(c.actor, push);
				c.state = fsm.GetState(id);
				c.swinging = false;
				++hit;
			}
			anySwing = std::ranges::any_of(enemies, [](const Candidate& c) { return c.swinging; });
			logger::info("Director: wave drove back {} of {} enemies", hit, enemies.size());
		}
		float pullback = 0.0f;
		if (colossalCount > 0 && cfg.creatureCameraFramingEnabled) pullback = cfg.creatureMaxZoomBonus;
		else if (meleeCount >= 3) pullback = std::min(0.28f, cfg.camCrowdMaxZoomOffset * 0.45f);
		else if (meleeCount >= 2) pullback = std::min(0.14f, cfg.camCrowdMaxZoomOffset * 0.22f);
		SovereignCamera::Get().SetDynamicZoomPullback(pullback);

		// Volleys: every archer with a clear shot draws at once (the creak of the bows is the first warning), the
		// melee enemies duck, a cue, then all of them loose together. Without a clear shot there is no volley, no cue and no ducking.
		const auto setPhase = [&](int a_phase) {
			std::scoped_lock l(g_gate.lock);
			g_gate.volleyPhase = a_phase;
		};
		// Everybody with a blade goes down while the arrows fly. It is a state of ours like a guard, not the game's sneaking: that was
		// refused by whoever was just turning, sprinting or stepping. Whoever is busy ducks as soon as he can.
		int        ducked = 0;
		const auto duck = [&] {
			if (!cfg.volleyDuckEnabled) return;
			for (const auto& c : enemies) {
				if (!c.ranged && c.humanoid && !c.swinging && c.dist <= 1000.0f && fsm.KeepNPCDucked(c.actor)) ++ducked;
			}
		};
		const bool wasDue = _volleyDue;
		_volleyDue = false;
		if (cfg.rangedVolleyEnabled && rangedCount > 0) {
			// The pressure on the player stays about the same. Two blades on him: the full time between volleys. As they fall or fall back, the
			// archers shoot more often, a wait that has already begun included. A lone archer is quicker still, a whole line of them takes longer.
			_pressure += (std::min(1.0f, blades / 1.8f) - _pressure) * std::min(1.0f, a_dt / 1.2f);
			const float full = std::clamp(cfg.rangedVolleyIntervalSec, 3.0f, 18.0f);
			const float interval = std::max(2.5f, full * std::lerp(std::clamp(cfg.rangedSoloIntervalMult, 0.35f, 1.0f), 1.0f, _pressure) * (rangedCount == 1 ? 0.9f : rangedCount >= 4 ? 1.15f : 1.0f));
			if (_volleyPhase == 0 && _volleyNext > _clock) _volleyNext -= a_dt * (full / interval - 1.0f);
			{
				std::scoped_lock l(g_gate.lock);
				g_gate.volleyInterval = interval;
				for (const auto& c : enemies) {
					if (!c.ranged) continue;
					auto [it, fresh] = g_gate.ranged.try_emplace(c.actor->GetFormID());
					it->second.isCrossbow = c.isCrossbow;
					it->second.isMage = c.isMage;
					it->second.lastSeen = now;
					if (fresh) it->second.lastCast = now;
				}
			}
			if (_volleyNext <= 0.0f) _volleyNext = _clock + 1.5f;
			const float since = _clock - _volleyAt;
			const auto  aimState = [](RE::Actor* a) { return a->AsActorState()->GetAttackState(); };
			const auto  drawing = [&](RE::Actor* a) { return aimState(a) >= RE::ATTACK_STATE_ENUM::kBowDraw && aimState(a) <= RE::ATTACK_STATE_ENUM::kBowDrawn; };

			// Who has a clear line to the player, looked up a few times a second for every archer and mage, in every phase
			std::erase_if(_archers, [&](const auto& kv) { return !activeRangedIds.contains(kv.first); });
			for (const auto& c : enemies) {
				if (!c.ranged) continue;
				auto& r = _archers[c.actor->GetFormID()];
				if (drawing(c.actor)) r.drawn += a_dt;
				else r.drawn = 0.0f;
				if (_clock < r.lookAt) continue;
				r.lookAt = _clock + (_volleyPhase == 0 ? Rand(0.18f, 0.28f) : 0.09f);
				bool             unused = false;
				RE::COL_LAYER    layer = RE::COL_LAYER::kUnidentified;
				const bool       sees = c.actor->HasLineOfSight(a_player, unused);
				const bool       clear = sees && ClearShot(c.actor, a_player, layer);
				if (sees && !clear && _clock >= _nextSightLog) {
					_nextSightLog = _clock + 4.0f;
					logger::info("Director: archer {:08X} sees the player, but his shot is blocked (layer {}, {:.0f} units)", c.actor->GetFormID(), static_cast<int>(layer), c.dist);
				}
				if (clear) r.clearAt = _clock;
			}
			const auto sighted = [&](RE::FormID a_id, float a_memory = 0.25f) {  // a pillar between two glances does not count
				const auto it = _archers.find(a_id);
				return it != _archers.end() && it->second.clearAt >= 0.0f && _clock - it->second.clearAt <= a_memory;
			};
			std::vector<const Candidate*> shooters;
			for (const auto& c : enemies) {
				if (c.ranged && !(c.isMage && HasConcentrationSpellEquipped(c.actor)) && sighted(c.actor->GetFormID())) shooters.push_back(&c);
			}
			const auto bow = [&](RE::FormID a_id) -> RE::Actor* {  // still an archer of this volley?
				const auto it = std::ranges::find_if(enemies, [&](const Candidate& c) { return c.actor->GetFormID() == a_id; });
				return it != enemies.end() && it->ranged && !it->isMage ? it->actor : nullptr;
			};
			const auto aimed = [&] { return std::ranges::any_of(_volleyIds, [&](RE::FormID id) { return bow(id) && sighted(id, 0.35f); }); };
			const auto casting = [&] {
				return std::ranges::count_if(shooters, [](const Candidate* c) { return c->isMage && CastsNow(c->actor); });
			};
			const auto phase = [&](int a_phase) {
				_volleyPhase = a_phase;
				_volleyAt = _nextDraw = _clock;
			};
			const auto callOff = [&](const char* a_why, float a_wait) {  // drawn bows stay drawn, nothing may be loosed
				logger::info("Director: volley called off, {}", a_why);
				SovereignHitEngine::StopVolleyCue();
				setPhase(0);
				_volleyPhase = 0;
				_volleyNext = _clock + a_wait;
			};
			const bool busy = finisherActive || SovereignPairedFinisher::Get().IsPending();
			if (busy && (_volleyPhase == 2 || _volleyPhase == 3)) {  // they keep their bows drawn; the cue comes afterwards
				SovereignHitEngine::StopVolleyCue();
				phase(1);
				setPhase(1);
			}
			switch (_volleyPhase) {
			case 0: {
				// Due: nobody starts a new swing any more, the running ones finish. In a big fight there is always one in the air, and waiting
				// for a gap used to put volleys off for seconds.
				_volleyDue = _clock >= _volleyNext && !shooters.empty() && !busy && _clock >= _calmUntil;
				if (_volleyDue && !wasDue) _volleyDueAt = _clock;
				if (_volleyDue && (!anySwing || _clock - _volleyDueAt > 2.0f)) {
					_volleyIds.clear();
					phase(1);
					setPhase(1);
				}
				break;
			}
			case 1: {  // every archer with a clear shot draws; the blades hold back but stay on their feet
				std::erase_if(_volleyIds, [&](RE::FormID id) { return !bow(id) || !sighted(id, 0.60f); });
				if (_clock >= _nextDraw) {
					_nextDraw = _clock + 0.35f;
					g_bypassRangedGate = true;
					for (const auto* c : shooters) {
						if (c->isMage) continue;  // casts by itself, the gate is open for it now
						_volleyIds.insert(c->actor->GetFormID());
						if (aimState(c->actor) == RE::ATTACK_STATE_ENUM::kNone) RunAction(c->actor, kActRightAttack);
					}
					g_bypassRangedGate = false;
				}
				if (shooters.empty() && _volleyIds.empty() && since > 0.3f) {
					callOff("nobody has a clear shot any more", 1.0f);
					break;
				}
				// The game rarely reports a bow as fully drawn before the arrow leaves, so the time on the string counts as well
				int ready = 0, started = 0;
				for (const auto id : _volleyIds) {
					auto* a = bow(id);
					if (!a || !drawing(a)) continue;
					++started;
					ready += aimState(a) == RE::ATTACK_STATE_ENUM::kBowDrawn || _archers[id].drawn >= 0.95f;
				}
				const int  most = static_cast<int>(_volleyIds.size());
				const auto spells = casting();
				if (busy || since < 0.7f || ((most > 0 ? ready < most : spells == 0) && since < 2.2f)) break;
				setPhase(0);  // too late to join in
				if (started == 0 && spells == 0) {
					callOff("no bow was drawn", 2.0f);
					break;
				}
				logger::info("Director: volley, {} of {} bows ready ({} drawing) after {:.2f} s, {} mages casting", ready, most, started, since, spells);
				phase(2);
				break;
			}
			case 2:  // heads down, a moment before the cue: whoever watches the enemies knows first
				if (!_volleyIds.empty()) duck();
				if (since < 0.28f) break;
				if (!_volleyIds.empty() && !aimed()) {
					callOff("the player is behind cover", 1.0f);
					break;
				}
				if (cfg.rangedWarningCueEnabled) SovereignHitEngine::PlayVolleyCue(a_player);
				logger::info("Director: volley cue, {} archers, {} of {} blades ducked", _volleyIds.size(), ducked, meleeCount);
				phase(3);
				break;
			case 3:  // loose, all together
				if (!_volleyIds.empty()) duck();
				if (!_volleyIds.empty() && !aimed()) {
					callOff("the player got behind cover after the cue", 1.5f);
					break;
				}
				if (since >= std::clamp(cfg.rangedWarningLeadSec, 0.30f, 1.25f)) {
					std::vector<std::pair<RE::Actor*, std::string>> loose;
					{
						std::scoped_lock l(g_gate.lock);
						for (auto it = _volleyIds.begin(); it != _volleyIds.end();) {
							auto* a = bow(*it);
							if (!a || !drawing(a) || !sighted(*it, 0.35f)) {  // he would only hit the wall: keeps his arrow for the next one
								it = _volleyIds.erase(it);
								continue;
							}
							auto& rg = g_gate.ranged[*it];
							loose.emplace_back(a, rg.holdingShot ? rg.heldEventName : std::string());
							rg.holdingShot = false;
							++it;
						}
					}
					g_bypassRangedGate = true;
					for (auto& [a, ev] : loose) {
						if (ev.empty() || !a->NotifyAnimationGraph(ev.c_str())) RunAction(a, kActRightRelease);
					}
					g_bypassRangedGate = false;
					SovereignHitEngine::StopVolleyCue();
					_volleyShots = static_cast<int>(loose.size());
					phase(4);
				}
				break;
			default:  // whoever is still holding is told again; then everybody stands up
				if (_volleyShots > 0) duck();
				if (_clock - _nextDraw >= 0.12f) {
					_nextDraw = _clock;
					g_bypassRangedGate = true;
					for (const auto id : _volleyIds) {
						if (auto* a = bow(id); a && drawing(a)) RunAction(a, kActRightRelease);
					}
					g_bypassRangedGate = false;
				}
				if (since >= 0.45f) {
					const auto left = std::ranges::count_if(_volleyIds, [&](RE::FormID id) { auto* a = bow(id); return a && drawing(a); });
					logger::info("Director: volley loosed by {} archers, {} still holding; blades {:.1f}, next in about {:.1f} s", _volleyShots, left, blades, interval);
					setPhase(0);
					_volleyPhase = 0;
					_volleyNext = _clock + full * Rand(0.85f, 1.15f);  // runs faster while the blades are few, see above
				}
				break;
			}
		} else if (_volleyPhase != 0) {
			setPhase(0);
			_volleyPhase = 0;
			_volleyNext = 0.0f;
		}

		// Enemies that left the fight (dead, bleeding out, ragdolled, out of range) lose their turn and get their own style back
		std::erase_if(_enemies, [&](auto& kv) {
			if (seen.contains(kv.first)) return false;
			LeaveFight(kv.first, kv.second);
			return true;
		});

		const auto playerSt = fsm.GetStateCopy(a_player->GetFormID());
		const bool playerSwing = playerSt.state == CombatState::kLightAttack || playerSt.state == CombatState::kHeavyAttack ||
		                         playerSt.state == CombatState::kGuardCounter || playerSt.state == CombatState::kDodgeAttack;
		const bool duel = meleeCount == 1 || able == 1;
		const float sinceSwing = _clock - _lastSwingAt;
		const bool  hold = finisherActive || SovereignPairedFinisher::Get().IsPending() || _clock < _calmUntil || _volleyPhase != 0;  // nobody swings into a volley
		const float pause = std::clamp(cfg.proactiveAttackGapSec, 0.30f, 2.50f);
		const auto  begin = [&](Candidate& c, Enemy& e, SwingKind a_kind) {
			int chain = 0;
			if (a_kind != SwingKind::kHeavy && cfg.enemyCombosEnabled) {
				const int most = std::clamp(cfg.enemyMaxComboHits - 1, 0, shooter ? 1 : 3);  // whoever has a bow cannot parry a string
				// Long strings belong to duels. In a group one blow or two, then it is somebody else's turn.
				const float r = Rand(0.0f, 1.0f);
				if (duel) chain = r < 0.2f ? 0 : std::uniform_int_distribution<int>(std::min(1, most), most)(Rng());
				else chain = std::min(most, able >= 3 ? (r < 0.50f ? 0 : r < 0.92f ? 1 : 2) : (r < 0.35f ? 0 : r < 0.80f ? 1 : 2));
			}
			if (!fsm.StartNPCAttack(c.actor, a_player, a_kind, chain)) return false;
			e.turn = e.attacked = true;
			if (shooter && a_kind == SwingKind::kGapClose) e.nextRun = _clock + Pursuit::kNextRun;
			c.swinging = anySwing = true;
			_lastSwingAt = _clock;
			return true;
		};

		int engaged = 0, rank = 0;
		for (auto& c : enemies) {
			if (c.ranged) continue;
			const auto id = c.actor->GetFormID();
			auto [it, fresh] = _enemies.try_emplace(id);
			auto& e = it->second;
			if (fresh) {
				e.waitingSince = _clock;
				e.cooldownUntil = _clock + Rand(0.1f, 0.7f);
			}
			if (finisherActive) {
				e.turn = e.attacked = false;
				continue;
			}
			const auto  st = fsm.GetStateCopy(id);
			const float need = c.humanoid ? 0.0f : Approach::Need(e.run);
			const bool helpless = c.reeling || c.state == CombatState::kStagger || c.state == CombatState::kGuardBroken || c.state == CombatState::kPairedFinisher;
			if (c.swinging) {
				_lastSwingAt = _clock;
				e.refused = 0;
				if (!c.humanoid && e.turn && !e.attacked) {  // its own idea, or the general action we asked for
					e.attacked = true;
					e.swungAt = _clock;
				}
			}
			if (e.turn && (helpless || (e.attacked && !c.swinging && (c.humanoid || _clock - e.swungAt > 0.3f)))) {
				// Done (or beaten back): rest a moment, somebody else steps up
				// A lunge that got stuck was no attack: no breather after it
				if (!helpless && st.wayBlocked <= 2.0f) _gap = std::max(_gap, _pursuit.Pause(pause * (duel ? Rand(1.0f, 1.6f) : able >= 3 ? Rand(1.7f, 2.6f) : Rand(1.4f, 2.1f)), shooter, need, able));
				_overlap = !duel && cfg.maxActiveStrikers >= 2 && Rand(0.0f, 1.0f) < 0.4f;  // now and then two come at once, if allowed at all
				e.turn = e.attacked = false;
				e.waitingSince = _clock;
				e.cooldownUntil = _clock + (duel ? 0.0f : helpless ? (c.humanoid ? 1.0f : 0.25f) : Rand(1.6f, 3.0f) * _pursuit.Rest(need));  // a creature's stagger was rest enough
			}

			if (hunt) e.cooldownUntil = std::min(e.cooldownUntil, _clock + 1.2f);  // a rest that began before the hunt

			if (e.turn && (c.fleeing || (c.blocked && _clock - e.blockedSince > 0.6f)) && !c.swinging) {  // somebody else's turn while it looks for a way
				e.turn = e.attacked = false;
				e.cooldownUntil = _clock + 0.3f;
			}

			if (c.humanoid && !c.swinging && !hold && _clock >= e.hopUntil) {
				const bool guarding = c.state == CombatState::kBlockGuard || c.state == CombatState::kBlockHit;
				if (guarding && st.blockedInRow >= 2 + static_cast<int>(id & 1) && st.stateElapsed > 0.14f && !anySwing && c.dist <= fsm.NPCCommitRange(c.actor)) {
					begin(c, e, SwingKind::kQuick);  // pushed against its guard for a while: answer
				} else if (c.state == CombatState::kLocomotion && st.staggerCount >= 3 && c.dist <= 230.0f) {
					// Taking a beating: get out, or strike back through it
					if (!anySwing && Rand(0.0f, 1.0f) < 0.45f) begin(c, e, SwingKind::kQuick);
					else fsm.StartNPCEvade(c.actor);
				} else if (cfg.activeNpcGuardEnabled && c.state == CombatState::kLocomotion && playerSwing && e.lastSwing != playerSt.swingId &&
						   c.dist <= 240.0f && facing(c.actor) < 1.25f) {
					e.lastSwing = playerSt.swingId;  // one guard decision per player swing, made while the blade is still coming
					const float skill = Poise::Boss(c.actor) ? 0.75f : 0.55f;
					if (st.postureBreakCooldown <= 0.0f && Rand(0.0f, 1.0f) < (playerSt.lockedTargetID == id ? skill : skill * 0.5f)) {
						fsm.StartNPCGuard(c.actor, Rand(0.8f, 1.3f));
					}
				}
			}
			// A creature that has been beaten about strikes back, and that blow it does not let anybody stop
			if (!c.humanoid && !e.answers && st.staggerCount >= 3 && !c.swinging && !c.reeling && c.dist <= StrikeOf(e) + 60.0f) {
				e.answers = true;
				e.turn = true;
				e.cooldownUntil = e.tryAt = _clock;
				_gap = 0.0f;
				logger::info("Creature {:08X} has taken {} hits and strikes back", id, st.staggerCount);
			}
			engaged += e.turn ? 1 : 0;
		}

		float camYaw = a_player->data.angle.z;
		(void)PlayerFacing::CameraYaw(camYaw);
		const auto visible = [&](RE::Actor* a) {
			const auto d = a->GetPosition() - ppos;
			return std::abs(std::remainder(std::atan2(d.x, d.y) - camYaw, 6.28318531f)) < 1.05f;
		};

		// 1) Who presses in: the nearest rested enemies, so there is always somebody within reach
		const int maxEngaged = std::max(std::clamp(cfg.maxActiveStrikers, 1, 3), std::min(able, 2));
		while (!hold && !_volleyDue && engaged < maxEngaged) {
			Enemy* pick = nullptr;
			float  best = -1e9f;
			for (const auto& c : enemies) {
				if (c.ranged || c.blocked || c.fleeing || c.dist > 950.0f || (c.reeling && !c.humanoid)) continue;
				auto& e = _enemies[c.actor->GetFormID()];
				if (e.turn || _clock < e.cooldownUntil) continue;
				const float score = std::min(_clock - e.waitingSince, 8.0f) * 40.0f - c.dist + (visible(c.actor) ? 90.0f : 0.0f);
				if (score > best) {
					best = score;
					pick = &e;
				}
			}
			if (!pick) break;
			pick->turn = true;
			pick->attacked = false;
			++engaged;
		}

		// Whoever has no business this close hops back into the circle: archers next to the player and enemies waiting their turn.
		// One at a time, and only backwards, so it reads as giving ground.
		if (!hold && _clock >= _nextStepBack) {
			for (const auto& c : enemies) {
				if (!c.humanoid || c.swinging || c.blocked || c.state != CombatState::kLocomotion || facing(c.actor) > 0.9f) continue;
				auto& e = _enemies[c.actor->GetFormID()];
				if (e.turn || _clock < e.stepBackAt || c.dist > (c.ranged ? 260.0f : duel || hunt ? 0.0f : 185.0f)) continue;
				fsm.StartNPCEvade(c.actor);
				e.stepBackAt = _clock + Rand(2.5f, 4.0f);
				_nextStepBack = _clock + Rand(0.35f, 0.7f);
				break;
			}
		}

		// 2) Who attacks next. After 2.2 s without any swing the rules loosen: cooldowns no longer count.
		if (!hold && !_volleyDue && _gap <= 0.0f) {
			const bool overdue = sinceSwing > (shooter ? 3.4f : 2.2f);
			// Remaining time of blows already on their way
			float busyUntil = -1.0f;
			bool  blocked = false;
			for (const auto& c : enemies) {
				if (!c.swinging) continue;
				const auto      id = c.actor->GetFormID();
				float           t = 0.0f, dur = 0.0f;
				bool            fin = false;
				const ClipData* clip = nullptr;
				if (!_overlap || !c.humanoid || able < 3 || fsm.GetStateCopy(id).enemyChainRemaining > 0 || !SovereignPoseDriver::Get().GetPlaybackStatus(id, t, dur, fin, clip) || !clip) {
					blocked = true;
					break;
				}
				busyUntil = std::max(busyUntil, SovereignPoseDriver::Get().RealTimeTo(id, clip->impactTime));
			}
			Candidate* pick = nullptr;
			Choice     shot;  // of a creature
			SwingKind  kind = SwingKind::kLight;
			float      best = -1e9f;
			for (auto& c : enemies) {
				if (blocked) break;
				if (c.ranged || c.swinging || c.Away() || c.casting) continue;
				auto& e = _enemies[c.actor->GetFormID()];
				if (!overdue && _clock < e.cooldownUntil && !e.turn) continue;
				if (!c.humanoid && (_clock < e.tryAt || c.reeling || e.model.empty())) continue;
				if (c.humanoid && c.state != CombatState::kLocomotion && c.state != CombatState::kBlockGuard) continue;
				const float dz = std::abs(c.actor->GetPosition().z - ppos.z);
				if (dz > (c.carry == Carry::kAir ? 190.0f : 90.0f)) continue;
				Choice    mine;
				SwingKind want = SwingKind::kLight;
				if (c.humanoid) {
					if (facing(c.actor) > (overdue ? 3.2f : 1.25f)) continue;
					// Against somebody who shoots and runs, only what will get there. He turns his back again after every shot.
					const auto  lands = [&](float a_hit, float a_lunge) { return !shooter || Approach::PersonLands(c.dist, Approach::Expect(e.away, e.flee, a_hit), a_hit, a_lunge); };
					const float reach = fsm.NPCCommitRange(c.actor);
					const bool  close = c.dist <= (c.blocked ? reach - 125.0f : reach) && lands(0.74f, 210.0f);  // blocked: only what lands without a lunge
					const bool  run = !close && !c.blocked && c.dist <= (overdue ? 540.0f : 470.0f) && dz < 60.0f && (sinceSwing > 0.5f || e.turn) &&
					                 (!shooter || _clock >= e.nextRun) && lands(0.86f, 430.0f);
					if (!close && !run) continue;
					want = run ? SwingKind::kGapClose : Rand(0.0f, 1.0f) < 0.22f ? SwingKind::kHeavy : SwingKind::kLight;
				} else {
					// Mammoths, giants, bears have attacks to the side and behind them, so the way it faces only decides which one
					const auto  d = ppos - c.actor->GetPosition();
					const float bearing = std::remainder(std::atan2(d.x, d.y) - c.actor->data.angle.z, 6.28318531f) * 57.29578f;
					const float strike = StrikeOf(e);
					const bool  within = c.dist <= strike;
					if (!within && !e.answers && c.dist > strike + 60.0f && sinceSwing < (hunt ? 0.6f : 1.2f)) continue;
					mine = PickCreatureAttack(c.actor, Aim{ bearing, e.model, c.dist, e.away, shooter ? e.flee : 0.0f, strike, c.blocked }, e.last, e.before);
					if (mine.data || !within) e.noneSince = -1.0f;
					else if (e.noneSince < 0.0f) e.noneSince = _clock;
					if (!mine.data && !(within && _clock - e.noneSince > 1.2f)) continue;  // then whatever the game has for it
				}
				// Two blows may overlap in the wind-up but must land at least this far apart
				if (busyUntil >= 0.0f && (!c.humanoid ? mine.swing.hit : want == SwingKind::kLight ? 0.74f : want == SwingKind::kHeavy ? 1.02f : 0.86f) - busyUntil < std::clamp(cfg.minImpactSpacingSec, 0.35f, 1.2f)) continue;
				bool los = false;
				bool lane = true;  // a friend in between: somebody else first, if there is anybody
				if (c.dist > 150.0f) {
					const auto  me = c.actor->GetPosition();
					const float gx = ppos.x - me.x, gy = ppos.y - me.y, flat = std::max(1.0f, std::hypot(gx, gy));
					for (const auto& o : enemies) {
						const auto at = o.actor->GetPosition();
						if (o.actor != c.actor && std::abs(at.z - me.z) < 110.0f && InLane(gx / flat, gy / flat, at.x - me.x, at.y - me.y, flat - 35.0f, 46.0f)) lane = false;
					}
				}
				const float score = std::min(_clock - e.waitingSince, 8.0f) * 40.0f - c.dist * 0.8f + (visible(c.actor) ? 160.0f : 0.0f) + (e.turn ? 60.0f : 0.0f) - (lane ? 0.0f : 260.0f) + (e.answers ? 500.0f : 0.0f);
				if (score > best && c.actor->HasLineOfSight(a_player, los)) {
					best = score;
					pick = &c;
					kind = want;
					shot = mine;
				}
			}
			if (pick) {
				auto& e = _enemies[pick->actor->GetFormID()];
				if (pick->humanoid) {
					begin(*pick, e, kind);
				} else {
					const auto done = StartCreatureAttack(pick->actor, shot.data, !shot.data && Rand(0.0f, 1.0f) < 0.22f);
					if (!done.empty()) {
						BeginBlow(pick->actor, e, TextOf(done.c_str()));
						e.answer = std::exchange(e.answers, false);
						if (e.answer) fsm.ForgetStaggers(pick->actor->GetFormID());
						pick->swinging = true;
						e.noneSince = -1.0f;
					}
					// Busy with something else, or no room: a moment later with another attack, and after four tries it is somebody else's turn
					e.refused = done.empty() ? e.refused + 1 : 0;
					// With its weapon out it is mostly still on its way out of the last blow and only needs a moment. Without, it is not ready at all.
					const bool  armed = pick->actor->AsActorState()->GetWeaponState() == RE::WEAPON_STATE::kDrawn;
					e.tryAt = _clock + (done.empty() && armed ? 0.35f : 0.5f);
					if (e.refused >= (armed ? 4 : 1)) {
						MakeReady(pick->actor);
						e.tryAt = _clock + (e.refused >= 6 ? 3.0f : 1.3f);  // time to get ready
					}
					if (e.refused <= 1) logger::info("Creature {:08X} {}: {}, dist {:.0f}, he leaves at {:.0f}, reach {:.0f}, blow in {:.2f} s, carries {:.0f}{}", pick->actor->GetFormID(), done.empty() ? "would not attack" : "attacks", shot.data ? TextOf(shot.data->event.c_str()) : TextOf(done.c_str()), pick->dist, e.away, StrikeOf(e), e.swing.hit, e.swing.travel, e.answer ? ", strikes back" : "");
					e.before = e.last;
					e.last = shot.data ? shot.data->event : done;
					// Whoever cannot strike does not keep the others waiting, and no breather follows a blow that never came
					e.turn = e.refused < 4;
					e.attacked = !done.empty();
					if (!e.turn) e.cooldownUntil = _clock + 1.0f;
					e.swungAt = _clock;
					if (!done.empty()) _lastSwingAt = _clock;
				}
				_overlap = false;
			} else if (meleeCount > 0 && sinceSwing > 3.0f && _clock - _lastLullLog > 3.0f) {
				_lastLullLog = _clock;
				std::string who;
				for (const auto& c : enemies) who += std::format(" [{:08X} {}{} d={:.0f} state={} face={:.1f}]", c.actor->GetFormID(), c.ranged ? "ranged" : c.humanoid ? "melee" : "creature", c.fleeing ? " RUNS AWAY" : c.carry == Carry::kAir ? " in the air" : c.Away() ? " carried" : c.blocked ? " NO WAY" : "", c.dist, static_cast<int>(c.state), facing(c.actor));
				logger::info("Director: {:.1f} s without an attack, blocked={}{}", sinceSwing, blocked, who);
			}
		}

		// Who may spit
		{
			std::vector<Spitting::One> all;
			for (const auto& c : enemies) {
				const auto id = c.actor->GetFormID();
				if (c.ranged || !_enemies[id].spits) continue;
				bool unused = false;
				const auto& e = _enemies[id];
				all.push_back({ id, c.dist, StrikeOf(e), e.turn, !hold && !finisherActive && !c.Away() && !c.swinging && c.actor->HasLineOfSight(a_player, unused), c.casting });
			}
			const auto before = _spitting.Who(), now2 = _spitting.Step(_clock, all);
			if (now2 && now2 != before) logger::info("Director: {:08X} may spit, {} that can", now2, all.size());
		}

		std::unordered_set<RE::FormID> moved;  // creatures whose feet move them. Asked before the lock is taken: the game's own threads want it too
		for (const auto& c : enemies) {
			bool driven = false;
			if (!c.humanoid && !c.ranged && c.carry == Carry::kNone && c.actor->GetGraphVariableBool("bAnimationDriven", driven) && driven) moved.insert(c.actor->GetFormID());
		}

		// Tell the engine's own movement where everybody belongs
		std::scoped_lock l(g_gate.lock);
		g_gate.mute.clear();
		g_gate.turns.clear();
		g_gate.waiterRingU.clear();
		g_gate.creatures.clear();
		for (const auto& c : enemies) {
			if (c.ranged) {
				g_gate.waiterRingU[c.actor->GetFormID()] = 420.0f;
				continue;
			}
			const auto  id = c.actor->GetFormID();
			auto&       e = _enemies[id];
			const float strike = StrikeOf(e), need = c.humanoid ? 0.0f : Approach::Need(e.run);
			if (e.turn) g_gate.turns.insert(id);
			const bool mute = e.spits && _spitting.Who() != id && !c.casting;
			if (mute) g_gate.mute.insert(id);
			if (mute != e.mute) {
				e.mute = mute;
				// So that it thinks again about what to fight with
				if (auto* cc = c.actor->GetActorRuntimeData().combatController; cc && cc->inventory) cc->inventory->dirty = true;
			}
			if (!c.humanoid) {
				g_gate.creatures[id] = { e.model, c.dist, e.away, shooter ? e.flee : 0.0f, strike, c.swinging };
				// Committed: the whole way of a power attack, the last third of a second of every other one
				int armour = 0;
				if (e.hitAt >= 0.0f && _clock < e.hitAt + 0.05f && (e.power || e.answer || e.hitAt - _clock < 0.30f)) armour = Poise::Boss(c.actor) ? 2 : 1;
				if (armour == 1 && e.answer && Poise::Weight(c.actor) >= 0.9f) armour = 2;  // anything but vermin
				if (armour != e.armour) fsm.SetCreatureArmour(id, e.armour = armour);
			}
			if (c.blocked && !finisherActive) {  // its own style and the game's own distance: come round
				SetStyle(c.actor, Style::kSteady, mute);
				continue;
			}
			const bool chase = hunt && !finisherActive && (e.turn || need >= 0.35f);  // the quick ones take turns, the slow ones cannot afford to
			const bool wait = !e.turn && !chase && (!duel || finisherActive);
			SetStyle(c.actor, wait ? Style::kCalm : chase ? Style::kEager : Style::kSteady, mute);
			// Creatures walk in as close as the game lets them: what holds people at sword's length keeps a troll out of its own reach
			if (c.humanoid || wait) g_gate.waiterRingU[id] = e.turn ? 120.0f : duel || chase ? 170.0f : std::max(cfg.innerRingUnits, 200.0f) + 30.0f + static_cast<float>(rank++ % 3) * 45.0f;

			if (c.carry != Carry::kNone) continue;  // Creature Motion moves it

			// Only correction left: two bodies may not stand inside each other
			const auto  d = c.actor->GetPosition() - ppos;
			const float flat = std::hypot(d.x, d.y);
			if (!finisherActive && flat > 4.0f && flat < 52.0f && c.state == CombatState::kLocomotion) {
				SovereignPoseDriver::Get().PublishAdditiveVelocity(c.actor, d.x / flat * 120.0f, d.y / flat * 120.0f, 0.08f);
			} else if (!c.humanoid && !finisherActive && !c.actor->IsInMidair() && !c.reeling && c.state == CombatState::kLocomotion) {
				if (e.hitAt > _clock) {
					// It steps into its blow, as people do with their lunges, until a moment before the end: whoever dodges then gets away
					const float left = e.hitAt - _clock;
					const float step = facing(c.actor) < 0.8f ? Approach::StepIn(c.dist, e.away, strike, left, e.swing.travel * left / std::max(0.05f, e.swing.hit)) : 0.0f;
					if (step > 5.0f) SovereignPoseDriver::Get().PublishAdditiveVelocity(c.actor, -d.x / flat * step, -d.y / flat * step, 0.06f);
					continue;
				}
				const bool room = chase && !hold && !c.swinging && c.dist > strike + 40.0f && c.dist < 900.0f;
				const auto pace = e.rush.Step(a_dt, room, need);
				float      vx = 0.0f, vy = 0.0f;
				if (!room || need <= 0.0f || !SovereignPoseDriver::Velocity(c.actor, vx, vy)) continue;
				// Only whoever is already running at him, along the way it runs: nobody is pulled sideways or off a path round something
				const float speed = std::max(1.0f, std::hypot(vx, vy));
				if (speed < 0.6f * e.run || (vx * d.x + vy * d.y) / (speed * flat) > -0.8f) continue;
				const float by = Approach::ChaseSpeed(e.run, e.flee, cfg.pursuitStrength, pace) / e.run;
				if (by < 1.02f) continue;
				SetTempo(id, by);
				if (moved.contains(id)) continue;  // quicker feet are enough
				const float add = (by - 1.0f) * e.run / speed;
				SovereignPoseDriver::Get().PublishAdditiveVelocity(c.actor, vx * add, vy * add, 0.06f);
			}
		}
	}
}
