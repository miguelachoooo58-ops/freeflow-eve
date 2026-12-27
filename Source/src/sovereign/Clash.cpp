#include "sovereign/Clash.h"
#include "sovereign/ClashWatch.h"
#include "sovereign/SovereignFSM.h"
#include "sovereign/SovereignPairedFinisher.h"

#include <Windows.h>

namespace TPC::Sovereign::Clash
{
	namespace
	{
		constexpr RE::FormID kPlayer = 0x14;

		ClashWatch              g_watch;  // main thread
		RE::ActorHandle         g_partner;
		float                   g_time{ 0.0f };
		std::atomic<bool>       g_running{ false }, g_player{ false };
		std::atomic<RE::FormID> g_held{ 0 }, g_reels{ 0 };

		bool Present()
		{
			static const bool there = [] {
				const bool b = ::GetModuleHandleW(L"CinematicClash.dll") != nullptr;
				if (b) logger::info("Cinematic Clash found: during its weapon locks both fighters are left to it");
				return b;
			}();
			return there;
		}

		bool Blocks(RE::Actor* a_actor)
		{
			bool b = false;
			return a_actor->GetGraphVariableBool("IsBlocking", b) && b;
		}

		float Off(RE::Actor* a_from, RE::Actor* a_to)
		{
			const auto d = a_to->GetPosition() - a_from->GetPosition();
			return std::abs(std::remainder(std::atan2(d.x, d.y) - a_from->data.angle.z, 6.28318531f));
		}

		bool Opposite(RE::PlayerCharacter* a_player, RE::Actor* a_actor)
		{
			return a_actor && a_actor != a_player && !a_actor->IsDead() && a_actor->Is3DLoaded() && a_player->GetPosition().GetDistance(a_actor->GetPosition()) < 180.0f &&
			       SovereignFSM::IsHumanoidActor(a_actor) && Blocks(a_actor) && Off(a_actor, a_player) < 0.9f && Off(a_player, a_actor) < 1.6f;
		}

		RE::ActorHandle FindPartner(RE::PlayerCharacter* a_player)
		{
			RE::ActorHandle best;
			auto*           pl = RE::ProcessLists::GetSingleton();
			float           least = 1.0e9f;
			if (!pl) return best;
			for (auto& h : pl->highActorHandles) {
				auto p = h.get();
				if (!Opposite(a_player, p.get())) continue;
				if (const float d = a_player->GetPosition().GetDistance(p->GetPosition()); d < least) {
					least = d;
					best = h;
				}
			}
			return best;
		}
	}

	void Tick(RE::PlayerCharacter* a_player, float a_dt)
	{
		if (!a_player || !Present()) return;
		auto&            fsm = SovereignFSM::Get();
		ClashWatch::Seen s;
		s.ghost = a_player->IsGhost();
		s.blocks = Blocks(a_player);
		s.ours = fsm.GetStateCopy(kPlayer).vanillaBlockMirrored;
		s.killmove = SovereignPairedFinisher::Get().IsActive() || SovereignPairedFinisher::Get().IsPending();
		s.playerReels = a_player->IsStaggering();

		if (!g_watch.Running() && !g_watch.PartnerReels() && s.blocks && (s.ghost || !s.ours)) g_partner = FindPartner(a_player);
		const auto partner = g_partner.get();
		if (partner) {
			s.partner = Opposite(a_player, partner.get());
			s.partnerReels = partner->IsStaggering();
		}
		s.partnerGone = !partner || partner->IsDead() || !partner->Is3DLoaded() || a_player->GetPosition().GetDistance(partner->GetPosition()) > 300.0f;

		const bool turned = g_watch.Step(a_dt, s);
		const auto id = partner ? partner->GetFormID() : 0;
		g_player.store(g_watch.Player(), std::memory_order_relaxed);
		g_held.store(g_watch.Partner() ? id : 0, std::memory_order_relaxed);
		g_reels.store(g_watch.PartnerReels() ? id : 0, std::memory_order_relaxed);
		g_running.store(g_watch.Running(), std::memory_order_release);
		g_time += a_dt;
		if (!turned) return;
		if (g_watch.Running()) {
			fsm.LetGo(a_player);
			if (partner) fsm.LetGo(partner.get());
			logger::info("Clash with {:08X} begins ({}): both are left to Cinematic Clash", id, s.ghost ? "player untouchable" : "both in a block that is not ours");
		} else {
			logger::info("Clash is over after {:.1f} s, staggering: player {}, opponent {}", g_time, s.playerReels, s.partnerReels);
		}
		g_time = 0.0f;
	}

	bool Running() { return g_running.load(std::memory_order_acquire); }
	bool Holds(RE::FormID a_id) { return a_id != 0 && (a_id == kPlayer ? g_player.load(std::memory_order_relaxed) : a_id == g_held.load(std::memory_order_relaxed)); }
	bool Reels(RE::FormID a_id) { return a_id != 0 && a_id == g_reels.load(std::memory_order_relaxed); }

	void Clear()
	{
		g_watch = {};
		g_partner = {};
		g_time = 0.0f;
		g_running = g_player = false;
		g_held = g_reels = 0;
	}
}
