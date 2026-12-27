#include "sovereign/Movesets.h"
#include "sovereign/AimAssist.h"
#include "sovereign/Directions.h"
#include "sovereign/Payloads.h"
#include "sovereign/SovereignFSM.h"
#include "sovereign/SovereignInput.h"

#include "Config.h"
#include "sovereign/PackOwner.h"

#include <chrono>
#include <fstream>
#include <random>
#include <thread>
#include <tuple>

namespace TPC::Sovereign
{
	namespace
	{
		std::vector<std::string> Split(const std::string& a_text, char a_at)
		{
			std::vector<std::string> out(1);
			for (char c : a_text) {
				if (c == a_at) out.emplace_back();
				else out.back().push_back(c);
			}
			return out;
		}

		std::filesystem::path Path(const std::string& a_utf8) { return std::filesystem::path(std::u8string(a_utf8.begin(), a_utf8.end())); }

		// %XX, written by Esc() in PackImporter.cpp
		std::string Plain(const std::string& a_text)
		{
			std::string out;
			for (std::size_t i = 0; i < a_text.size(); ++i) {
				if (a_text[i] == '%' && i + 2 < a_text.size()) {
					out.push_back(static_cast<char>(std::strtoul(a_text.substr(i + 1, 2).c_str(), nullptr, 16)));
					i += 2;
				} else {
					out.push_back(a_text[i]);
				}
			}
			return out;
		}

		RE::TESForm* Form(const std::string& a_text)  // plugin/id
		{
			const auto at = a_text.find('/');
			auto*      data = RE::TESDataHandler::GetSingleton();
			if (at == std::string::npos || !data) return nullptr;
			return data->LookupForm(static_cast<RE::FormID>(std::strtoul(a_text.c_str() + at + 1, nullptr, 16)), Plain(a_text.substr(0, at)));
		}

		// An effect that is there while a key for walking is down: which way that is, else 0. Those of Keytrace.esp are known, also when it is not
		// installed; the others stand in the files of Key Utils. The game's data has to be loaded.
		int KeyEffect(const std::string& a_text, const RE::TESForm* a_form)
		{
			if (_strnicmp(a_text.c_str(), "Keytrace.esp/", 13) == 0) {
				static constexpr int kWay[] = { 1, 4, 3, 2 };
				if (const auto id = std::strtoul(a_text.c_str() + 13, nullptr, 16) & 0xFFF; id >= 0x801 && id <= 0x804) return kWay[id - 0x801];
			}
			static const std::unordered_map<const RE::TESForm*, int> s_known = [] {
				std::vector<Directions::KeySpell> spells;
				const auto                        read = [&](const std::filesystem::path& a_file) {
					std::ifstream is(a_file);
					if (is.is_open()) Directions::ReadKeySpells(is, spells);
				};
				const std::filesystem::path dir = L"Data/SKSE/Plugins/dtryKeyUtil/config";
				read(dir / L"settings.ini");
				std::error_code ec;
				for (std::filesystem::directory_iterator it(dir / L"custom", ec), end; !ec && it != end; it.increment(ec)) {
					if (_wcsicmp(it->path().extension().c_str(), L".ini") == 0) read(it->path());
				}
				std::unordered_map<const RE::TESForm*, int> out;
				auto*                                       data = RE::TESDataHandler::GetSingleton();
				for (const auto& s : spells) {
					auto*       form = data ? data->LookupForm(s.id & 0xFFFFFF, s.plugin) : nullptr;
					const auto* spell = form ? form->As<RE::SpellItem>() : nullptr;
					if (!spell) continue;
					for (const auto* e : spell->effects) {
						if (e && e->baseEffect) out.emplace(e->baseEffect, s.way);
					}
				}
				if (!out.empty()) logger::info("Movesets: {} effects of Key Utils stand for a direction", out.size());
				return out;
			}();
			const auto it = a_form ? s_known.find(a_form) : s_known.end();
			return it != s_known.end() ? it->second : 0;
		}

		// Weapon types as Open Animation Replacer and DAR number them
		int EquippedType(RE::Actor* a_actor, bool a_left)
		{
			auto* eq = a_actor->GetEquippedObject(a_left);
			if (!eq) return 0;
			if (auto* arm = eq->As<RE::TESObjectARMO>()) return arm->IsShield() ? 11 : -1;
			if (eq->As<RE::TESObjectLIGH>()) return 18;
			auto* w = eq->As<RE::TESObjectWEAP>();
			if (!w) return -1;
			switch (w->GetWeaponType()) {
			case RE::WEAPON_TYPE::kHandToHandMelee: return 0;
			case RE::WEAPON_TYPE::kOneHandSword:    return 1;
			case RE::WEAPON_TYPE::kOneHandDagger:   return 2;
			case RE::WEAPON_TYPE::kOneHandAxe:      return 3;
			case RE::WEAPON_TYPE::kOneHandMace:     return 4;
			case RE::WEAPON_TYPE::kTwoHandSword:    return 5;
			case RE::WEAPON_TYPE::kTwoHandAxe:      return w->HasKeywordString("WeapTypeWarhammer") ? 10 : 6;
			case RE::WEAPON_TYPE::kBow:             return 7;
			case RE::WEAPON_TYPE::kStaff:           return 8;
			case RE::WEAPON_TYPE::kCrossbow:        return 9;
			default: return -1;
			}
		}

		bool EquippedKeyword(RE::Actor* a_actor, bool a_left, const RE::BGSKeyword* a_keyword)
		{
			auto* eq = a_actor->GetEquippedObject(a_left);
			if (!eq) return false;
			if (auto* w = eq->As<RE::TESObjectWEAP>()) return w->HasKeyword(a_keyword);
			if (auto* arm = eq->As<RE::TESObjectARMO>()) return arm->HasKeyword(a_keyword);
			return false;
		}

		bool WornKeyword(RE::Actor* a_actor, const RE::BGSKeyword* a_keyword)
		{
			for (std::uint32_t i = 0; i < 32; ++i) {
				auto* arm = a_actor->GetWornArmor(static_cast<RE::BGSBipedObjectForm::BipedObjectSlot>(1u << i), true);
				if (arm && arm->HasKeyword(a_keyword)) return true;
			}
			return false;
		}

		// Two mods can fill the same folder with other conditions, and conditions can be edited in the game. A rule only counts for the files it was read from.
		// a_stamp: name+name:hash, written by RuleText() in PackImporter.cpp
		bool SameConditions(const std::filesystem::path& a_folder, const std::string& a_stamp)
		{
			const auto at = a_stamp.rfind(':');
			if (at == std::string::npos) return false;
			std::uint32_t   h = 2166136261u;
			bool            user = false;
			std::error_code ec;
			for (const auto& n : Split(a_stamp.substr(0, at), '+')) {
				user |= n == "user.json";
				std::ifstream is(a_folder / Path(n), std::ios::binary);
				if (!is.is_open()) return false;
				for (std::istreambuf_iterator<char> i(is), end; i != end; ++i) h = (h ^ static_cast<std::uint8_t>(*i)) * 16777619u;
			}
			return h == static_cast<std::uint32_t>(std::strtoul(a_stamp.c_str() + at + 1, nullptr, 16)) && (user || !std::filesystem::exists(a_folder / "user.json", ec));
		}

		// What a condition asks of an actor, by the name PackImporter.cpp gives it
		enum Flag { kChild, kTeammate, kGuard, kUnique, kSummoned, kGhost, kInterior, kBurdened, kTrespassing, kRunning, kSprinting, kAir, kTarget, kStaggered, kDrawn, kBlocking, kAttacking, kSneaking, kSwimming, kMounted, kCombat, kCasting, kFlags };
		constexpr const char* kFlagNames[kFlags] = { "child", "teammate", "guard", "unique", "summoned", "ghost", "interior", "burdened", "trespassing", "running", "sprinting", "air", "target", "staggered", "drawn", "blocking", "attacking", "sneaking", "swimming", "mounted", "combat", "casting" };

		RE::Actor* TargetOf(RE::Actor* a_actor, const Movesets::Moment* a_moment)
		{
			if (a_moment && a_moment->target) return a_moment->target;
			if (a_actor->IsPlayerRef()) {
				const auto st = SovereignFSM::Get().GetStateCopy(a_actor->GetFormID());
				if (auto* t = st.lockedTargetID ? RE::TESForm::LookupByID<RE::Actor>(st.lockedTargetID) : nullptr) return t;
			}
			return a_actor->GetActorRuntimeData().currentCombatTarget.get().get();
		}

		// Whoever we move is not attacking or blocking as far as the game knows
		int AttackStateOf(RE::Actor* a_actor)
		{
			const auto st = SovereignFSM::Get().GetStateCopy(a_actor->GetFormID());
			switch (st.state) {
			case CombatState::kLightAttack:
			case CombatState::kHeavyAttack:
			case CombatState::kGuardCounter:
			case CombatState::kDodgeAttack: return st.hitWindowActive ? 3 : 2;
			case CombatState::kBash:        return 6;
			default:                        return static_cast<int>(a_actor->AsActorState()->GetAttackState());
			}
		}

		bool HasFlag(RE::Actor* a, int a_flag, int a_n, bool a_self, const Movesets::Moment* a_moment)
		{
			auto*      as = a->AsActorState();
			auto*      base = a->GetActorBase();
			const auto state = [&] { return SovereignFSM::Get().GetState(a->GetFormID()); };
			switch (a_flag) {
			case kChild:       return a->IsChild();
			case kTeammate:    return a->IsPlayerTeammate();
			case kGuard:       return a->IsGuard();
			case kUnique:      return base && base->IsUnique();
			case kSummoned:    return a->IsSummoned();
			case kGhost:       return a->IsGhost();
			case kInterior:    return a->GetParentCell() && a->GetParentCell()->IsInteriorCell();
			case kBurdened:    return a->IsOverEncumbered();
			case kTrespassing: return a->IsTrespassing();
			case kRunning:     return a->IsRunning();
			case kSprinting:   return as->IsSprinting() || (a_self && a_moment && a_moment->sprint);
			case kAir:         return a->IsInMidair() || (a_self && a_moment && a_moment->air);
			case kTarget:      return TargetOf(a, a_self ? a_moment : nullptr) != nullptr;
			case kStaggered:   {
				const auto s = state();
				return s == CombatState::kStagger || s == CombatState::kGuardBroken || as->actorState2.staggered;
			}
			case kDrawn:       return as->IsWeaponDrawn();
			case kBlocking:    {
				if (a_self && a_moment) return a_moment->bash;
				const auto s = state();
				return s == CombatState::kBlockGuard || s == CombatState::kBlockHit || s == CombatState::kParryDeflect || a->IsBlocking();
			}
			case kAttacking:   return AttackStateOf(a) != 0;
			case kSneaking:    return a->IsSneaking();
			case kSwimming:    return as->IsSwimming();
			case kMounted:     return a->IsOnMount();
			case kCombat:      return a->IsInCombat();
			case kCasting: {
				for (int i = 0; i < 4; ++i) {
					if (a_n >= 0 && a_n != i) continue;
					const auto* c = a->GetMagicCaster(static_cast<RE::MagicSystem::CastingSource>(i));
					if (c && c->currentSpell && c->state.get() != RE::MagicCaster::State::kNone) return true;
				}
				return false;
			}
			default: return false;
			}
		}

		bool AtLocation(RE::Actor* a_actor, const std::function<bool(RE::BGSLocation*)>& a_is)
		{
			int n = 0;
			for (auto* l = a_actor->GetCurrentLocation(); l && n < 12; l = l->parentLoc, ++n) {
				if (a_is(l)) return true;
			}
			return false;
		}

		bool Same(const RE::TESForm* a_what, RE::TESForm* a_asked)
		{
			if (!a_what) return false;
			if (a_what == a_asked) return true;
			const auto* list = a_asked->As<RE::BGSListForm>();
			return list && list->HasForm(a_what);
		}

		std::int64_t NowMs()
		{
			return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
		}
	}

	struct Movesets::Token::Named
	{
		std::string                           text;
		mutable std::atomic<RE::BGSKeyword*>  found{ nullptr };
		mutable std::atomic<std::int64_t>     asked{ 0 };
	};

	namespace
	{
		RE::BGSKeyword* LookUpKeyword(const std::string& a_name)
		{
			if (auto* k = RE::TESForm::LookupByEditorID<RE::BGSKeyword>(a_name)) return k;
			auto* data = RE::TESDataHandler::GetSingleton();  // one that a plugin has made while the game runs is only in this list
			if (!data) return nullptr;
			for (auto* k : data->GetFormArray<RE::BGSKeyword>()) {
				if (k && _stricmp(k->formEditorID.c_str(), a_name.c_str()) == 0) return k;
			}
			return nullptr;
		}
	}

	RE::BGSKeyword* Movesets::KeywordOf(const Token& a_token)
	{
		if (!a_token.name) return static_cast<RE::BGSKeyword*>(a_token.form);
		const auto& n = *a_token.name;
		if (auto* k = n.found.load(std::memory_order_acquire)) return k;
		const auto now = NowMs();
		if (now < n.asked.load(std::memory_order_relaxed)) return nullptr;
		n.asked.store(now + 20000, std::memory_order_relaxed);
		auto* k = LookUpKeyword(n.text);
		if (k) n.found.store(k, std::memory_order_release);
		return k;
	}

	Movesets& Movesets::Get()
	{
		static Movesets instance;
		return instance;
	}

	Movesets::Token Movesets::Parse(const std::string& a_token)
	{
		using Op = Token::Op;
		Token t;
		if (a_token.empty()) return t;
		const auto part = Split(a_token, '~');
		const char k = a_token[0];
		const auto needs = [&](Op a_op, std::size_t a_at) {  // a form that is not in this game can never be what is asked for
			t.form = part.size() > a_at ? Form(part[a_at]) : nullptr;
			t.op = t.form ? a_op : Op::kConst;
			t.n = 0;
		};
		const auto keyword = [&](Op a_op, std::size_t a_at = 1) {
			const auto a = part.size() > a_at && !part[a_at].empty() ? part[a_at] : std::string{ "?" };
			if (a[0] == 'E') {
				static std::mutex                                                    s_lock;
				static std::unordered_map<std::string, std::unique_ptr<Token::Named>> s_names;  // never emptied, so the pointers stay good
				std::scoped_lock l(s_lock);
				auto&            n = s_names[Plain(a.substr(1))];
				if (!n) {
					n = std::make_unique<Token::Named>();
					n->text = Plain(a.substr(1));
				}
				t.name = n.get();
				t.op = a_op;
				return;
			}
			auto* f = Form(a.substr(1));
			t.form = f ? f->As<RE::BGSKeyword>() : nullptr;
			t.op = t.form ? a_op : Op::kConst;
			t.n = 0;
		};
		const auto operand = [&](const std::string& a) {
			Token::Operand o;
			o.kind = a[0];
			if (a[0] == '#') o.number = static_cast<float>(std::atof(a.c_str() + 1));
			else if (std::strchr("Abxp", a[0])) o.number = static_cast<float>(std::atoi(a.c_str() + 1));
			else if (a[0] == 'N') {
				const auto at = a.find('/');
				o.var = a.substr(1, at == std::string::npos ? at : at - 1).c_str();
				if (at != std::string::npos) {
					o.type = a.back();  // L, R: a hand
					o.form = a.find('/', at + 1) == std::string::npos ? nullptr : Form(a.substr(at + 1));
				}
			}
			else if (a[0] == 'G') {
				auto* f = Form(a.substr(1));
				o.global = f ? f->As<RE::TESGlobal>() : nullptr;
			} else if (a[0] == 'V') {
				const auto at = a.rfind('/');
				o.var = Plain(a.substr(1, at - 1)).c_str();
				o.type = at != std::string::npos && at + 1 < a.size() ? a[at + 1] : 'F';
				static constexpr std::pair<const char*, char> kMoments[] = { { "iFH_MoveInput", 'w' }, { "DirecionalCycleMoveset", 'W' }, { "bFH_FollowUp", 'd' }, { "isDodgingCMF", 'd' },
					{ "bIsDodging", 'd' }, { "ODAA_Pending", 'd' }, { "iFH_ParryHit", 'c' }, { "isParryingCMF", 'c' }, { "GuardCounters_Trigger", 'c' }, { "IsPowerAttackingCMF", 'h' } };
				for (const auto& [n, m] : kMoments) {
					if (_stricmp(n, o.var.c_str()) == 0) o.moment = m;
				}
				if (const int way = Directions::OfVariable(o.var.c_str())) o.moment = static_cast<char>('0' + way);
			}
			return o;
		};
		t.left = a_token.size() > 1 && a_token[1] == 'L';
		switch (k) {
		case '0':
		case '1': t.op = Op::kConst; t.n = k - '0'; break;
		case '!': t.op = Op::kNot; break;
		case '&':
		case '|': t.op = k == '&' ? Op::kAnd : Op::kOr; t.n = std::atoi(a_token.c_str() + 1); break;
		case 'T': t.op = Op::kType; t.n = part.size() > 1 ? std::atoi(part[1].c_str()) : -9; break;
		case 'K': keyword(Op::kKeyword); break;
		case 'W': keyword(Op::kWornKeyword); break;
		case 'Q': needs(Op::kEquipped, 1); break;
		case 'B': needs(Op::kActorBase, 1); break;
		case 'R': needs(Op::kRace, 1); break;
		case 'M':
			needs(Op::kEffect, 1);
			// The target lock of True Directional Movement. Packs allow attacks to the side and back only with it, and our soft lock is one as well.
			if (t.op == Op::kEffect && _stricmp(part[1].c_str(), "TrueDirectionalMovement.esp/804") == 0) t.n = 1;
			// An effect for each of the keys W, A, S and D, the way packs ask for a direction. It knows nothing of a gamepad. We know what either says.
			if (const int way = part.size() > 1 ? KeyEffect(part[1], t.form) : 0) {
				t.op = Op::kKey;
				t.n = way;
			}
			break;
		case 'P': needs(Op::kPerk, 1); break;
		case 'S': needs(Op::kSpell, 1); break;
		case 'O': needs(Op::kWorn, 1); break;
		case 'F': t.op = Op::kFemale; break;
		case 'f': needs(Op::kFaction, 1); break;
		case 'c': needs(Op::kClass, 1); break;
		case 's': needs(Op::kStyle, 1); break;
		case 'v': needs(Op::kVoice, 1); break;
		case 'L': needs(Op::kLocation, 1); break;
		case 'u': needs(Op::kWorld, 1); break;
		case 'i': needs(Op::kForm, 1); break;
		case 'y': needs(Op::kPower, 1); break;
		case 'k': keyword(Op::kActorKeyword); break;
		case 'e': keyword(Op::kEffectKeyword); break;
		case 'l': keyword(Op::kLocationKeyword); break;
		case 'w':
			keyword(Op::kSlotKeyword, 2);
			if (t.op != Op::kConst) t.n = std::clamp(std::atoi(part[1].c_str()), 0, 31);
			break;
		case 'H':
			if (part.size() > 1) {
				for (int i = 0; i < kFlags; ++i) {
					if (part[1] != kFlagNames[i]) continue;
					t.op = Op::kFlag;
					t.n = i;
					t.a.number = part.size() > 2 ? static_cast<float>(std::atoi(part[2].c_str())) : -1.0f;
				}
			}
			break;
		case '^': t.op = Op::kXor; t.n = std::atoi(a_token.c_str() + 1); break;
		case '[': t.op = Op::kOpen; t.n = a_token.size() > 1 ? a_token[1] : 'T'; break;
		case ']': t.op = Op::kClose; break;
		case 'm': t.op = Op::kWay; t.n = part.size() > 1 ? std::atoi(part[1].c_str()) : 0; break;
		case 'D':
			t.op = Op::kChance;
			t.a.number = part.size() > 1 ? static_cast<float>(std::atof(part[1].c_str())) : 0.0f;
			break;
		case 'X':
			if (part.size() == 4 && !part[2].empty() && !part[3].empty()) {
				t.op = Op::kCompare;
				t.n = part[1] == "eq" ? 0 : part[1] == "ne" ? 1 : part[1] == "gt" ? 2 : part[1] == "ge" ? 3 : part[1] == "lt" ? 4 : 5;
				t.a = operand(part[2]);
				t.b = operand(part[3]);
			}
			break;
		default: break;
		}
		return t;
	}

	Movesets::Answer Movesets::Ask(const std::vector<Token>& a_tokens, RE::Actor* a_actor, const Moment* a_moment, bool a_maybe)
	{
		using Op = Token::Op;
		constexpr int    kNo = 0, kYes = 1, kUnknown = 2;
		std::vector<int> st;
		auto* const                                   self = a_actor;
		std::vector<std::pair<RE::Actor*, std::size_t>> outer;  // whom the question was about before "the target", and how much stood on the pile
		// Is the key for this way down? A stick counts as well. Without a moment, for a dodge or a reaction, it is what the player does right now, and like on
		// the keyboard two keys can be down at once. Nothing: somebody else is asked about.
		const auto keyDown = [&](int a_way) -> std::optional<bool> {
			if (a_actor != self) return std::nullopt;
			if (a_moment && a_moment->key >= 0) return a_moment->key == a_way || (a_moment->corner && a_moment->keySide == a_way);
			if (a_moment || !a_actor->IsPlayerRef()) return std::nullopt;
			const auto [key, side] = SovereignFSM::StickOnScreen(static_cast<RE::PlayerCharacter*>(a_actor), SovereignInput::Get().GetSnapshot());
			return key == a_way || side == a_way;
		};
		// OAR numbers actor values as the game does
		const auto most = [&](RE::ActorValue v) { return a_actor->AsActorValueOwner()->GetPermanentActorValue(v) + a_actor->GetActorValueModifier(RE::ACTOR_VALUE_MODIFIER::kTemporary, v); };
		const auto measured = [&](const Token::Operand& o) -> std::optional<float> {
			const auto  is = [&](const char* a_name) { return _stricmp(o.var.c_str(), a_name) == 0; };
			const auto* m = a_actor == self ? a_moment : nullptr;
			auto*       base = a_actor->GetActorBase();
			if (is("Level")) return static_cast<float>(a_actor->GetLevel());
			if (is("Scale")) return a_actor->GetScale();
			if (is("Height")) return base ? std::optional(base->GetHeight()) : std::nullopt;
			if (is("Weight")) return base ? std::optional(base->GetWeight()) : std::nullopt;
			if (is("AttackState")) return static_cast<float>(a_actor == self && m ? 0 : AttackStateOf(a_actor));
			if (is("LifeState")) return static_cast<float>(a_actor->AsActorState()->GetLifeState());
			if (is("SitSleepState")) return static_cast<float>(a_actor->AsActorState()->GetSitSleepState());
			if (is("Moving")) {
				const auto& s = a_actor->AsActorState()->actorState1;
				return s.movingForward ? 1.0f : s.movingRight ? 2.0f : s.movingBack ? 3.0f : s.movingLeft ? 4.0f : 0.0f;
			}
			if (is("Speed")) {
				float x = 0.0f, y = 0.0f;
				return SovereignPoseDriver::Velocity(a_actor, x, y) ? std::optional(std::hypot(x, y)) : std::nullopt;
			}
			if (is("Time")) {
				const auto* c = RE::Calendar::GetSingleton();
				return c ? std::optional(c->GetHour()) : std::nullopt;
			}
			if (is("Held")) {
				auto* eq = a_actor->GetEquippedObject(o.type == 'L');
				return eq ? eq->GetWeight() : 0.0f;
			}
			if (is("Rank")) {
				auto* f = o.form ? o.form->As<RE::TESFaction>() : nullptr;
				return f && a_actor->IsInFaction(f) ? static_cast<float>(a_actor->GetFactionRank(f, a_actor->IsPlayerRef())) : -1.0f;
			}
			if (is("Count")) {
				if (!o.form) return 0.0f;
				const auto all = a_actor->GetInventoryCounts([&](RE::TESBoundObject& x) { return Same(&x, o.form); });
				float      n = 0.0f;
				for (const auto& [x, k] : all) n += static_cast<float>(k);
				return n;
			}
			auto* t = TargetOf(a_actor, m);
			if (is("TargetDistance")) return t ? std::optional(a_actor->GetPosition().GetDistance(t->GetPosition())) : std::nullopt;
			if (is("Relationship")) {
				auto* other = t ? t->GetActorBase() : nullptr;
				if (!base || !other) return std::nullopt;
				const auto* r = RE::BGSRelationship::GetRelationship(base, other);
				return r ? 4.0f - static_cast<float>(r->level.underlying()) : 0.0f;
			}
			return std::nullopt;
		};
		const auto       value = [&](const Token::Operand& o) -> std::optional<float> {
			const auto av = static_cast<RE::ActorValue>(static_cast<int>(o.number));
			switch (o.kind) {
			case '#': return o.number;
			case 'G': return o.global ? std::optional(o.global->value) : std::nullopt;
			case 'A': return a_actor->AsActorValueOwner()->GetActorValue(av);
			case 'b': return a_actor->AsActorValueOwner()->GetBaseActorValue(av);
			case 'x': return most(av);
			case 'p': {
				const float m = most(av);
				return m > 0.0f ? a_actor->AsActorValueOwner()->GetActorValue(av) / m : 0.0f;
			}
			case 'N': return measured(o);
			case 'V': {
				if (o.moment >= '1' && o.moment <= '4') {
					if (const auto down = keyDown(o.moment - '0')) return *down ? 1.0f : 0.0f;
				} else if (a_moment && o.moment && a_actor == self) {
					switch (o.moment) {
					case 'w': return static_cast<float>(a_moment->way);
					case 'W': return static_cast<float>(Directions::Eighth(a_moment->way, a_moment->corner ? a_moment->waySide : 0));
					case 'd': return a_moment->dodge ? 1.0f : 0.0f;
					case 'c': return a_moment->counter ? 1.0f : 0.0f;
					default:  return a_moment->heavy ? 1.0f : 0.0f;
					}
				}
				float f = 0.0f;
				int   i = 0;
				bool  b = false;
				SovereignFSM::Loose u;
				if (o.type == 'I') return a_actor->GetGraphVariableInt(o.var, i) ? std::optional(static_cast<float>(i)) : std::nullopt;
				if (o.type == 'B') return a_actor->GetGraphVariableBool(o.var, b) ? std::optional(b ? 1.0f : 0.0f) : std::nullopt;
				return a_actor->GetGraphVariableFloat(o.var, f) ? std::optional(f) : std::nullopt;
			}
			default: return std::nullopt;
			}
		};
		for (const auto& t : a_tokens) {
			if (t.op == Op::kOpen) {
				RE::Actor* who = nullptr;
				if (a_actor && t.n == 'P') who = RE::PlayerCharacter::GetSingleton();
				else if (a_actor && t.n == 'T') who = a_maybe ? a_actor : TargetOf(a_actor, a_actor == self ? a_moment : nullptr);
				else if (a_actor && t.n == 'M') {
					RE::NiPointer<RE::Actor> mount;
					if (a_actor->GetMount(mount)) who = mount.get();
				}
				outer.emplace_back(a_actor, st.size());
				a_actor = who;
				continue;
			}
			if (t.op == Op::kClose) {
				if (outer.empty() || st.size() != outer.back().second + 1) return Answer::kNo;
				if (a_maybe) st.back() = kUnknown;
				else if (!a_actor) st.back() = kNo;  // nobody there
				a_actor = outer.back().first;
				outer.pop_back();
				continue;
			}
			if (!a_actor && t.op != Op::kNot && t.op != Op::kAnd && t.op != Op::kOr && t.op != Op::kXor) {
				st.push_back(kNo);
				continue;
			}
			switch (t.op) {
			case Op::kConst:   st.push_back(t.n ? kYes : kNo); break;
			case Op::kUnknown: st.push_back(a_maybe ? kNo : kUnknown); break;  // it will not apply later either
			case Op::kWay:     st.push_back(a_maybe || !a_moment ? kUnknown : a_moment->way == t.n); break;
			case Op::kKey: {
				if (a_maybe) st.push_back(kUnknown);
				else {
					const auto down = keyDown(t.n);
					auto*      e = t.form ? t.form->As<RE::EffectSetting>() : nullptr;
					auto*      m = a_actor->AsMagicTarget();
					// Left and right at once, some skills want that: only the keyboard can do it, and only the effects themselves tell
					st.push_back(down && (*down || !a_moment || !a_moment->corner) ? *down : e && m && m->HasMagicEffect(e));
				}
				break;
			}
			case Op::kXor: {
				if (t.n < 0 || st.size() < static_cast<std::size_t>(t.n)) return Answer::kNo;
				int  yes = 0;
				bool open = false;
				for (int i = 0; i < t.n; ++i, st.pop_back()) {
					yes += st.back() == kYes;
					open |= st.back() == kUnknown;
				}
				st.push_back(open ? kUnknown : yes == 1);
				break;
			}
			case Op::kFaction: {
				auto* f = t.form->As<RE::TESFaction>();
				st.push_back(f && a_actor->IsInFaction(f));
				break;
			}
			case Op::kActorKeyword: {
				auto* k = KeywordOf(t);
				st.push_back(k && a_actor->HasKeyword(k));
				break;
			}
			case Op::kSlotKeyword: {
				auto* k = KeywordOf(t);
				auto* arm = k ? a_actor->GetWornArmor(static_cast<RE::BGSBipedObjectForm::BipedObjectSlot>(1u << t.n), true) : nullptr;
				st.push_back(arm && arm->HasKeyword(k));
				break;
			}
			case Op::kEffectKeyword: {
				auto* k = KeywordOf(t);
				auto* m = a_actor->AsMagicTarget();
				st.push_back(a_maybe ? kUnknown : k && m && m->HasMagicEffectWithKeyword(k, nullptr));
				break;
			}
			case Op::kLocationKeyword: {
				auto* k = KeywordOf(t);
				st.push_back(k && AtLocation(a_actor, [&](RE::BGSLocation* l) { return l->HasKeyword(k); }));
				break;
			}
			case Op::kLocation: st.push_back(AtLocation(a_actor, [&](RE::BGSLocation* l) { return l == t.form; })); break;
			case Op::kWorld:    st.push_back(a_actor->GetWorldspace() == t.form); break;
			case Op::kForm:     st.push_back(a_actor == t.form || a_actor->GetActorBase() == t.form); break;
			case Op::kPower:    st.push_back(a_actor->GetActorRuntimeData().selectedPower == t.form); break;
			case Op::kClass: {
				auto* base = a_actor->GetActorBase();
				st.push_back(base && base->npcClass == t.form);
				break;
			}
			case Op::kStyle: {
				auto* base = a_actor->GetActorBase();
				st.push_back(base && base->GetCombatStyle() == t.form);
				break;
			}
			case Op::kVoice: {
				auto* base = a_actor->GetActorBase();
				st.push_back(base && base->voiceType == t.form);
				break;
			}
			case Op::kFlag:
				st.push_back(a_maybe && t.n >= kTrespassing ? kUnknown : HasFlag(a_actor, t.n, static_cast<int>(t.a.number), a_actor == self, a_moment));
				break;
			case Op::kOpen:
			case Op::kClose: break;
			case Op::kNot:
				if (st.empty()) return Answer::kNo;
				if (st.back() != kUnknown) st.back() = st.back() == kYes ? kNo : kYes;
				break;
			case Op::kAnd:
			case Op::kOr: {
				if (t.n < 0 || st.size() < static_cast<std::size_t>(t.n)) return Answer::kNo;
				const int decides = t.op == Op::kAnd ? kNo : kYes;
				int       r = decides == kNo ? kYes : kNo;
				for (int i = 0; i < t.n; ++i) {
					const int v = st.back();
					st.pop_back();
					if (v == decides) r = decides;
					else if (v == kUnknown && r != decides) r = kUnknown;
				}
				st.push_back(r);
				break;
			}
			case Op::kType:        st.push_back(EquippedType(a_actor, t.left) == t.n); break;
			case Op::kKeyword:     {
				auto* k = KeywordOf(t);
				st.push_back(k && EquippedKeyword(a_actor, t.left, k));
				break;
			}
			case Op::kEquipped:    st.push_back(Same(a_actor->GetEquippedObject(t.left), t.form)); break;
			case Op::kActorBase: {
				auto* base = a_actor->GetActorBase();
				st.push_back(base && (base == t.form || (t.form->GetFormID() == 0x7 && a_actor->IsPlayerRef())));
				break;
			}
			case Op::kRace:        st.push_back(a_actor->GetRace() == t.form); break;
			case Op::kEffect: {
				if (a_maybe) {
					st.push_back(kUnknown);
					break;
				}
				auto* e = t.form->As<RE::EffectSetting>();
				auto* m = a_actor->AsMagicTarget();
				const auto& cfg = GetSettings();
				const bool  locked = t.n == 1 && cfg.softLockEnabled && cfg.softLockCountsAsLock && a_actor == self && a_actor->IsPlayerRef() && a_moment && a_moment->target;
				st.push_back(locked || (e && m && m->HasMagicEffect(e)));
				break;
			}
			case Op::kPerk: {
				auto* p = t.form->As<RE::BGSPerk>();
				st.push_back(p && a_actor->HasPerk(p));
				break;
			}
			case Op::kSpell: {
				auto* s = t.form->As<RE::SpellItem>();
				st.push_back(s && a_actor->HasSpell(s));
				break;
			}
			case Op::kWorn:        st.push_back(a_actor->GetWornArmor(t.form->GetFormID()) != nullptr); break;
			case Op::kWornKeyword: {
				auto* k = KeywordOf(t);
				st.push_back(k && WornKeyword(a_actor, k));
				break;
			}
			case Op::kFemale: {
				auto* base = a_actor->GetActorBase();
				st.push_back(base && base->GetSex() == RE::SEX::kFemale);
				break;
			}
			case Op::kChance: {
				if (a_maybe) {
					st.push_back(kUnknown);
					break;
				}
				static std::mt19937 rng{ std::random_device{}() };
				st.push_back(std::uniform_real_distribution<float>(0.0f, 1.0f)(rng) < t.a.number);
				break;
			}
			case Op::kCompare: {
				if (a_maybe && (std::strchr("VAbxpN", t.a.kind) || std::strchr("VAbxpN", t.b.kind))) {
					st.push_back(kUnknown);
					break;
				}
				const auto a = value(t.a), b = value(t.b);
				if (!a || !b) {  // a variable of a framework that is not installed: the state it stands for never happens
					st.push_back(kNo);
					break;
				}
				const float d = *a - *b;
				const bool  same = std::abs(d) < 1e-4f;
				st.push_back(t.n == 0 ? same : t.n == 1 ? !same : t.n == 2 ? d > 0.0f && !same : t.n == 3 ? d > 0.0f || same : t.n == 4 ? d < 0.0f && !same : d < 0.0f || same);
				break;
			}
			}
		}
		return st.size() != 1 ? Answer::kNo : static_cast<Answer>(st.back());
	}

	void Movesets::LoadIndex(std::vector<std::filesystem::path> a_dirs)
	{
		_dirs = std::move(a_dirs);
		auto                     index = std::make_shared<Index>();
		std::string              line;
		int                      here = 0, open = 0, other = 0;
		std::vector<std::string> lines;
		std::vector<std::size_t> from;  // which folder a line is from
		for (std::size_t i = 0; i < _dirs.size(); ++i) {
			std::ifstream is(_dirs[i] / L"movesets.txt");
			while (std::getline(is, line)) {
				lines.push_back(line);
				from.push_back(i);
			}
		}
		for (std::size_t n = 0; n < lines.size(); ++n) {
			line = lines[n];
			if (!line.empty() && line.back() == '\r') line.pop_back();
			const auto f = Split(line, '|');
			// The rules contain '|' themselves (the OR of a condition), so everything after the fourth separator is one field
			if (f.size() < 5 || f[0].size() != 9) continue;
			std::size_t at = 0;
			for (int i = 0; i < 4; ++i) at = line.find('|', at) + 1;
			Entry e;
			e.key = f[0];
			e.id = static_cast<std::uint32_t>(std::strtoul(f[0].c_str() + 1, nullptr, 16));
			e.weapon = static_cast<WeaponClassId>(std::clamp(std::atoi(f[1].c_str()), 0, kKinds - 1));
			e.name = Plain(f[2]);
			e.dir = _dirs[from[n]];
			// The same moveset in two folders: the first one counts
			if (std::ranges::any_of(index->entries, [&](const Entry& x) { return x.key == e.key || (x.weapon == e.weapon && x.name == e.name && x.dir != e.dir); })) continue;
			const auto at0 = index->entries.size();
			for (const auto& r : Split(line.substr(at), ';')) {
				const auto p = Split(r, '>');
				if (p.size() != 4 && p.size() != 5) continue;
				std::error_code ec;
				const auto      folder = std::filesystem::path("Data") / Path(Plain(p[0]));
				if (!std::filesystem::exists(folder, ec)) continue;  // made from a pack that is not part of this game
				if (!SameConditions(folder, p[3])) {
					++other;
					continue;
				}
				e.installed = true;
				Rule rule{ at0, std::atoll(p[1].c_str()), {}, {}, false };
				const auto words = Split(p[2], ',');
				for (std::size_t w = 0; w < words.size(); ++w) {
					const auto& t = words[w];
					rule.named |= (t.starts_with("KR") || t.starts_with("QR")) && (w + 1 == words.size() || words[w + 1] != "!");
					rule.left |= t.starts_with("KL") || t.starts_with("QL") || t.starts_with("TL");
					rule.tokens.push_back(Parse(t));
					rule.draw |= t == "1r";
				}
				if (p.size() == 5) rule.slots = Split(p[4], ' ');
				open += std::ranges::any_of(rule.tokens, [](const Token& t) { return t.op == Token::Op::kUnknown; });
				index->rules.push_back(std::move(rule));
			}
			here += e.installed;
			index->entries.push_back(std::move(e));
		}
		std::ranges::stable_sort(index->rules, [](const Rule& a, const Rule& b) { return a.priority > b.priority; });
		logger::info("Movesets: {} known, {} of them from packs in this game, {} rules ({} ask for something this plugin cannot check), {} left out because the conditions in the game are different ones", index->entries.size(), here, index->rules.size(), open, other);
		_choices.clear();
		std::unique_lock l(_lock);
		_index = std::move(index);
		_made.clear();  // the files may be others now
		_work.clear();
		_folders.reset();
		_foldersAsked = false;
		++_round;
		for (auto& [key, clips] : _clips) _retired.push_back(std::move(clips));
		_clips.clear();
	}

	std::shared_ptr<const Movesets::Index> Movesets::Now() const
	{
		std::shared_lock l(_lock);
		return _index;
	}

	std::shared_ptr<const std::vector<Movesets::Entry>> Movesets::Entries() const
	{
		const auto index = Now();
		return { index, &index->entries };
	}

	void Movesets::Import(const std::filesystem::path& a_out, bool a_force)
	{
		const auto& bank = ClipBank::Get();
		if (!bank.IsLoaded() || _importing.exchange(true)) return;
		{
			std::unique_lock l(_lock);
			_out = a_out;
		}
		_progress.stage = _progress.done = _progress.total = 0;
		_progress.stop = false;
		std::thread([this, a_out, a_force, bones = bank.GetSkeleton()] {
			::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
			Import::Result r;
			try {
				Import::Options o;
				o.data = "Data";
				o.out = a_out;
				o.bones = bones;
				o.owner = Import::OwnerLookup(o.data);
				o.plain = GetSettings().keepAnimatorTiming;
				o.threads = std::clamp(static_cast<int>(std::thread::hardware_concurrency()) - 2, 1, 6);  // the game is running
				o.force = a_force;
				r = Import::Run(o, _progress);
			} catch (const std::exception& e) {
				r.error = e.what();
			}
			if (!r.ok) logger::error("Movesets: the import failed after {:.1f} s: {}", r.seconds, r.error);
			else if (!r.changed) logger::info("Movesets: {} animations in the installed packs, nothing new ({:.1f} s)", r.files, r.seconds);
			else logger::info("Movesets: {} sets made from {} animations in {:.1f} s; {} attacks measured, {} repaired, {} refused", r.sets, r.files, r.seconds, r.attacks, r.repaired, r.refused);
			{
				std::unique_lock l(_lock);
				_last = r;
				_ran = true;
			}
			if (r.ok && r.changed) {
				if (const auto* tasks = SKSE::GetTaskInterface()) tasks->AddTask([this] { LoadIndex(_dirs); });
			}
			_importing = false;
		}).detach();
	}

	Movesets::ImportState Movesets::GetImport() const
	{
		std::shared_lock l(_lock);
		return { _importing, _ran, _progress.stage, _progress.done, _progress.total, _last, _out };
	}

	void Movesets::Forget() { _choices.clear(); }

	// The weapon class of a moveset is read from its name and conditions, and for special weapons that is a guess: a pike is a greatsword to
	// one mod and an axe to the next. A rule that names the weapon itself is asked whatever the class. Only what is meant for one hand is kept
	// from somebody with two weapons, unless the rule says something about the left hand.
	bool Movesets::Fits(const Rule& a_rule, WeaponClassId a_made, WeaponClassId a_held)
	{
		if (a_made == a_held) return true;
		if (!a_rule.named || static_cast<std::uint8_t>(a_made) >= kStep) return false;
		return a_rule.left || (a_made != WeaponClassId::kDualWield && a_held != WeaponClassId::kDualWield);
	}

	int Movesets::ByRules(const Index& a_index, RE::Actor* a_actor, WeaponClassId a_class)
	{
		auto&      c = _choices[a_actor->GetFormID()];
		const auto now = NowMs();
		if (now < c.until && c.weapon == a_class) return c.entry;
		// The player's may depend on something that has just changed, so it is looked up for nearly every blow
		const int before = c.weapon == a_class ? c.entry : -2;
		c = { now + (a_actor->IsPlayerRef() ? 150 : 2000), a_class, -1 };
		for (const auto& r : a_index.rules) {
			if (Fits(r, a_index.entries[r.entry].weapon, a_class) && Applies(r.tokens, a_actor)) {
				c.entry = static_cast<int>(r.entry);
				break;
			}
		}
		if (a_actor->IsPlayerRef() && c.entry != before) logger::info("Movesets: the packs' rules give the player '{}'", c.entry < 0 ? "nothing, so Skyrim's own moves" : a_index.entries[c.entry].name.c_str());
		return c.entry;
	}

	bool Movesets::Ready(const Entry& a_entry)
	{
		{
			std::shared_lock l(_lock);
			if (auto it = _clips.find(a_entry.key); it != _clips.end()) return it->second->state.load(std::memory_order_acquire) == 1;
		}
		auto slot = std::make_shared<Clips>();
		{
			std::unique_lock l(_lock);
			if (!_clips.emplace(a_entry.key, slot).second) return false;  // somebody else was faster
		}
		std::thread([slot, path = a_entry.dir / (a_entry.key + ".tpcb"), name = a_entry.name] {
			const auto t0 = NowMs();
			if (ClipBank::Get().ReadClips(path, slot->clips)) {
				for (const auto& c : slot->clips) slot->byId.emplace(c.id, &c);
				logger::info("Movesets: '{}' read, {} moves in {} ms", name, slot->clips.size(), NowMs() - t0);
				slot->state.store(1, std::memory_order_release);
			} else {
				logger::error("Movesets: '{}' cannot be read from {}, using Skyrim's own moves", name, path.string());
				slot->state.store(2, std::memory_order_release);
			}
		}).detach();
		return false;
	}

	std::shared_ptr<const Movesets::Folders> Movesets::PackFolders()
	{
		std::unique_lock l(_lock);
		if (_folders || _foldersAsked || _dirs.empty()) return _folders;
		_foldersAsked = true;
		// Only the packs of this game count here, so only what the importer has found at its last look. Up to a thousand small files are compared.
		std::thread([this, round = _round, list = _dirs.front() / L"attacks.txt"] {
			::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
			const auto t0 = NowMs();
			auto       out = std::make_shared<Folders>();
			try {
				std::ifstream is(list);
				std::string   line;
				while (std::getline(is, line)) {
					if (!line.empty() && line.back() == '\r') line.pop_back();
					const auto a = line.find('|'), b = a == std::string::npos ? a : line.find('|', a + 1);
					if (b == std::string::npos) continue;
					const auto p = Split(line.substr(b + 1), '>');
					if (p.size() != 4) continue;
					Folder f;
					f.name = Plain(line.substr(0, a));
					f.rel = Plain(p[0]);
					f.dir = std::filesystem::path("Data") / Path(f.rel);
					if (!SameConditions(f.dir, p[3])) continue;
					f.priority = std::atoll(p[1].c_str());
					for (const auto& t : Split(p[2], ',')) {
						f.tokens.push_back(Parse(t));
						const auto& x = f.tokens.back();
						f.special |= x.op == Token::Op::kCompare && (x.a.moment == 'd' || x.a.moment == 'c' || x.b.moment == 'd' || x.b.moment == 'c');
					}
					{
						int  ways = 0;
						bool eighths = false;
						for (const auto& x : f.tokens) {
							if (x.op == Token::Op::kKey) ways |= 1 << x.n;
							if (x.op != Token::Op::kCompare) continue;
							for (const auto& [v, w] : { std::pair(&x.a, &x.b), std::pair(&x.b, &x.a) }) {
								if (v->moment >= '1' && v->moment <= '4') ways |= 1 << (v->moment - '0');
								eighths |= v->moment == 'W' && w->kind == '#' && w->number > 0.0f && static_cast<int>(w->number) % 2 == 0;
							}
						}
						f.corner = eighths || (ways & (ways - 1)) != 0;
					}
					for (const auto& m : Split(line.substr(a + 1, b - a - 1), ',')) {
						if (const auto at = m.find('='); at != std::string::npos) f.files.emplace_back(m.substr(0, at), Plain(m.substr(at + 1)));
					}
					out->push_back(std::move(f));
				}
			} catch (const std::exception& e) {
				logger::error("Movesets: the list of attack folders cannot be read: {}", e.what());
				out->clear();
			}
			std::ranges::stable_sort(*out, [](const Folder& a, const Folder& b) { return a.priority > b.priority; });
			logger::info("Movesets: following the packs' own rules, {} folders of attacks ({} ms)", out->size(), NowMs() - t0);
			std::unique_lock l(_lock);
			if (round == _round) _folders = std::move(out);
		}).detach();
		return nullptr;
	}

	namespace
	{
		// Blows out of a guard and the special attacks come from the packs' rules also when everything else does not
		bool Always(char a_kind) { return a_kind == 'B' || a_kind == 'W' || a_kind == 'C'; }

		// Does this mark in an animation send off a spell that harms somebody? By the files of Payload Interpreter, which casts it. Any thread, but the
		// game's data has to be loaded.
		bool SendsSpell(const std::string& a_mark)
		{
			static const Payloads s_known = [] {
				Payloads p;
				if (!::GetModuleHandleW(L"PayloadInterpreter.dll")) return p;  // nobody would cast them
				std::error_code ec;
				int             n = 0;
				for (std::filesystem::directory_iterator it(L"Data/SKSE/PayloadInterpreter/Config", ec), end; !ec && it != end; it.increment(ec)) {
					if (_wcsicmp(it->path().extension().c_str(), L".ini") != 0) continue;
					std::ifstream is(it->path());
					p.Read(is);
					++n;
				}
				logger::info("Movesets: the packs' spells read from {} files", n);
				return p;
			}();
			return std::ranges::any_of(s_known.CastBy(a_mark), [](const Payloads::Spell& s) {
				auto*       data = RE::TESDataHandler::GetSingleton();
				auto*       form = data ? data->LookupForm(s.id & 0xFFFFFF, s.plugin) : nullptr;
				const auto* spell = form ? form->As<RE::SpellItem>() : nullptr;
				if (!spell || spell->GetDelivery() != RE::MagicSystem::Delivery::kAimed || !AimAssist::Harmful(spell)) return false;
				return std::ranges::any_of(spell->effects, [](const RE::Effect* e) { return e && e->baseEffect && e->baseEffect->data.projectileBase; });
			});
		}
	}

	std::shared_ptr<Movesets::Clips> Movesets::Open(const Folder& a_folder, WeaponClassId a_class, bool a_bashOnly, bool a_now)
	{
		std::uint32_t h = 2166136261u;
		for (const char c : a_folder.rel) h = (h ^ static_cast<std::uint8_t>(c)) * 16777619u;
		const bool plain = GetSettings().keepAnimatorTiming;
		h = (h ^ (static_cast<std::uint32_t>(a_class) + 100u + (a_bashOnly ? 20u : 0u) + (plain ? 40u : 0u))) * 16777619u;
		const auto       key = std::format("m{:08x}", h);
		std::unique_lock l(_lock);
		if (const auto it = _clips.find(key); it != _clips.end()) {
			// Wanted at this moment, so it goes before what is only read ahead
			if (const auto at = std::ranges::find_if(_work, [&](const auto& w) { return w.key == key; }); a_now && at != _work.end() && at != _work.begin()) {
				auto w = std::move(*at);
				_work.erase(at);
				_work.push_front(std::move(w));
			}
			return it->second;
		}
		auto slot = std::make_shared<Clips>();
		_clips.emplace(key, slot);
		auto files = a_folder.files;
		if (a_bashOnly) std::erase_if(files, [](const auto& f) { return !Always(f.first[0]); });
		_work.insert(a_now ? _work.begin() : _work.end(), Work{ slot, key, a_folder.name + " " + a_folder.rel.substr(a_folder.rel.rfind('\\') + 1), a_folder.dir, std::move(files), static_cast<int>(a_class), plain });
		if (_working) return slot;
		_working = true;
		std::thread([this, bones = ClipBank::Get().GetSkeleton()] {
			::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
			for (;;) {
				Work w;
				{
					std::unique_lock l(_lock);
					if (_work.empty()) {
						_working = false;
						return;
					}
					w = std::move(_work.front());
					_work.pop_front();
				}
				const auto t0 = NowMs();
				try {
					auto       r = Import::MakeFolder(bones, w.dir, w.files, w.weapon, w.plain, SendsSpell);
					for (auto& c : r.clips) {
						ClipBank::Smooth(c);
						c.id = w.key + "_" + c.id;
					}
					int  usable = 0;
					auto& to = *w.to;
					{
						std::unique_lock l(_lock);
						// The same animation in another folder is already there: that one is played, and this copy is dropped
						std::vector<const ClipData*> at(r.clips.size(), nullptr);
						std::vector<std::size_t>     keep;
						const auto                   mark = [&](std::size_t i) { return (r.hashes[i] * 31 + static_cast<std::uint64_t>(w.weapon) + (w.plain ? 50 : 0)) * 31 + static_cast<std::uint64_t>(r.clips[i].category); };
						for (std::size_t i = 0; i < r.clips.size(); ++i) {
							if (const auto it = _made.find(mark(i)); it != _made.end()) at[i] = it->second;
							else keep.push_back(i);
						}
						to.clips.reserve(keep.size());  // so that the pointers stay good
						for (const auto i : keep) {
							const auto m = mark(i);
							to.clips.push_back(std::move(r.clips[i]));
							at[i] = &to.clips.back();
							to.byId.emplace(at[i]->id, at[i]);
							_made.emplace(m, at[i]);
						}
						for (const auto& m : r.moves) {
							const auto* c = m.clip < at.size() ? at[m.clip] : nullptr;
							usable += c != nullptr;
							to.moves[m.name] = { c, m.light, m.heavy };
						}
					}
					logger::info("Movesets: folder '{}' for weapon {}: {} of {} attacks usable, {} new, {} ms", w.name, w.weapon, usable, w.files.size(), to.clips.size(), NowMs() - t0);
					to.state.store(1, std::memory_order_release);
				} catch (const std::exception& e) {
					logger::error("Movesets: folder '{}' cannot be used: {}", w.name, e.what());
					w.to->state.store(2, std::memory_order_release);
				}
			}
		}).detach();
		return slot;
	}

	bool Movesets::Hitless(const ClipData& a_clip)
	{
		return std::ranges::any_of(std::array{ "_step", "_evade", "_draw", "_hold", "_cast" }, [&](const char* x) { return a_clip.id.ends_with(x); });
	}

	// Most packs know four directions, and a stick is seldom held exactly. So a diagonal counts as the nearer one of its two, except for a folder that is made
	// for two keys at once: one that no single direction can ever satisfy.
	bool Movesets::Suits(const Folder& a_folder, RE::Actor* a_actor, const Moment& a_moment)
	{
		if (Applies(a_folder.tokens, a_actor, &a_moment)) return true;
		if (!a_folder.corner) return false;
		auto m = a_moment;
		m.corner = true;
		if (!Applies(a_folder.tokens, a_actor, &m)) return false;
		m.corner = false;
		for (int way = 0; way <= 4; ++way) {
			m.way = m.key = way;
			if (Applies(a_folder.tokens, a_actor, &m)) return false;
		}
		return true;
	}

	bool Movesets::Charges(RE::Actor* a_actor, WeaponClassId a_class, int a_n, const Moment& a_moment)
	{
		const auto& cfg = GetSettings();
		if (!cfg.followPackRules || !ClipBank::Get().IsLoaded() || cfg.movesets[static_cast<std::size_t>(a_class)] != kByRules) return false;
		const auto folders = PackFolders();
		const auto name = 'P' + std::to_string(a_n);
		for (const auto& f : *folders) {
			if (std::ranges::none_of(f.files, [&](const auto& x) { return x.first == name; }) || Ask(f.tokens, a_actor, nullptr, true) == Answer::kNo) continue;
			const auto clips = Open(f, a_class, false);
			if (clips->state.load(std::memory_order_acquire) == 1) {
				const auto it = clips->moves.find(name);
				if (it != clips->moves.end() && it->second.clip && it->second.clip->id.ends_with("_draw")) return true;
			}
			if (Suits(f, a_actor, a_moment)) return false;  // this one goes first already now
		}
		return false;
	}

	std::vector<std::string> Movesets::Opening(const ClipData& a_clip)
	{
		std::vector<std::string> out;
		for (const auto& a : a_clip.annotations) {
			if (a.time <= 0.10f && _strnicmp(a.text.c_str(), "PIE.", 4) == 0 && !SendsSpell(a.text)) out.push_back(a.text);
		}
		return out;
	}

	Movesets::PackAttack Movesets::Attack(RE::Actor* a_actor, WeaponClassId a_class, char a_kind, int a_n, const Moment& a_moment, bool a_special, bool a_quiet)
	{
		const auto& cfg = GetSettings();
		const bool  bash = a_kind == 'B';
		if ((!cfg.followPackRules && !Always(a_kind)) || !a_actor || !ClipBank::Get().IsLoaded()) return {};
		if (a_class == WeaponClassId::kAny) a_class = WeaponClassId::kSword1H;
		if (a_actor->IsPlayerRef() ? cfg.movesets[static_cast<std::size_t>(a_class)] != kByRules : !cfg.enemyMovesets) return {};
		const auto folders = PackFolders();
		if (!folders) return {};
		if (bash) {
			const int  w = a_class == WeaponClassId::kGreatsword2H ? 2 : a_class == WeaponClassId::kHeavy2H ? 3 : a_class == WeaponClassId::kDualWield ? 4 : a_class == WeaponClassId::kUnarmed ? 5 : 1;
			const std::string want[2] = { SovereignFSM::HasShield(a_actor) ? "BS" : "B" + std::to_string(w), "B0" };
			for (const auto& f : *folders) {
				const auto has = std::ranges::find_if(f.files, [&](const auto& x) { return x.first == want[0] || x.first == want[1]; });
				if (has == f.files.end() || !Suits(f, a_actor, a_moment)) continue;
				const auto clips = Open(f, a_class, !cfg.followPackRules);
				if (clips->state.load(std::memory_order_acquire) != 1) return {};
				const auto at = clips->moves.find(has->first);
				return at != clips->moves.end() ? at->second : PackAttack{};
			}
			return {};
		}
		if (a_kind == 'W') {
			static constexpr const char* kNames[] = { "W1", "W2", "W3" };
			for (const auto& f : *folders) {
				if (std::ranges::none_of(f.files, [](const auto& x) { return x.first[0] == 'W'; }) || !Suits(f, a_actor, a_moment)) continue;
				const auto clips = Open(f, a_class, !cfg.followPackRules);
				if (clips->state.load(std::memory_order_acquire) != 1) return {};
				for (const char* n : kNames) {
					const auto at = clips->moves.find(n);
					if (at == clips->moves.end() || !at->second.clip || (at->second.clip->id.ends_with("_charge") && !SovereignFSM::HasShield(a_actor))) continue;
					auto r = at->second;
					r.n = 1;
					logger::info("Movesets: rules pick the special attack {} of '{}' (priority {}), then light {} heavy {}", n, f.rel.substr(f.rel.rfind('\\') + 1), f.priority, r.light, r.heavy);
					return r;
				}
			}
			logger::info("Movesets: no pack has a special attack for this weapon now");
			return {};
		}
		// A string that names an attack nobody has starts again
		for (const int n : { a_n, 1 }) {
			// BFCO starts a heavy with a direction from a file of its own, if the pack has one: ahead, right, back, left
			const std::string aside = a_kind == 'P' && n == 1 && a_moment.way ? std::string{ 'P', "ARBL"[a_moment.way - 1] } : std::string{};
			for (const auto& f : *folders) {
				const auto has = [&](const std::string& a_name) { return std::ranges::any_of(f.files, [&](const auto& x) { return x.first == a_name; }); };
				const bool turned = !aside.empty() && has(aside);
				auto       want = a_kind + std::to_string(n);
				if ((!turned && !has(want)) || !Suits(f, a_actor, a_moment)) continue;
				if (a_special && !f.special) return {};
				const auto clips = Open(f, a_class, !cfg.followPackRules);
				if (clips->state.load(std::memory_order_acquire) != 1) {
					if (a_actor->IsPlayerRef()) logger::info("Movesets: rules pick {} of '{}', which is still being read", want, f.rel.substr(f.rel.rfind('\\') + 1));
					return {};
				}
				PackAttack r;
				if (const auto it = turned ? clips->moves.find(aside) : clips->moves.end(); it != clips->moves.end() && it->second.clip) {
					r = it->second;
					want = aside;
				} else if (const auto at = clips->moves.find(want); at != clips->moves.end()) r = at->second;
				if (r.clip && r.clip->id.ends_with("_charge") && !SovereignFSM::HasShield(a_actor)) r.clip = nullptr;  // a blow with a shield nobody carries
				if (r.clip && !a_actor->IsPlayerRef() && Hitless(*r.clip)) r.clip = nullptr;  // enemies are planned by when they hit
				r.n = n;
				if (a_actor->IsPlayerRef() && !a_quiet) {
					logger::info("Movesets: rules pick {} of '{}' (priority {}, stick {}){}, then light {} heavy {}", want, f.rel.substr(f.rel.rfind('\\') + 1), f.priority, a_moment.way, r.clip ? "" : ", which is no blow", r.light, r.heavy);
				}
				return r;
			}
			if (a_n == 1) break;
		}
		return {};
	}

	// The attacks that could come up with the weapon in hand, so that they are there at the first blow
	void Movesets::Foresee(RE::Actor* a_player)
	{
		const auto folders = PackFolders();
		if (!folders) return;
		static std::tuple<std::shared_ptr<const Folders>, RE::TESForm*, RE::TESForm*> s_last{};
		const std::tuple<std::shared_ptr<const Folders>, RE::TESForm*, RE::TESForm*>  now{ folders, a_player->GetEquippedObject(false), a_player->GetEquippedObject(true) };
		if (now == s_last) return;
		s_last = now;
		const auto w = SovereignFSM::ClassifyWeapon(a_player);
		if (GetSettings().movesets[static_cast<std::size_t>(w)] != kByRules) return;
		const bool bashOnly = !GetSettings().followPackRules;
		int n = 0;
		for (const auto& f : *folders) {
			if (n >= 64) break;  // the others are read when they are wanted
			if (bashOnly && std::ranges::none_of(f.files, [](const auto& x) { return Always(x.first[0]); })) continue;
			if (Ask(f.tokens, a_player, nullptr, true) == Answer::kNo) continue;
			Open(f, w, bashOnly, false);
			++n;
		}
	}

	std::string Movesets::For(RE::Actor* a_actor, WeaponClassId a_class, const char* a_builtIn)
	{
		const auto index = Now();
		if (index->entries.empty() || !a_actor) return a_builtIn;
		const auto& cfg = GetSettings();
		if (a_class == WeaponClassId::kAny) a_class = WeaponClassId::kSword1H;
		const std::uint32_t want = a_actor->IsPlayerRef() ? cfg.movesets[static_cast<std::size_t>(a_class)] : cfg.enemyMovesets ? kByRules : kBuiltIn;
		if (want == kBuiltIn) return a_builtIn;
		const Entry* e = nullptr;
		if (want == kByRules) {
			if (const int i = ByRules(*index, a_actor, a_class); i >= 0) e = &index->entries[i];
		} else {
			for (const auto& x : index->entries) {
				if (x.id == want && x.weapon == a_class) e = &x;
			}
		}
		return e && Ready(*e) ? e->key : a_builtIn;
	}

	// a_whole: the slot itself, else everything that begins like it. Empty: nothing of the packs, or not read yet
	std::vector<const ClipData*> Movesets::Pick(Body a_kind, RE::Actor* a_actor, const std::string& a_slot, bool a_whole)
	{
		std::vector<const ClipData*> out;
		const std::uint32_t          want = GetSettings().movesets[a_kind];
		if (want == kBuiltIn || !a_actor) return out;
		const auto index = Now();
		const auto fits = [&](const std::string& s) { return s.starts_with(a_slot) && (!a_whole || s.size() == a_slot.size() || s[a_slot.size()] == '.'); };
		const auto take = [&](const Entry& e, const std::string& a_name) {
			std::shared_lock l(_lock);
			const auto       it = _clips.find(e.key);
			if (it == _clips.end()) return;
			const auto c = it->second->byId.find(e.key + "_" + a_name);
			if (c != it->second->byId.end() && std::ranges::find(out, c->second) == out.end()) out.push_back(c->second);
		};
		const Rule* won = nullptr;
		for (const auto& r : index->rules) {
			const auto& e = index->entries[r.entry];
			if (static_cast<std::uint8_t>(e.weapon) != a_kind || (want != kByRules && e.id != want) || std::ranges::none_of(r.slots, fits) || !Applies(r.tokens, a_actor)) continue;
			// What does not fit comes from the base moves, not the second best pack: also while the clips are still being read
			if (!Ready(e)) return {};
			if (!won) won = &r;
			for (const auto& s : r.slots) {
				if (fits(s)) take(e, s);
			}
			if (!r.draw) break;
		}
		if (want == kByRules) {
			static std::array<std::pair<std::size_t, std::int64_t>, kKinds> s_last{};
			if (const auto now = won ? std::pair(won->entry + 1, won->priority) : std::pair<std::size_t, std::int64_t>{}; a_actor->IsPlayerRef() && s_last[a_kind] != now) {
				s_last[a_kind] = now;
				static constexpr const char* kNames[4] = { "quick dodge", "roll", "blocked hits", "hit reactions" };
				if (won) logger::info("Movesets: the packs' rules give the player '{}' for {} (priority {})", index->entries[won->entry].name, kNames[a_kind - kStep], won->priority);
				else logger::info("Movesets: the packs' rules give the player nothing for {}, so the usual ones", kNames[a_kind - kStep]);
			}
			return out;
		}
		if (won) return out;
		// Picked by hand: it is used whether the pack's conditions hold or not
		for (const auto& e : index->entries) {
			if (e.id != want || static_cast<std::uint8_t>(e.weapon) != a_kind || !Ready(e)) continue;
			std::shared_lock l(_lock);
			const auto       it = _clips.find(e.key);
			if (it == _clips.end()) break;
			for (const auto& c : it->second->clips) {
				if (const auto s = c.id.substr(10); s.find('.') == std::string::npos && fits(s)) out.push_back(&c);
			}
			break;
		}
		return out;
	}

	const ClipData* Movesets::FromPack(Body a_kind, const std::string& a_id, RE::Actor* a_actor)
	{
		const auto v = Pick(a_kind, a_actor, a_id, true);
		return v.empty() ? nullptr : v.front();
	}

	const ClipData* Movesets::FindBody(Body a_kind, const std::string& a_id, RE::Actor* a_actor)
	{
		const auto* c = FromPack(a_kind, a_id, a_actor);
		return c ? c : ClipBank::Get().FindClip(a_id);
	}

	std::vector<const ClipData*> Movesets::PackClips(Body a_kind, const std::string& a_prefix, RE::Actor* a_actor) { return Pick(a_kind, a_actor, a_prefix, false); }

	void Movesets::Prepare()
	{
		const auto& want = GetSettings().movesets;
		const auto  index = Now();
		for (const auto& e : index->entries) {
			const auto k = static_cast<std::uint8_t>(e.weapon);
			if (k >= kStep && k < kKinds && (want[k] == e.id || (want[k] == kByRules && e.installed))) Ready(e);
		}
		if (auto* player = RE::PlayerCharacter::GetSingleton(); player && ClipBank::Get().IsLoaded()) Foresee(player);
	}

	const ClipData* Movesets::Find(const std::string& a_id) const
	{
		std::shared_lock l(_lock);
		const auto in = [&](const Clips& a_set) -> const ClipData* {  // clips are never thrown away, so the pointer stays good
			if (a_set.state.load(std::memory_order_acquire) != 1) return nullptr;
			const auto c = a_set.byId.find(a_id);
			return c != a_set.byId.end() ? c->second : nullptr;
		};
		if (const auto it = _clips.find(a_id.substr(0, 9)); it != _clips.end()) {
			if (const auto* c = in(*it->second)) return c;
		}
		for (auto it = _retired.rbegin(); it != _retired.rend(); ++it) {
			if (const auto* c = in(**it)) return c;
		}
		return nullptr;
	}
}
