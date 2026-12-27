#define _SILENCE_CXX17_CODECVT_HEADER_DEPRECATION_WARNING
#include "MenuUI.h"
#include "Config.h"
#include "Version.h"
#include "sovereign/ClipBank.h"
#include "sovereign/Damage.h"
#include "sovereign/Poise.h"
#include "sovereign/GameVersion.h"
#include "sovereign/Movesets.h"
#include "sovereign/PerilMark.h"
#include "sovereign/SovereignEngine.h"
#include "sovereign/SovereignHitEngine.h"
#include "sovereign/SovereignInput.h"
#include "sovereign/SovereignPairedFinisher.h"
#include "sovereign/SovereignPoseDriver.h"
#include "sovereign/Stillness.h"

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4996)
#endif
#include "SKSEMenuFramework.h"
#ifdef _MSC_VER
#pragma warning(pop)
#endif

// Rule for this file: an option is here only if the current engine reads it, and its range is the range the engine accepts.
// Every option is a choice about how a fight plays. Nothing that repairs or
// works around something: that either works by itself or does not belong in this mod.
namespace TPC::MenuUI
{
	namespace
	{
		namespace ui = ImGuiMCP;
		using Sovereign::SovereignPairedFinisher;
		namespace Poise = Sovereign::Poise;

		constexpr ui::ImVec4 kGold{ 0.95f, 0.82f, 0.48f, 1.0f }, kGood{ 0.45f, 0.92f, 0.55f, 1.0f }, kWarn{ 0.95f, 0.70f, 0.35f, 1.0f }, kBad{ 0.95f, 0.45f, 0.45f, 1.0f };

		std::string g_banner;
		bool        g_bannerGood{ true };

		void Say(std::string a_text, bool a_good = true)
		{
			g_banner = std::move(a_text);
			g_bannerGood = a_good;
		}

		void Tip(const char* a_text)
		{
			if (ui::IsItemHovered()) ui::SetTooltip("%s", a_text);
		}
		void Slider(const char* a_label, float& a_v, float a_min, float a_max, const char* a_fmt, const char* a_tip)
		{
			ui::PushItemWidth(260.0f);
			ui::SliderFloat(a_label, &a_v, a_min, a_max, a_fmt);
			ui::PopItemWidth();
			Tip(a_tip);
		}
		void Slider(const char* a_label, int& a_v, int a_min, int a_max, const char* a_tip)
		{
			ui::PushItemWidth(260.0f);
			ui::SliderInt(a_label, &a_v, a_min, a_max);
			ui::PopItemWidth();
			Tip(a_tip);
		}
		void Toggle(const char* a_label, bool& a_v, const char* a_tip)
		{
			ui::Checkbox(a_label, &a_v);
			Tip(a_tip);
		}
		template <std::size_t N>
		void Choice(const char* a_label, int& a_v, const char* const (&a_names)[N], const char* a_tip)
		{
			ui::PushItemWidth(260.0f);
			if (ui::BeginCombo(a_label, a_names[std::clamp(a_v, 0, static_cast<int>(N) - 1)])) {
				for (int i = 0; i < static_cast<int>(N); ++i) {
					if (ui::Selectable(a_names[i], a_v == i)) a_v = i;
				}
				ui::EndCombo();
			}
			ui::PopItemWidth();
			Tip(a_tip);
		}
		void Section(const char* a_title)
		{
			ui::Spacing();
			ui::SeparatorText(a_title);
		}

		// The next key or mouse button that goes down, 0 for none yet, -1 for Escape. Asked of Windows, because the open menu keeps the game from
		// hearing them. The left mouse button works the menu, so it cannot be chosen.
		bool g_wasDown[256]{};

		// The menu keeps the game from hearing the gamepad as well, so its buttons are read from the device: from the game's own, which knows
		// PlayStation pads too, and from Windows. Bit n = key code 266 + n.
		std::uint32_t PadDown()
		{
			std::uint32_t down = 0;
			const auto    add = [&](std::uint32_t a_id) {
				const auto code = SKSE::InputMap::GamepadMaskToKeycode(a_id);
				if (code >= SKSE::InputMap::kMacro_GamepadOffset && code < SKSE::InputMap::kMaxMacros) down |= 1u << (code - SKSE::InputMap::kMacro_GamepadOffset);
			};
			auto* mgr = RE::BSInputDeviceManager::GetSingleton();
			if (const auto* pad = mgr ? mgr->GetGamepad() : nullptr) {
				for (std::uint32_t bit = 0; bit < 16; ++bit) {
					if (pad->IsPressed(1u << bit)) add(1u << bit);
				}
				for (const std::uint32_t trigger : { 0x9u, 0xAu }) {
					if (pad->IsPressed(trigger)) add(trigger);
				}
			}

			struct State { DWORD packet; WORD buttons; BYTE left, right; SHORT stick[4]; };
			using Get_t = DWORD(WINAPI*)(DWORD, State*);
			static const auto get = [] {
				HMODULE dll = nullptr;
				for (const auto* name : { L"xinput1_3.dll", L"xinput1_4.dll", L"xinput9_1_0.dll" }) {
					if (!dll) dll = ::GetModuleHandleW(name);
				}
				if (!dll) dll = ::LoadLibraryExW(L"xinput1_4.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
				return dll ? reinterpret_cast<Get_t>(::GetProcAddress(dll, "XInputGetState")) : nullptr;
			}();
			static constexpr WORD kMask[14] = { 0x1, 0x2, 0x4, 0x8, 0x10, 0x20, 0x40, 0x80, 0x100, 0x200, 0x1000, 0x2000, 0x4000, 0x8000 };  // in the order of SKSE's key codes
			for (DWORD user = 0; get && user < 4; ++user) {
				State s{};
				if (get(user, &s) != ERROR_SUCCESS) continue;
				for (int i = 0; i < 14; ++i) {
					if (s.buttons & kMask[i]) down |= 1u << i;
				}
				if (s.left > 60) down |= 1u << 14;
				if (s.right > 60) down |= 1u << 15;
			}
			return down;
		}
		std::uint32_t g_padWas = 0;
		int  PressedKey()
		{
			int hit = 0;
			for (int vk = 1; vk < 256; ++vk) {
				const bool down = (::GetAsyncKeyState(vk) & 0x8000) != 0, fresh = down && !g_wasDown[vk];
				g_wasDown[vk] = down;
				if (!fresh || hit != 0 || vk == VK_LBUTTON || vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU) continue;  // left and right ones report as well
				if (vk == VK_ESCAPE) hit = -1;
				else if (vk == VK_RBUTTON) hit = 257;
				else if (vk == VK_MBUTTON) hit = 258;
				else if (vk == VK_XBUTTON1) hit = 259;
				else if (vk == VK_XBUTTON2) hit = 260;
				else if (const UINT sc = ::MapVirtualKeyW(static_cast<UINT>(vk), MAPVK_VK_TO_VSC_EX)) hit = static_cast<int>(sc & 0x7F) | ((sc & 0xFF00) == 0xE000 ? 0x80 : 0);
			}
			const auto pad = PadDown(), fresh = pad & ~g_padWas;
			g_padWas = pad;
			if (hit == 0 && fresh) hit = static_cast<int>(SKSE::InputMap::kMacro_GamepadOffset) + std::countr_zero(fresh);
			return hit;
		}

		void KeyPicker(const char* a_label, int& a_key, const char* a_none, const char* a_tip)
		{
			using Sovereign::SovereignInput;
			ui::PushID(a_label);
			if (SovereignInput::WaitsForKey(&a_key)) {
				SovereignInput::WaitForKey(&a_key);
				if (const int key = PressedKey(); key > 0) SovereignInput::AssignKey(&a_key, key);
				else if (key < 0) SovereignInput::WaitForKey(nullptr);
				if (ui::Button("Press a key or button (Esc: cancel)")) SovereignInput::WaitForKey(nullptr);
			} else {
				if (ui::Button(a_key ? SKSE::InputMap::GetKeyName(static_cast<std::uint32_t>(a_key)).c_str() : a_none)) {
					(void)PressedKey();  // what is down right now does not count
					SovereignInput::WaitForKey(&a_key);
				}
				Tip(a_tip);
				if (a_key) {
					ui::SameLine();
					if (ui::SmallButton("Clear")) a_key = 0;
				}
			}
			ui::SameLine();
			ui::Text("%s", a_label);
			ui::PopID();
		}

		bool Loaded(const wchar_t* a_dll) { return ::GetModuleHandleW(a_dll) != nullptr; }

		// Every page: title, its own off switch, content (greyed out while that or the mod is off), save buttons
		struct Switch
		{
			bool Settings::*on{ nullptr };
			const char*      label{ "" };
			const char*      tip{ "" };
			const char*      off{ "" };  // who takes over
		};
		void Page(const char* a_title, void (*a_body)(Settings&), bool a_needsEnabled = true, const Switch& a_switch = {})
		{
			auto& s = GetMutableSettings();
			ui::TextColored(kGold, "%s", a_title);
			ui::Separator();
			ui::BeginDisabled(a_needsEnabled && !s.enabled);
			if (a_switch.on) {
				ui::Spacing();
				Toggle(a_switch.label, s.*a_switch.on, a_switch.tip);
				if (!(s.*a_switch.on)) ui::TextColored(kGood, "%s", a_switch.off);
				ui::BeginDisabled(!(s.*a_switch.on));
			}
			a_body(s);
			if (a_switch.on) ui::EndDisabled();
			ui::EndDisabled();

			ui::Spacing();
			ui::Separator();
			ui::Spacing();
			if (ui::Button("Save")) {
				const bool ok = SaveSettings();
				Say(ok ? "Saved to FreeflowCombat.ini." : "Could not write FreeflowCombat.ini. Is it read-only?", ok);
			}
			Tip("Changes apply at once. Save keeps them for the next start.");
			ui::SameLine();
			if (ui::Button("Undo changes")) {
				LoadSettings();
				Say("Back to the saved settings.");
			}
			Tip("Reads FreeflowCombat.ini again and drops everything not saved.");
			ui::SameLine();
			if (ui::Button("Defaults")) {
				ResetDefaults();
				Say("All settings on every page are at their defaults. Save to keep them.");
			}
			Tip("Resets every page, not just this one.");
			if (!g_banner.empty()) {
				ui::Spacing();
				ui::TextColored(g_bannerGood ? kGood : kBad, "%s", g_banner.c_str());
			}
		}

		// Every page shows the choices that change how a fight feels. The numbers behind them are folded away here.
		bool FineTuning()
		{
			ui::Spacing();
			return ui::CollapsingHeader("Fine tuning");
		}

		void CombatBody(Settings& s)
		{
			Section("Your attacks");
			Slider("Attack speed", s.playerWindupSpeed, 0.50f, 1.35f, "%.2fx", "The whole swing: wind-up, cut and recovery. Multiplied with the weapon's own speed.");
			Slider("Hold for a heavy attack", s.heavyHoldSec, 0.12f, 0.40f, "%.2f s", "How long the attack button has to be held before a light attack becomes a heavy one.");
			static constexpr const char* kHolds[] = { "Power attack", "Repeats light attacks", "Nothing" };
			Choice("Holding attack", s.holdAttack, kHolds, "What happens when you keep the attack button held. Without the power attack here, choose a key for it below.");
			Toggle("Jump attacks", s.jumpAttacksEnabled, "Attack in the air: a running attack, or a leaping heavy one if you hold the button. The blow falls as you land.");

			Section("Stamina");
			Toggle("Stamina rules of this mod", s.staminaEnabled, "Off: only power attacks and bashes cost stamina, as much as Skyrim, your perks and your other mods say, and it comes back the way the game does it.");
			ui::BeginDisabled(!s.staminaEnabled);
			Slider("Attacks cost", s.staminaAttackCost, 0.0f, 3.0f, "%.2fx", "Stamina for attacks, counters and bashes. 1.00x: 5 for a light attack, 16 for a heavy one, 12 for a bash. 0 = free. In god mode nothing costs stamina.");
			Slider("Dodges cost", s.staminaDodgeCost, 0.0f, 3.0f, "%.2fx", "1.00x: 8 for a quick step, 13 for a roll. 0 = free.");
			Slider("Blocking costs", s.staminaBlockCost, 0.0f, 3.0f, "%.2fx", "For every blow you block. 1.00x: 8, a heavy blow 18. Without stamina your guard breaks. 0 = free. Parries never cost any.");
			Slider("Recovery", s.staminaRecovery, 0.0f, 5.0f, "%.2fx", "1.00x is the speed Skyrim gives you outside of fights. During a fight Skyrim cuts it to about a third; this does not. It pauses while you attack, dodge or sprint, and halves behind a raised guard. Perks, gear and potions count as usual. 0 = leave it to the game.");
			ui::EndDisabled();

			Section("Controls");
			ui::TextWrapped("Attack, block, sprint and movement follow the game's own control settings, on keyboard, mouse and gamepad.");
			Toggle("Dodging", s.dodgeEnabled, "Off: this mod never dodges and leaves the sprint button alone, for another dodge mod such as TK Dodge RE or The Ultimate Dodge Mod.");
			ui::BeginDisabled(!s.dodgeEnabled);
			KeyPicker("Dodge", s.dodgeKey, "Tap sprint", "As it is, a tap of the sprint button dodges and holding it sprints. With a key of its own, dodging happens on the press and sprint is only sprint.\nChoose a key the game does not use.");
			ui::EndDisabled();
			KeyPicker("Block", s.blockKey, "As in the game", "A guard key of its own. In third person the game's own block button then does nothing while a melee weapon is drawn, so it is free for something else, a power attack for example.");
			KeyPicker("Power attack", s.powerAttackKey, "Hold attack", "One press, one power attack: standing, out of a sprint or in a jump. What holding the attack button does is set above.\nChoose a key the game does not use.");
			KeyPicker("Weapon skill", s.skillKey, "None", "Plays the special attack of your animation packs: weapon arts of MCO packs, combination and special attacks of BFCO packs. The packs' own rules pick it. Without one for the weapon in hand it is a power attack, and it costs as much.\nChoose a key the game does not use.");

			Section("Impact");
			Toggle("Impact effects", s.impactEnabled, "Off: no freeze, no slow motion, no shaking, no sparks and no ring.");
			ui::BeginDisabled(!s.impactEnabled);
			Toggle("Freeze on impact", s.hitstopEnabled, "Attacker and victim stop for a few hundredths of a second when a blow lands.");
			Slider("Slow motion speed", s.slowMoScale, 0.15f, 1.00f, "%.2fx", "World speed after a perfect parry or perfect dodge. 1.00x turns it off.");
			Slider("Slow motion length", s.slowMoSec, 0.10f, 2.00f, "%.2f s", "In real time.");
			Slider("Slow motion hush", s.slowMoHush, 0.0f, 1.0f, "%.2f", "How far ambience, voices, footsteps, magic and music fade while time is slow. Weapons stay as loud as ever. 0 turns it off.");
			Slider("Slow motion vignette", s.slowMoVignette, 0.0f, 1.0f, "%.2f", "How dark the edges of the picture get while time is slow. 0 turns it off.");
			Toggle("Shock ring", s.shockwaveVfxEnabled, "A ring of bent air on a perfect parry or a posture break.");
			ui::EndDisabled();

			Section("Sound");
			Slider("Combat sound volume", s.combatSoundVolume, 0.0f, 1.0f, "%.2f", "Swings, blocks, parries, dodges and warnings.");
			Slider("Dodge sound", s.dodgeSoundVolume, 0.0f, 1.0f, "%.2f", "How loud a dodge is next to the rest. 0 = silent.");

			if (!FineTuning()) return;
			Slider("Input buffer", s.inputBufferSec, 0.10f, 0.60f, "%.2f s", "A press this long before the current move ends is remembered and carried out; attacks 0.20 s longer. Lower feels stricter, higher more forgiving.");
			Slider("Animation smoothing", s.animationSmoothing, 0.50f, 2.00f, "%.2fx", "How softly one move flows into the next, for you and for enemies. Lower is snappier, higher is softer. Blows land at the same moment either way.");
			Toggle("Attack speed bonuses count", s.weaponSpeedMultEnabled, "Perks, enchantments and potions that change attack speed work on you and on enemies.");
			Slider("Flanking", s.flankAngleDeg, 0.0f, 60.0f, "%.0f deg", "Attacking with the stick to the side carries you around the target by about this much, a third further for heavies. 0 = always straight in.");
			ui::BeginDisabled(!s.impactEnabled);
			Slider("Spark size", s.parrySparkScale, 0.30f, 2.00f, "%.2fx", "Sparks on parries, blocks and counters.");
			ui::EndDisabled();
			ui::BeginDisabled(!s.shockwaveVfxEnabled || !s.impactEnabled);
			Slider("Shock ring size", s.shockwaveScale, 0.30f, 2.00f, "%.2fx", "Size of the ring.");
			ui::EndDisabled();
		}

		// What the importer is doing or has done. It works by itself at every start; the button is for files changed while the game runs.
		void ImportStatus()
		{
			auto&      sets = Sovereign::Movesets::Get();
			const auto now = sets.GetImport();
			if (now.running) {
				static constexpr const char* kStages[4] = { "Looking for animation packs", "Reading them", "Measuring their moves", "Writing the movesets" };
				ui::Text("%s...", kStages[std::clamp(now.stage, 0, 3)]);
				ui::ProgressBar(now.total > 0 ? static_cast<float>(now.done) / static_cast<float>(now.total) : 0.0f, { 420.0f, 0.0f });
				return;
			}
			const auto& r = now.last;
			if (!now.ran) ui::TextColored(kWarn, "Your packs could not be looked at. FreeflowCombat.log says why.");
			else if (!r.ok) ui::TextColored(kBad, "The import failed: %s", r.error.c_str());
			else if (r.sets == 0) ui::TextWrapped("No attacks, dodges or reactions found in your packs. Animations inside a BSA archive cannot be used.");
			else if (r.changed && GetSettings().followPackRules) ui::TextWrapped("%d sets made from your packs. Attacks that could not be measured play as their author made them.", r.sets);
			else if (r.changed) ui::TextWrapped("%d sets made from your packs. %d attacks were adjusted to fit. %d have no blow that lands with their weapon (poses, feints): none of them leaves a gap in a combo.", r.sets, r.repaired, r.refused);
			else ui::TextWrapped("%d sets from your packs, up to date.", r.sets);
			if (now.out.empty()) return;
			if (ui::Button("Import again")) sets.Import(now.out, true);
			const auto report = (now.out / "report.txt").u8string();
			Tip(("New or changed packs are found at every start of the game. This does it now.\nWhat was made from which file is listed in\n" + std::string(report.begin(), report.end())).c_str());
		}

		void MovesetsBody(Settings& s)
		{
			using Sovereign::Movesets;
			const auto  entries = Movesets::Get().Entries();
			const auto& all = *entries;
			const auto  here = std::ranges::count_if(all, [](const auto& e) { return e.installed; });
			const auto  label = [](const auto& e) { return e.installed ? e.name : e.name + "  (pack not active)"; };
			ui::Spacing();
			ui::TextWrapped("Animation packs you have installed can be used here: attacks made for BFCO or MCO, dodges, blocks and staggers. They keep their own moves, and get this mod's timing, reach and flow.");
			// Three ways to use them, from "make it fit" to "leave it alone". The two switches can be set one by one below.
			Section("How to play them");
			Toggle("Follow the packs' own rules", s.followPackRules, "Every swing plays the attack that the packs' own rules pick for it in Open Animation Replacer: their combos, branches, directions, conditions and variants. For weapons set to \"As the packs say\". Where they have nothing for the moment, another move of theirs is played, or Skyrim's own.\nOff (Basic): this mod builds one simple moveset per weapon out of your packs.");
			Toggle("Keep the animators' timing", s.keepAnimatorTiming, "Attacks from packs play at the speed they were made for, and the next one begins where the pack says it may. Weapon speed and the attack speed slider still count.\nOff: this mod times every blow so that it lands when you expect it.\nChanging this makes the movesets again, which takes a moment.");
			ui::BeginDisabled(!s.softLockEnabled);
			Toggle("Soft lock counts as target lock", s.softLockCountsAsLock, "Some packs, such as For Honor Reforged, have attacks to the side and back that need the target lock of True Directional Movement. With this they also come while the soft lock has a target.\nOff: only with the real target lock.");
			ui::EndDisabled();
			if (all.empty()) {
				ui::Spacing();
				ImportStatus();
				return;
			}
			if (here == 0) {
				ui::Spacing();
				ui::TextWrapped("None of the imported packs is active in this game. You can still pick a moveset by hand; \"As the packs say\" gives you Skyrim's own.");
			}
			static constexpr const char* kRows[12] = { "", "Sword", "Axe or mace", "Dagger", "Two weapons", "Greatsword", "Battleaxe, warhammer", "Fists", "Quick dodge", "Roll", "Blocked hits", "Hit reactions" };
			for (std::size_t w = 1; w < s.movesets.size(); ++w) {
				if (w == 1) Section("Your moves");
				if (w == Movesets::kStep) Section("Dodges and reactions, you and enemies");
				auto&       now = s.movesets[w];
				// Skyrim has no dodges; those come with this mod
				const std::string base = w == Movesets::kStep || w == Movesets::kRoll ? "This mod's own" : "Skyrim's own";
				std::string       shown = now == Movesets::kBuiltIn ? base : now == Movesets::kByRules ? "As the packs say" : base + " (the chosen one is gone)";
				for (const auto& e : all) {
					if (e.id == now && e.weapon == static_cast<Sovereign::WeaponClassId>(w)) shown = label(e);
				}
				ui::PushItemWidth(420.0f);
				if (ui::BeginCombo(kRows[w], shown.c_str())) {
					if (ui::Selectable(base.c_str(), now == Movesets::kBuiltIn)) now = Movesets::kBuiltIn;
					if (ui::Selectable("As the packs say", now == Movesets::kByRules)) now = Movesets::kByRules;
					Tip("Each pack states which weapon, perk or effect it is meant for. The one that applies is used, with its own priority. Where none applies, Skyrim's own animations are used, and this mod's own dodges.");
					for (const auto& e : all) {
						if (e.weapon == static_cast<Sovereign::WeaponClassId>(w) && ui::Selectable(label(e).c_str(), now == e.id)) now = e.id;
					}
					ui::EndCombo();
				}
				ui::PopItemWidth();
			}
			Section("Enemies");
			Toggle("Enemies use installed packs too", s.enemyMovesets, "As the packs say, if a pack is meant for them. Otherwise they keep Skyrim's own moves.");
			Section("Installed packs");
			ImportStatus();
		}

		void DefenseBody(Settings& s)
		{
			Section("Parry and dodge");
			Toggle("Timed parries", s.parryEnabled, "A block raised just before the blow lands parries it. Off: blocks only block.");
			ui::BeginDisabled(!s.parryEnabled);
			Slider("Perfect parry window", s.perfectParrySec, 0.05f, 0.40f, "%.2f s", "A blow that lands within this time after you raise your guard is parried perfectly.");
			Slider("Normal parry window", s.normalParrySec, 0.05f, 0.80f, "%.2f s", "A blow that lands within this time after you raise your guard, but too late for a perfect parry, is parried normally. Set it no longer than the perfect window to have perfect parries only.");
			Slider("Penalty for spamming block", s.parryCooldownSec, 0.0f, 1.50f, "%.2f s", "If you raise your guard for a moment and nothing hits it, the next guard within this time parries less. Parrying, blocking a blow or holding the guard is never punished. 0 turns it off.");
			static constexpr const char* kSpam[] = { "Perfect parries, then all", "Perfect parries only", "All parries at once" };
			ui::BeginDisabled(s.parryCooldownSec <= 0.0f);
			Choice("Spamming loses", s.parrySpam, kSpam, "What such a guard cannot do. The first choice forgives one bad guess: you can still parry normally, and only more of them in a row take that away as well. Blocking always works.");
			ui::EndDisabled();
			ui::EndDisabled();
			Slider("Perfect dodge window", s.perfectDodgeWindowSec, 0.08f, 0.40f, "%.2f s", "A blow that would hit within this time after the dodge starts makes it perfect. You cannot be hit for at least as long: a quick step protects you for 0.28 s, a roll for 0.42 s.");

			Toggle("Blocks stop the whole blow", s.ownBlocks, "A block that is no parry stops all the damage and costs stamina and posture instead. Off: blocked blows go to Skyrim, which reduces their damage by your skill, perks and gear, and other mods see them as usual. Parries stay as they are.");

			Section("Arrows and spells");
			static constexpr const char* kStops[] = { "Never", "Perfect parries only", "Any parry", "Whenever your guard is up" };
			static constexpr const char* kPays[] = { "Magicka", "Stamina" };
			Choice("Block projectiles", s.blockProjectiles, kStops, "Arrows and bolts that meet your raised guard from the front are stopped completely.");
			Choice("Block spells", s.blockSpells, kStops, "The same for spells that fly: bolts, balls and spikes. Streams, beams and area spells go through.");
			ui::BeginDisabled(s.blockSpells == 0);
			Choice("Blocking spells costs", s.spellBlockCost, kPays, "More for stronger spells. If you cannot pay, the spell hits you. A perfect parry is free.");
			ui::EndDisabled();

			Section("Posture");
			Toggle("Posture", s.postureEnabled, "Blocks, parries and hits wear down posture. At zero the guard breaks.");
			ui::BeginDisabled(!s.postureEnabled);
			Slider("Posture pool", s.basePosturePool, 50.0f, 200.0f, "%.0f", "For you and for regular enemies. Lower breaks sooner.");
			ui::EndDisabled();

			Section("Staggers");
			static constexpr const char* kRules[] = { "Automatic", "This mod", "Another mod or the game" };
			Choice("Who staggers", s.staggerRules, kRules, "Whom an ordinary hit staggers, and for how long. Automatic: a poise mod decides if you have one, otherwise this mod.");
			if (Poise::Others()) {
				ui::TextWrapped("%s", ((Poise::OtherMod().empty() ? std::string("The game") : Poise::OtherMod()) + " decides whom a hit staggers. Parries, blocks and broken guards stay as set here.").c_str());
			} else {
				ui::TextWrapped("%s", "Heavy bodies stand firm: a bear ignores light hits, a giant only gives way when its posture breaks. The boss of a dungeon stands firmer than his people.");
			}
			ui::BeginDisabled(Poise::Others());
			Slider("Poise", s.enemyPoiseSec, 0.0f, 4.0f, "%.2f s", "After a hit staggers an enemy, light attacks only make it flinch for this long. Longer for bosses and large creatures. 0 = no protection.");
			ui::EndDisabled();

			if (!FineTuning()) return;
			Slider("Counter window", s.counterWindowSec, 0.45f, 1.10f, "%.2f s", "How long after a block or parry your next attack is a counter. A perfect parry adds 0.45 s.");
			Slider("Drive others back", s.repelRadius, 0.0f, 600.0f, "%.0f units", "A perfect parry or a killmove makes everybody within this distance reel and stop attacking for a second. 0 turns it off.");
			Slider("Guard broken for", s.guardBrokenWindowSec, 1.20f, 2.40f, "%.2f s", "How long an enemy stays open after a posture break or perfect parry.");
			ui::BeginDisabled(!s.postureEnabled);
			Slider("Boss posture", s.bossPostureMult, 1.0f, 4.0f, "%.2fx", "How long a boss keeps his balance. At 2.00x clean hits break his posture once they have cost him about 40 % of his health, whatever your weapon; parries get there sooner. For the boss of a dungeon, the villains of the big quests, and whoever has a boss bar in TrueHUD.");
			Slider("Perfect parry posture damage", s.perfectParryPostureDmg, 10.0f, 150.0f, "%.0f", "Taken from the attacker's posture.");
			Slider("Normal parry posture damage", s.normalParryPostureDmg, 0.0f, 100.0f, "%.0f", "Taken from the attacker's posture.");
			Slider("Heavy attacks against a guard", s.powerAttackPostureMult, 1.0f, 4.0f, "%.2fx", "Posture damage of your heavy attacks when they are blocked.");
			Slider("Posture recovery delay", s.postureRegenDelaySec, 1.0f, 5.0f, "%.1f s", "Time without a hit before posture starts to come back.");
			ui::EndDisabled();
		}

		// People have different ideas about balance, so all of it is in one place, with one switch.
		void DamageBody(Settings& s)
		{
			namespace Damage = Sovereign::Damage;
			Section("Who decides");
			Toggle("Damage rules of this mod", s.lethalityEnabled, "Off: a blow does exactly the damage Skyrim and your other mods give it, against everybody. Parries, posture, staggers and killmoves keep working.");
			if (s.lethalityEnabled) ui::TextWrapped("%s", "Your weapons, skills, perks and Skyrim's difficulty count as always. The settings below come on top, for your melee attacks only.");
			else ui::TextColored(kGood, "Off. Skyrim and your other mods decide what a blow is worth.");
			ui::BeginDisabled(!s.lethalityEnabled);

			Section("Your blows");
			Slider("All melee damage", s.meleeLethalityMult, 0.25f, 3.00f, "%.2fx", "Multiplies everything your melee attacks do.");
			Slider("Light attacks", s.lightDamageMult, 0.25f, 2.00f, "%.2fx", "They come faster than Skyrim's own swings, so each one is worth a little less. 1.00x = Skyrim's damage.");
			Slider("Heavy attacks", s.heavyDamageMult, 0.25f, 2.00f, "%.2fx", "1.00x = Skyrim's damage for a power attack.");
			Slider("Counterattacks", s.counterDamageMult, 1.00f, 4.00f, "%.2fx", "The attack after a parry, a block or a dodge. 1.00x = no bonus.");
			Slider("Against a broken guard", s.brokenMultRegular, 1.00f, 4.00f, "%.2fx", "The reward for breaking an enemy's posture or a perfect parry. 1.00x = no bonus.");

			Section("No damage sponges");
			Toggle("Limit how much an enemy can take", s.antiSpongeFloorRegular, "A clean hit always takes a fair share of the health of a bandit, guard or soldier, whatever the level, the difficulty or your gear. Good gear still kills faster. Animals, monsters and characters with a name of their own are left alone. Off: only your damage counts.");
			ui::BeginDisabled(!s.antiSpongeFloorRegular);
			Slider("Light hits to kill, at most", s.antiSpongeHits, 2, 20, "For a regular enemy. Heavy attacks and counters need about half as many. Lower = deadlier.");
			Slider("Bosses last longer", s.antiSpongeBossMult, 1.0f, 6.0f, "%.1fx", "How many times more hits the boss of a dungeon can take. Has no effect on animals and monsters.");
			ui::EndDisabled();
			if (Damage::HasFloor(s)) {
				const auto hits = [&](bool a_heavy, bool a_boss) { return Damage::MostHits(s, { .heavy = a_heavy, .boss = a_boss }); };
				ui::TextWrapped("With these settings a bandit falls after %d light or %d heavy hits at the latest, his boss after %d or %d.", hits(false, false), hits(true, false), hits(false, true), hits(true, true));
			} else if (s.lethalityEnabled) {
				ui::TextWrapped("%s", "No limit: how long an enemy lasts is up to its health and your damage.");
			}

			if (FineTuning()) {
				Slider("Bosses: counterattacks", s.counterMultBoss, 1.00f, 4.00f, "%.2fx", "For bosses, instead of the slider for regular enemies. 1.00x = no bonus.");
				Slider("Bosses: broken guard", s.brokenMultBoss, 1.00f, 4.00f, "%.2fx", "For bosses, instead of the slider for regular enemies. 1.00x = no bonus.");
			}
			ui::EndDisabled();
		}

		void EnemiesBody(Settings& s)
		{
			Section("How they fight");
			Slider("Enemy attack speed", s.enemyWindupSpeed, 0.55f, 1.15f, "%.2fx", "How quickly they wind up. Lower gives you more time to read a blow, the blow itself is always fast. The default is 1.00x.");
			Toggle("Combos", s.enemyCombosEnabled, "Enemies follow a blow with more. Alone they use long strings, in a group one or two blows.");
			Toggle("Enemies block", s.activeNpcGuardEnabled, "They raise their guard against your attacks and answer after a few blocks.");
			Toggle("Perilous attacks", s.unblockableHeavyEnemies, "Unblockable heavy blows: from two-handers and bosses, and the power attacks of large creatures such as bears, trolls and giants. A red mark burns on the striking hand until the blow lands. A normal block breaks: dodge, or parry perfectly.");

			Section("Groups");
			Toggle("Coordinate groups", s.threatDirectorEnabled, "Enemies take turns, keep their distance and shoot in volleys. Off: the game's own AI decides.");
			ui::BeginDisabled(!s.threatDirectorEnabled);
			Slider("Attackers at once", s.maxActiveStrikers, 1, 3, "1: one after the other. 2 or 3: now and then two blows overlap.");
			Slider("Pause between attacks", s.proactiveAttackGapSec, 0.30f, 2.50f, "%.2f s", "Breather after each enemy's attack. A single enemy takes up to one and a half times this long, groups up to two and a half times. Lower means more pressure.");
			Slider("Chase bows and magic", s.pursuitStrength, 0.0f, 1.5f, "%.2fx", "If you shoot or cast and keep your distance, melee enemies and creatures stop circling and come after you. Slow ones charge now and then, quick ones leave you time for a shot or two between attacks. 0 = they fight you like a swordsman.");
			Toggle("Volleys", s.rangedVolleyEnabled, "Archers with a clear shot draw together, melee enemies duck, and all arrows fly at once.");
			ui::BeginDisabled(!s.rangedVolleyEnabled);
			Slider("Time between volleys", s.rangedVolleyIntervalSec, 3.0f, 18.0f, "%.1f s", "Average time between two volleys while melee enemies keep you busy. The fewer there are, the more often archers shoot.");
			ui::EndDisabled();
			ui::EndDisabled();

			if (!FineTuning()) return;
			ui::BeginDisabled(!s.enemyCombosEnabled);
			Slider("Longest combo", s.enemyMaxComboHits, 1, 4, "Most blows in one string.");
			ui::EndDisabled();
			ui::BeginDisabled(!s.unblockableHeavyEnemies);
			Toggle("Warn before perilous attacks", s.perilousWarningEnabled, "A red mark on the hand, claw or jaws that will strike (at the edge of the screen if it is out of sight), a red glow and a chime, from the start of the wind-up.");
			ui::EndDisabled();
			ui::BeginDisabled(!s.threatDirectorEnabled);
			Slider("Time between blows", s.minImpactSpacingSec, 0.35f, 1.20f, "%.2f s", "Overlapping attacks land at least this far apart. Animals and monsters keep to it as well.");
			Slider("Circle distance", s.innerRingUnits, 200.0f, 400.0f, "%.0f units", "How far waiting enemies stay away from you.");
			ui::BeginDisabled(!s.rangedVolleyEnabled);
			Toggle("Volley: melee enemies duck", s.volleyDuckEnabled, "They crouch out of the line of fire until the arrows are gone.");
			Toggle("Volley: warning sound", s.rangedWarningCueEnabled, "You hear bows being drawn shortly before the arrows fly, however far away the archers are.");
			Slider("Volley: warning time", s.rangedWarningLeadSec, 0.30f, 1.25f, "%.2f s", "Time between the warning and the shots.");
			Slider("Volley: without melee enemies", s.rangedSoloIntervalMult, 0.35f, 1.00f, "%.2fx", "The time between volleys shrinks to this share when no blade threatens you, and gradually on the way there. 1.00x = always the same.");
			ui::EndDisabled();
			ui::EndDisabled();
		}

		void KillmovesBody(Settings& s)
		{
			Section("Killmoves");
			if (Loaded(L"Kaputt.dll") && s.killmovesEnabled) {
				ui::TextColored(kWarn, "Kaputt NG is loaded and may play killmoves of its own.");
				ui::TextWrapped("Two mods starting killmoves can get in each other's way. Turn off Kaputt's triggers, or turn off killmoves here.");
			}
			Toggle("Killmoves", s.killmovesEnabled, "A blow that kills can turn into a killmove the moment it lands. Off: leaves them to the game or to other mods.");
			ui::BeginDisabled(!s.killmovesEnabled);
			Slider("Chance in a group", s.killmoveChance, 0.0f, 1.0f, "%.2f", "While other enemies are still fighting. Doubled for counters and open enemies. The last enemy always gets one if a move fits.");
			Toggle("Zoom", s.killZoomEnabled, "The camera moves in for the moment of the kill. Works with camera mods too.");
			ui::BeginDisabled(!s.killZoomEnabled);
			Slider("Zoom amount", s.killZoomAmount, 0.10f, 0.85f, "%.2f", "How far the camera moves in: 0.50 is half the way to the fight. Around big creatures it always keeps more distance.");
			Slider("Zoom in", s.killZoomInSec, 0.05f, 1.50f, "%.2f s", "How long the camera takes to move in. Shorter is snappier.");
			Slider("Zoom out", s.killZoomOutSec, 0.05f, 1.50f, "%.2f s", "How long it takes to move back.");
			ui::EndDisabled();
			ui::EndDisabled();

			Section("Blacklist");
			const auto last = SovereignPairedFinisher::LastKillmoveName();
			if (last.empty()) ui::TextDisabled("No killmove played yet.");
			else ui::Text("Last one: %s", last.c_str());
			ui::BeginDisabled(last.empty());
			if (ui::Button("Never play that one again")) {
				std::string name;
				if (SovereignPairedFinisher::BlacklistLastKillmove(name)) Say("Blacklisted " + name + ".");
			}
			ui::EndDisabled();
			Tip("Saved at once.");
			for (const auto& [id, name] : SovereignPairedFinisher::Blacklist()) {
				ui::PushID(static_cast<int>(id));
				if (ui::SmallButton("Allow again")) {
					SovereignPairedFinisher::RemoveFromBlacklist(id);
					Say(name + " may play again.");
				}
				ui::PopID();
				ui::SameLine();
				ui::Text("%s", name.c_str());
			}

			if (!FineTuning()) return;
			ui::BeginDisabled(!s.killmovesEnabled);
			Slider("Bystander distance", s.killmoveCrowdRingUnits, 240.0f, 360.0f, "%.0f units", "How far others stay away while a killmove plays.");
			Slider("Skip the wind-up", s.killmoveRushMax, 1.0f, 3.5f, "%.1fx", "Your blow has already landed, so the killmove's own wind-up plays up to this fast. 1.0x is the original speed.");
			ui::EndDisabled();
		}

		void CameraBody(Settings& s)
		{
			Section("Melee");
			Toggle("Soft lock", s.softLockEnabled, "Your character faces the enemy you are fighting. The camera stays free.");
			Slider("Target range", s.softLockRange, 280.0f, 850.0f, "%.0f units", "How far away enemies are picked, for the soft lock and for your attacks.");
			Slider("Pull towards the target", s.lungeStrength, 0.0f, 1.0f, "%.2fx", "How far an attack may carry you beyond its own steps to reach an enemy. 0 = only the steps of the animation itself.");

			Section("Bows, crossbows, staves and spells");
			Toggle("Aim assist", s.aimAssistEnabled, "The enemy last under the crosshair stays selected while you look around. In third person, for weapons and spells aimed at enemies.");
			ui::BeginDisabled(!s.aimAssistEnabled);
			Toggle("Spells and staves too", s.aimSpellsEnabled, "Bolts and projectiles are steered like arrows, held streams and beams follow the selected enemy.");
			Toggle("Mark the target", s.aimMarkerEnabled, "Shows True Directional Movement's lock-on symbol on the selected enemy, in the style, size and opacity you chose there. Needs TrueHUD and True Directional Movement.");
			ui::EndDisabled();

			Section("Camera");
			const bool other = Loaded(L"SmoothCam.dll") || Loaded(L"Cinemacam.dll");
			if (other) {
				ui::TextDisabled("Your camera mod is in charge of the camera.");
			} else {
				Toggle("Pull back in fights", s.dynamicCameraEnabled, "The camera moves back a little against several or very large enemies.");
			}

			if (!FineTuning()) return;
			ui::BeginDisabled(!s.softLockEnabled);
			Slider("Soft lock: turn speed", s.softLockTurnSpeedMult, 1.8f, 6.0f, "%.1fx", "How quickly you turn to the target.");
			Slider("Soft lock: let go when looking away", s.softLockReleaseAngleDeg, 85.0f, 170.0f, "%.0f deg", "The lock drops when the camera points this far away from the target.");
			ui::EndDisabled();
			Slider("Stay on a parried enemy", s.softLockCounterHoldSec, 0.40f, 3.00f, "%.2f s", "After a parry or perfect dodge the target cannot jump to somebody else for this long.");
			ui::BeginDisabled(!s.aimAssistEnabled);
			Slider("Aim assist: strength", s.aimSteerDegPerSec, 0.0f, 180.0f, "%.0f deg/s", "Shots leave towards the selected enemy and correct their course by this much. 0 = the game's own flight, beams included.");
			Slider("Aim assist: range", s.aimRange, 800.0f, 6000.0f, "%.0f units", "Enemies further away are not selected.");
			ui::EndDisabled();
			if (other) return;
			ui::BeginDisabled(!s.dynamicCameraEnabled);
			Slider("Pull back from groups", s.camCrowdMaxZoomOffset, 0.10f, 0.64f, "%.2f", "How far the camera pulls back.");
			Toggle("Pull back from giants and dragons", s.creatureCameraFramingEnabled, "Keeps tall enemies in the picture.");
			ui::BeginDisabled(!s.creatureCameraFramingEnabled);
			Slider("Pull back from large creatures by", s.creatureMaxZoomBonus, 0.00f, 0.55f, "%.2f", "How far the camera pulls back.");
			ui::EndDisabled();
			ui::EndDisabled();
		}

		void Status(const char* a_what, bool a_ok, const char* a_good, const char* a_bad)
		{
			ui::Text("%s:", a_what);
			ui::SameLine();
			ui::TextColored(a_ok ? kGood : kWarn, "%s", a_ok ? a_good : a_bad);
		}

		void StatusBody(Settings& s)
		{
			ui::Spacing();
			Toggle("Freeflow Combat on", s.enabled, "Master switch. Off: the game's own combat.");

			Section("Is everything working?");
			if (Loaded(L"FreeFlowCombatPrototype.dll")) ui::TextColored(kBad, "FreeFlowCombatPrototype.dll is loaded, so this mod stays off. Disable the prototype.");
			if (const auto& why = Sovereign::GameVersion::WhyOff(); !why.empty()) ui::TextColored(kBad, "This mod stays off: %s.", why.c_str());
			ui::Text("Version %s on Skyrim %s", kModVersionText, Sovereign::GameVersion::Name().c_str());
			const auto& bank = Sovereign::ClipBank::Get();
			const auto  st = Sovereign::SovereignPoseDriver::Get().GetStats();
			const auto  clips = std::format("{} loaded", bank.GetClips().size());
			const auto& error = Sovereign::SovereignEngine::Get().BaseError();
			Status("Animations", bank.IsLoaded(), clips.c_str(), error.empty() ? "not loaded" : error.c_str());
			Status("Animation playback", st.installed && st.motionHooksInstalled, "active", "not installed");
			Status("Precision", Sovereign::SovereignHitEngine::Get().IsPrecisionActive(), "connected", "not found, using the built-in hit detection");
			Status("True Directional Movement", st.tdmConnected, "connected", Loaded(L"TrueDirectionalMovement.dll") ? "too old, please update it" : "not found, not needed");
			if (Loaded(L"Kaputt.dll")) ui::TextDisabled("Kaputt NG is loaded too. See the Killmoves page.");
			ui::Spacing();
			ui::TextDisabled("Log: Documents\\My Games\\Skyrim Special Edition\\SKSE\\FreeflowCombat.log (.prev.log is the session before)");
		}

		// Behind every window, in front of the game. Nothing in the middle, all of it in the corners.
		void __stdcall DrawVignette()
		{
			const float k = Sovereign::Stillness::Get().Vignette();
			if (k <= 0.004f) return;
			const auto* io = ui::GetIO();
			auto*       to = ui::GetBackgroundDrawList();
			if (!io || !to || io->DisplaySize.x < 16.0f || io->DisplaySize.y < 16.0f) return;
			constexpr int kX = 48, kY = 27;
			const float   w = io->DisplaySize.x / kX, h = io->DisplaySize.y / kY;
			const auto    dark = [k](int a_x, int a_y) {
                const float t = std::clamp((std::hypot(2.0f * a_x / kX - 1.0f, 2.0f * a_y / kY - 1.0f) - 0.70f) / 0.714f, 0.0f, 1.0f);
                return static_cast<ui::ImU32>(255.0f * k * t * t * (3.0f - 2.0f * t) + 0.5f) << 24;
			};
			for (int y = 0; y < kY; ++y) {
				for (int x = 0; x < kX; ++x) {
					const auto a = dark(x, y), b = dark(x + 1, y), c = dark(x + 1, y + 1), d = dark(x, y + 1);
					if (a | b | c | d) ui::ImDrawListManager::AddRectFilledMultiColor(to, { x * w, y * h }, { (x + 1) * w, (y + 1) * h }, a, b, c, d);
				}
			}
		}

		// Perilous attacks: a red star that bursts open with the wind-up and keeps burning until the blow
		void __stdcall DrawPeril()
		{
			int        n = 0;
			const auto spots = Sovereign::PerilMark::Get().Spots(n);
			if (n <= 0) return;
			auto* game = RE::UI::GetSingleton();
			if (!game || !game->IsShowingMenus() || game->GameIsPaused()) return;
			const auto* io = ui::GetIO();
			auto*       to = ui::GetBackgroundDrawList();
			if (!io || !to || io->DisplaySize.x < 16.0f || io->DisplaySize.y < 16.0f) return;
			const auto color = [](float a_alpha, std::uint32_t a_bgr) { return static_cast<ui::ImU32>(255.0f * std::clamp(a_alpha, 0.0f, 1.0f) + 0.5f) << 24 | a_bgr; };
			for (int i = 0; i < n; ++i) {
				const auto& s = spots[i];
				const float open = std::clamp(s.age / 0.16f, 0.0f, 1.0f), burst = (1.0f - open) * (1.0f - open);
				const float r = s.size * io->DisplaySize.y * (1.0f + 1.6f * burst) * (1.0f + 0.09f * std::sin(s.age * 20.0f));
				const float x = s.x * io->DisplaySize.x, y = s.y * io->DisplaySize.y, a = 0.35f + 0.65f * open;
				const auto  star = [&](float a_size, ui::ImU32 a_color) {
					ui::ImVec2 p[8];
					for (int k = 0; k < 8; ++k) {
						const float len = a_size * (k % 2 ? 0.20f : k % 4 ? 1.0f : 0.70f), way = 0.78539816f * k;
						p[k] = { x + len * std::cos(way), y + len * std::sin(way) };
					}
					for (int k = 0; k < 8; ++k) ui::ImDrawListManager::AddTriangleFilled(to, { x, y }, p[k], p[(k + 1) % 8], a_color);
				};
				for (float halo = 1.35f; halo > 0.1f; halo -= 0.09f) ui::ImDrawListManager::AddCircleFilled(to, { x, y }, r * halo, color(0.035f * a, 0x1014E6), 32);
				star(r * 1.18f, color(0.70f * a, 0x000018));  // readable against snow as well
				star(r, color(a, 0x1C22FF));
				star(r * 0.52f, color(a, 0xD8E4FF));
			}
		}

		void __stdcall RenderStatus() { Page("Freeflow Combat", StatusBody, false); }
		void __stdcall RenderCombat() { Page("Attacks and impact", CombatBody); }
		void __stdcall RenderMovesets()
		{
			Page("Movesets", MovesetsBody, true, { &Settings::packsEnabled, "Use installed packs", "Off: you and your enemies fight with Skyrim's own animations.", "Off. Skyrim's own animations are used." });
		}
		void __stdcall RenderDefense()
		{
			Page("Defense and posture", DefenseBody, true, { &Settings::defenseEnabled, "Defense rules of this mod", "Off: blocking works as in Skyrim, with its numbers and your perks. No parries, no posture, and hits stagger as the game or your poise mod decides.", "Off. Blocking and staggers are up to Skyrim and your other mods." });
		}
		void __stdcall RenderDamage() { Page("Damage", DamageBody); }
		void __stdcall RenderEnemies()
		{
			Page("Enemies", EnemiesBody, true, { &Settings::enemiesEnabled, "Enemy behaviour of this mod", "Off: the game's own AI, or your combat AI mod, decides who attacks, when and how, and enemies attack with the game's own animation system.", "Off. The game's own AI or your other mods decide how enemies fight." });
		}
		void __stdcall RenderKillmoves() { Page("Killmoves", KillmovesBody); }
		void __stdcall RenderCamera()
		{
			Page("Targeting and camera", CameraBody, true, { &Settings::targetingEnabled, "Targeting of this mod", "Off: no soft lock, no pull towards the target, no aim assist, and the camera is left alone. Attacks go where you point.", "Off. You swing where you point, and nothing pulls you to an enemy." });
		}
	}

	void Register()
	{
		if (!SKSEMenuFramework::IsInstalled() && ::GetModuleHandleW(L"SKSEMenuFramework") == nullptr) {
			logger::info("FreeflowCombat::MenuUI: SKSEMenuFramework.dll not present; skipping in-game menu registration");
			return;
		}
		if (!GetMenuFrameworkModule()) {
			logger::warn("FreeflowCombat::MenuUI: SKSEMenuFramework.dll found on disk but module handle not loaded yet");
			return;
		}

		const float smfVer = SKSEMenuFramework::GetMenuFrameworkVersion();
		SKSEMenuFramework::SetSection("Freeflow Combat");
		SKSEMenuFramework::AddSectionItem("Status", RenderStatus);
		SKSEMenuFramework::AddSectionItem("Attacks & Impact", RenderCombat);
		SKSEMenuFramework::AddSectionItem("Movesets", RenderMovesets);
		SKSEMenuFramework::AddSectionItem("Defense & Posture", RenderDefense);
		SKSEMenuFramework::AddSectionItem("Damage", RenderDamage);
		SKSEMenuFramework::AddSectionItem("Enemies", RenderEnemies);
		SKSEMenuFramework::AddSectionItem("Killmoves", RenderKillmoves);
		SKSEMenuFramework::AddSectionItem("Targeting & Camera", RenderCamera);
		// Other versions of the framework may lack one of these
		const auto module = GetMenuFrameworkModule();
		if (std::ranges::all_of(std::array{ "RegisterHudElement", "igGetIO", "igGetBackgroundDrawList_Nil", "ImDrawList_AddRectFilledMultiColor" }, [&](const char* n) { return ::GetProcAddress(module, n) != nullptr; })) {
			SKSEMenuFramework::AddHudElement(DrawVignette);
		} else {
			logger::warn("FreeflowCombat::MenuUI: this SKSE Menu Framework cannot draw on the screen, no vignette");
		}
		if (std::ranges::all_of(std::array{ "RegisterHudElement", "igGetIO", "igGetBackgroundDrawList_Nil", "ImDrawList_AddTriangleFilled", "ImDrawList_AddCircleFilled" }, [&](const char* n) { return ::GetProcAddress(module, n) != nullptr; })) {
			SKSEMenuFramework::AddHudElement(DrawPeril);
		} else {
			logger::warn("FreeflowCombat::MenuUI: this SKSE Menu Framework cannot draw on the screen, no mark for perilous attacks");
		}

		logger::info("FreeflowCombat::MenuUI registered with SKSE Menu Framework (v{:.2f}, 8 pages; press F1 in-game)", smfVer);
	}
}
