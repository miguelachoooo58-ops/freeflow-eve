#include "sovereign/Stillness.h"
#include "sovereign/GameVersion.h"

#include "Config.h"

#include <map>
#include <set>

namespace TPC::Sovereign
{
	namespace
	{
		constexpr float kIn = 0.07f, kOut = 0.40f;  // seconds

		// The volume of a sound category reaches a sound only when it starts, so in the middle of a fight changing it does nothing that could be
		// heard. Instead the voice of every playing sound is turned down, right after the game has updated it. Nothing is ever changed that a
		// save or the settings menu could keep: with the hush over, the next update of each sound puts its own volume back.
		struct Held
		{
			RE::IXAudio2SourceVoice* voice{ nullptr };
			float                    own{ 1.0f };  // what the game wants
			float                    set{ 1.0f };  // what we wrote
			float                    seen{ 0.0f };  // g_age at its last update
		};
		std::mutex                                               g_lock;  // the audio thread does nearly all of it
		std::unordered_map<const RE::BSXAudio2GameSound*, Held> g_held;
		std::atomic<int>                                         g_heldCount{ 0 };
		std::atomic<float>                                       g_factor{ 1.0f };
		std::atomic<float>                                       g_age{ 0.0f };  // seconds of play, menus not counted: a sound that is only paused keeps its entry
		// For the log: which categories were heard during the hush
		std::map<RE::FormID, std::set<const void*>> g_quiet, g_kept;
		float                                       g_loudOwn{ 0.0f }, g_loudSet{ 0.0f };

		// The game keeps swings, blocks and impacts directly under "Effects"; everything else is in one of these three branches
		bool Hushed(const RE::BSISoundCategory* a_category, RE::FormID& a_outID)
		{
			a_outID = 0;
			static const auto known = RE::VTABLE_BGSSoundCategory[2].address();
			if (!a_category || *reinterpret_cast<const std::uintptr_t*>(a_category) != known) return false;
			const auto* c = static_cast<const RE::BGSSoundCategory*>(a_category);
			a_outID = c->GetFormID();
			for (int depth = 0; c && depth < 12; ++depth, c = c->parentCategory) {
				switch (c->GetFormID()) {
				case 0x00000E9E:  // AudioCategorySFXFadeDuringDialogue: ambience, footsteps, magic, creatures
				case 0x000876BD:  // AudioCategoryVOCGeneral: voices
				case 0x00071E64:  // AudioCategoryMUS: music
					return true;
				default:
					break;
				}
			}
			return false;
		}

		void Settle(RE::BSXAudio2GameSound* a_sound)
		{
			const float factor = g_factor.load(std::memory_order_relaxed);
			if (factor >= 1.0f && g_heldCount.load(std::memory_order_relaxed) == 0) return;
			std::scoped_lock l(g_lock);
			auto  it = g_held.find(a_sound);
			auto* voice = a_sound->sourceVoice;
			if (it != g_held.end() && it->second.voice != voice) it = (g_held.erase(it), g_held.end());  // another sound in the same place
			if (voice && (it != g_held.end() || factor < 1.0f)) {
				float now = 1.0f;
				voice->GetVolume(&now);
				if (it == g_held.end()) {
					RE::FormID id = 0;
					const bool quiet = Hushed(a_sound->category, id);
					if (auto& tally = quiet ? g_quiet : g_kept; tally[id].size() < 64) tally[id].insert(a_sound);
					if (quiet) it = g_held.emplace(a_sound, Held{ voice, now, now }).first;
				}
				if (it != g_held.end()) {
					auto& h = it->second;
					h.seen = g_age.load(std::memory_order_relaxed);
					if (std::abs(now - h.set) > 1e-4f) h.own = now;  // the game has set it since
					h.set = h.own * factor;
					if (now != h.set) voice->SetVolume(h.set);  // every step, however small: what is left out here would pass for a change by the game later
					if (factor < 0.99f && h.own >= g_loudOwn) {
						g_loudOwn = h.own;
						voice->GetVolume(&g_loudSet);
					}
					if (factor >= 1.0f) g_held.erase(it);
				}
			}
			g_heldCount.store(static_cast<int>(g_held.size()), std::memory_order_relaxed);
		}

		// A voice that is used again must not begin with what the hush had left on it
		void Forget(RE::BSXAudio2GameSound* a_sound)
		{
			if (g_heldCount.load(std::memory_order_relaxed) == 0) return;
			std::scoped_lock l(g_lock);
			if (const auto it = g_held.find(a_sound); it != g_held.end()) {
				if (auto* voice = a_sound->sourceVoice; voice && voice == it->second.voice) {
					float now = 1.0f;
					voice->GetVolume(&now);
					if (std::abs(now - it->second.set) <= 1e-4f) voice->SetVolume(it->second.own);
				}
				g_held.erase(it);
			}
			g_heldCount.store(static_cast<int>(g_held.size()), std::memory_order_relaxed);
		}

		struct UpdateHook
		{
			static bool thunk(RE::BSXAudio2GameSound* a_this)
			{
				const bool alive = func(a_this);
				Settle(a_this);
				return alive;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
		struct PlayHook
		{
			static void thunk(RE::BSXAudio2GameSound* a_this)
			{
				Forget(a_this);
				func(a_this);
				Settle(a_this);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
		struct VolumeHook
		{
			static void thunk(RE::BSXAudio2GameSound* a_this)
			{
				func(a_this);
				Settle(a_this);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// A menu that stops the game must not be heard through the hush
		class MenuWatch : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
		{
			RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
			{
				auto* ui = RE::UI::GetSingleton();
				if (a_event && a_event->opening && ui) {
					const auto menu = ui->GetMenu(a_event->menuName);
					if (!menu || menu->PausesGame() || a_event->menuName == RE::LoadingMenu::MENU_NAME) Stillness::Get().Release();
				}
				return RE::BSEventNotifyControl::kContinue;
			}
		};

		void Report()
		{
			static int       told = 0;
			std::scoped_lock l(g_lock);
			if (told < 4) {
				++told;
				const auto list = [](const auto& a_tally) {
					std::string s;
					for (const auto& [id, sounds] : a_tally) s += std::format(" {:06X}x{}", id, sounds.size());
					return s.empty() ? std::string(" none") : s;
				};
				logger::info("Stillness: quiet by category{}, untouched{}; loudest quiet one {:.2f} -> {:.2f}", list(g_quiet), list(g_kept), g_loudOwn, g_loudSet);
			}
			g_quiet.clear();
			g_kept.clear();
			g_loudOwn = g_loudSet = 0.0f;
		}
	}

	Stillness& Stillness::Get()
	{
		static Stillness instance;
		return instance;
	}

	void Stillness::Install()
	{
		if (!GameVersion::IsClass(RE::VTABLE_BSXAudio2GameSound[0], "BSXAudio2GameSound") || !GameVersion::IsClass(RE::VTABLE_BGSSoundCategory[2], "BGSSoundCategory")) {
			logger::warn("Stillness: this version of the game plays its sounds differently, so they are not turned down in slow motion");
			return;
		}
		// The audio thread may already be running, so the way back has to be known before the hook is in
		REL::Relocation<std::uintptr_t> vtbl{ RE::VTABLE_BSXAudio2GameSound[0] };
		const auto                      now = [&](std::size_t a_index) { return reinterpret_cast<const std::uintptr_t*>(vtbl.address())[a_index]; };
		UpdateHook::func = now(0x0E);
		PlayHook::func = now(0x15);
		VolumeHook::func = now(0x18);
		vtbl.write_vfunc(0x0E, UpdateHook::thunk);
		vtbl.write_vfunc(0x15, PlayHook::thunk);
		vtbl.write_vfunc(0x18, VolumeHook::thunk);
	}

	void Stillness::Tick(bool a_still, float a_wallDt)
	{
		if (!_ready) {
			_ready = true;
			if (auto* ui = RE::UI::GetSingleton()) {
				static MenuWatch watch;
				ui->AddEventSink<RE::MenuOpenCloseEvent>(&watch);
			}
		}
		const float age = g_age.load(std::memory_order_relaxed) + a_wallDt;
		g_age.store(age, std::memory_order_relaxed);
		if (_amount == 0.0f && g_heldCount.load(std::memory_order_relaxed) > 0 && std::fmod(age, 5.0f) < a_wallDt) {  // sounds that ended during a hush
			std::scoped_lock l(g_lock);
			std::erase_if(g_held, [&](const auto& kv) { return age - kv.second.seen > 10.0f; });
			g_heldCount.store(static_cast<int>(g_held.size()), std::memory_order_relaxed);
		}
		const float before = _amount;
		_amount = std::clamp(_amount + (a_still ? a_wallDt / kIn : -a_wallDt / kOut), 0.0f, 1.0f);
		if (_amount == before) return;
		if (before == 1.0f) Report();
		const auto& cfg = GetSettings();
		const float soft = _amount * _amount * (3.0f - 2.0f * _amount);
		_vignette.store(soft * std::clamp(cfg.slowMoVignette, 0.0f, 1.0f), std::memory_order_relaxed);
		g_factor.store(1.0f - soft * std::clamp(cfg.slowMoHush, 0.0f, 1.0f), std::memory_order_relaxed);
	}

	void Stillness::Release()
	{
		if (_amount == 0.0f) return;
		_amount = 0.0f;
		_vignette.store(0.0f, std::memory_order_relaxed);
		g_factor.store(1.0f, std::memory_order_relaxed);
	}
}
