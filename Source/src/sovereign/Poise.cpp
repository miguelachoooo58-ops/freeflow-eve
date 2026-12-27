#include "sovereign/Poise.h"

#include "Config.h"

#include <Windows.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace TPC::Sovereign::Poise
{
	namespace
	{
		using Clock = std::chrono::steady_clock;

		std::unordered_set<RE::FormID>        g_bosses, g_notBosses, g_bossRaces, g_bossTags;
		std::unordered_map<RE::FormID, float> g_mass;  // races whose number in the game says nothing about how they stand
		std::unordered_map<RE::FormID, bool>  g_strong;  // races whose power attacks do or do not go through a guard, whatever they weigh
		std::string                           g_other;
		RE::BGSKeyword*                       g_dungeon = nullptr;
		RE::BGSKeyword*                       g_clearable = nullptr;

		std::string Lower(std::string_view a_s)
		{
			std::string s(a_s);
			std::ranges::transform(s, s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return s;
		}
		std::string Trim(std::string_view a_s)
		{
			const auto a = a_s.find_first_not_of(" \t\r\""), b = a_s.find_last_not_of(" \t\r\"");
			return a == std::string_view::npos ? std::string{} : std::string(a_s.substr(a, b - a + 1));
		}

		// "Skyrim.esm:0x0131FE"
		RE::FormID Form(const std::string& a_text)
		{
			const auto colon = a_text.rfind(':');
			auto*      data = RE::TESDataHandler::GetSingleton();
			if (colon == std::string::npos || !data) return 0;
			char*      end = nullptr;
			const auto text = Trim(a_text.substr(colon + 1));
			const auto id = std::strtoul(text.c_str(), &end, 16);
			if (end == text.c_str()) return 0;
			auto* form = data->LookupForm(static_cast<RE::FormID>(id & 0xFFFFFF), Trim(a_text.substr(0, colon)));
			return form ? form->GetFormID() : 0;
		}

		// The lines of TrueHUD's boss lists (Race, NPC, LocRefType, NPCBlacklist), plus our own "Weight = <race> = <number>"
		void ReadList(const std::filesystem::path& a_file)
		{
			std::ifstream in(a_file);
			int           used = 0;
			for (std::string line; std::getline(in, line);) {
				if (const auto c = line.find(';'); c != std::string::npos) line.resize(c);
				const auto eq = line.find('=');
				if (eq == std::string::npos) continue;
				const auto key = Lower(Trim(std::string_view(line).substr(0, eq)));
				auto       value = Trim(std::string_view(line).substr(eq + 1));
				float      number = 0.0f;
				if (key == "weight" || key == "unblockable") {
					const auto second = value.find('=');
					if (second == std::string::npos) continue;
					number = std::strtof(value.c_str() + second + 1, nullptr);
					value = Trim(std::string_view(value).substr(0, second));
				}
				auto* set = key == "npc" ? &g_bosses : key == "npcblacklist" ? &g_notBosses : key == "race" ? &g_bossRaces : key == "locreftype" ? &g_bossTags : nullptr;
				if (!set && key != "weight" && key != "unblockable") continue;
				const auto id = Form(value);
				if (!id) continue;  // a plugin that is not installed
				if (set) set->insert(id);
				else if (key == "unblockable") g_strong[id] = number > 0.0f;
				else if (number > 0.0f) g_mass[id] = number;
				++used;
			}
			if (used) logger::info("Poise: {} entries from {}", used, a_file.filename().string());
		}

		float Mass(RE::Actor* a_actor)
		{
			auto* race = a_actor->GetRace();
			if (!race) return 1.0f;
			const auto  it = g_mass.find(race->GetFormID());
			const float mass = it != g_mass.end() ? it->second : race->data.baseMass;
			const float scale = a_actor->GetScale();
			return std::clamp(mass * (scale >= 1.40f ? scale : 1.0f), 0.05f, 20.0f);  // ordinary differences in height do not count, a giant of a man does
		}

		// Mods that decide who staggers. Nearly all of them say "poise" in their name.
		std::string FindOther()
		{
			static constexpr const char* kOthers[] = { "combostagger", "bodycamposture", "valhallacombat" };
			std::error_code ec;
			for (const auto& e : std::filesystem::directory_iterator("Data/SKSE/Plugins", ec)) {
				if (Lower(e.path().extension().string()) != ".dll" || !::GetModuleHandleW(e.path().filename().c_str())) continue;
				const auto name = e.path().stem().string(), low = Lower(name);
				if (low.find("poise") != std::string::npos || std::ranges::find(kOthers, low) != std::end(kOthers)) return name;
			}
			return {};
		}

		struct Reel
		{
			bool              on = false;
			Clock::time_point since{}, until{};
		};
		std::mutex                           g_lock;
		std::unordered_map<RE::FormID, Reel> g_reels;
	}

	void Load()
	{
		g_dungeon = RE::TESForm::LookupByID<RE::BGSKeyword>(0x000130DB);    // LocTypeDungeon
		g_clearable = RE::TESForm::LookupByID<RE::BGSKeyword>(0x000F5E80);  // LocTypeClearable
		g_bossTags.insert(0x000130F7);                                      // the reference type "Boss"
		ReadList("Data/SKSE/Plugins/FreeflowCombat_Bodies.ini");
		// Whoever TrueHUD would give a boss bar should fight like one. Mods that add bosses bring lists for it.
		std::error_code ec;
		for (const auto& e : std::filesystem::directory_iterator("Data/SKSE/Plugins/TrueHUD", ec)) {
			if (Lower(e.path().extension().string()) == ".ini") ReadList(e.path());
		}
		g_other = FindOther();
		logger::info("Poise: {}, {} bosses by name, {} by race, dungeon keywords {}", g_other.empty() ? "no other poise mod" : g_other + " is installed and decides who staggers",
			g_bosses.size(), g_bossRaces.size(), g_dungeon && g_clearable ? "found" : "MISSING");
	}

	float Weight(RE::Actor* a_actor) { return a_actor ? Mass(a_actor) : 1.0f; }

	int ListedStrength(RE::Actor* a_actor)
	{
		const auto* race = a_actor ? a_actor->GetRace() : nullptr;
		const auto  it = race ? g_strong.find(race->GetFormID()) : g_strong.end();
		return it == g_strong.end() ? -1 : it->second ? 1 : 0;
	}

	int Bulk(RE::Actor* a_actor)
	{
		if (!a_actor || a_actor->IsPlayerRef()) return 0;
		const float mass = Mass(a_actor);
		return mass >= 3.90f ? 3 : mass >= 1.75f ? 1 : 0;
	}

	bool Boss(RE::Actor* a_actor)
	{
		if (!a_actor || a_actor->IsPlayerRef()) return false;
		auto*       base = a_actor->GetActorBase();
		const auto* leveled = a_actor->extraList.GetByType<RE::ExtraLeveledCreature>();
		const auto  in = [&](const std::unordered_set<RE::FormID>& a_set) {
			const auto has = [&](const RE::TESForm* a_form) { return a_form && a_set.contains(a_form->GetFormID()); };
			return has(base) || (leveled && (has(leveled->originalBase) || has(leveled->templateBase)));
		};
		if (in(g_notBosses)) return false;
		auto* race = a_actor->GetRace();
		if (in(g_bosses) || (race && g_bossRaces.contains(race->GetFormID()))) return true;

		const auto* tag = a_actor->extraList.GetByType<RE::ExtraLocationRefType>();
		if (!tag || !tag->locRefType || !g_bossTags.contains(tag->locRefType->GetFormID())) return false;
		// The game hangs the same tag on shopkeepers, farmers and guards. It means something only where there is something to clear.
		const auto* home = a_actor->GetEditorLocation();
		for (const auto* l = home; l; l = l->parentLoc) {
			if ((g_dungeon && l->HasKeyword(g_dungeon)) || (g_clearable && l->HasKeyword(g_clearable))) return true;
		}
		return !home && base && !base->IsUnique();
	}

	float PostureMult(RE::Actor* a_actor)
	{
		if (!a_actor || a_actor->IsPlayerRef()) return 1.0f;
		const float body = std::clamp(0.30f + 0.70f * Mass(a_actor), 0.50f, 3.50f);
		return std::min(4.0f, body * (Boss(a_actor) ? GetSettings().bossPostureMult : 1.0f));
	}

	float HitCost(RE::Actor* a_actor, bool a_heavy, float a_share)
	{
		const float flat = a_heavy ? 34.0f : 14.0f;
		const bool  boss = Boss(a_actor);
		if (a_share <= 0.0f || (!boss && Bulk(a_actor) == 0)) return flat;
		const float breaksAfter = boss ? std::clamp(0.20f * GetSettings().bossPostureMult, 0.20f, 0.80f) : 0.60f;  // share of its health
		return std::max(flat, std::max(40.0f, GetSettings().basePosturePool) * PostureMult(a_actor) * a_share / breaksAfter);
	}

	bool Others()
	{
		const int rules = GetSettings().staggerRules;
		return rules == 2 || (rules == 0 && !g_other.empty());
	}

	const std::string& OtherMod() { return g_other; }

	bool IsStaggerEvent(std::string_view a_event)
	{
		return (a_event.size() >= 12 && ::_strnicmp(a_event.data(), "staggerStart", 12) == 0) || (a_event.size() >= 6 && ::_strnicmp(a_event.data(), "poise_", 6) == 0);
	}

	// Most mods start the game's own stagger, which says itself how long it lasts. Events with names of their own only say that one begins.
	void Heard(RE::FormID a_id, std::string_view a_event)
	{
		const auto  ev = Lower(a_event);
		const float sec = ev.starts_with("stagger") ? 0.20f : ev.find("start") == std::string::npos ? 0.0f : ev.find("largest") != std::string::npos ? 1.60f :
		                  ev.find("large") != std::string::npos ? 1.20f : ev.find("med") != std::string::npos ? 0.90f : 0.60f;
		if (sec <= 0.0f) return;
		std::scoped_lock l(g_lock);
		if (g_reels.size() > 256) g_reels.clear();
		g_reels[a_id].until = Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<float>(sec));
	}

	bool Reeling(RE::Actor* a_actor)
	{
		if (!a_actor) return false;
		const bool       plays = a_actor->IsStaggering();
		const auto       now = Clock::now();
		std::scoped_lock l(g_lock);
		auto             it = g_reels.find(a_actor->GetFormID());
		if (it == g_reels.end()) {
			if (!plays) return false;
			it = g_reels.emplace(a_actor->GetFormID(), Reel{}).first;
		}
		auto& reel = it->second;
		if (plays && !reel.on) reel.since = now;
		reel.on = plays;
		return plays ? now - reel.since < std::chrono::seconds(4) : now < reel.until;  // never wait for ever for a stagger that forgets to end
	}
}
