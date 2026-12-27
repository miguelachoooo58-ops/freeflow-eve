#include "sovereign/CreatureMotion.h"
#include "sovereign/WorldProbe.h"

#include <Windows.h>

#include <chrono>
#include <mutex>
#include <unordered_map>

namespace TPC::Sovereign::CreatureMotion
{
	namespace
	{
		using Clock = std::chrono::steady_clock;
		struct Seen
		{
			Carry             now{ Carry::kNone };
			Clock::time_point lookAt{}, heldAt{};
		};
		std::mutex                           g_lock;
		std::unordered_map<RE::FormID, Seen> g_seen;

		Carry Measure(RE::Actor* a_actor)
		{
			auto* root = a_actor->Get3D();
			auto* ctrl = a_actor->GetCharController();
			if (!root || !ctrl || a_actor->IsDead() || a_actor->IsInRagdollState() || a_actor->IsInKillMove()) return Carry::kNone;
			// The game hides bodies nobody looks at as well, so there has to be ground above its feet too
			const auto p = a_actor->GetPosition();
			float      f = 1.0f;
			if (root->GetAppCulled() && WallRay(a_actor, { p.x, p.y, p.z + 230.0f }, { p.x, p.y, p.z + 30.0f }, f)) return Carry::kUnder;
			// It turns the node between the body and its skeleton, which nothing else does
			if (auto* bone = root->GetObjectByName("NPC Root [Root]"); bone && bone->parent && bone->parent != root && bone->parent->local.rotate.entry[2][2] < 0.80f) return Carry::kWall;
			// Whoever really jumps or falls is not standing
			if (ctrl->context.currentState == RE::hkpCharacterStateType::kOnGround && HeightAboveGround(a_actor, 400.0f) > 50.0f) return Carry::kAir;
			return Carry::kNone;
		}
	}

	bool Present()
	{
		static const bool there = [] {
			const bool b = ::GetModuleHandleW(L"CreatureMotion.dll") != nullptr;
			if (b) logger::info("Creature Motion found: creatures it carries through the air, up walls or below the ground are left to it");
			return b;
		}();
		return there;
	}

	Carry Look(RE::Actor* a_actor)
	{
		if (!a_actor || !Present()) return Carry::kNone;
		const auto id = a_actor->GetFormID();
		const auto now = Clock::now();
		{
			std::scoped_lock l(g_lock);
			auto& s = g_seen[id];
			if (now < s.lookAt) return s.now;
			s.lookAt = now + std::chrono::milliseconds(100);
		}
		const auto       is = Measure(a_actor);
		std::scoped_lock l(g_lock);
		auto&            s = g_seen[id];
		if (is != Carry::kNone) s.heldAt = now;
		if (is == s.now || (is == Carry::kNone && now - s.heldAt < std::chrono::milliseconds(250))) return s.now;
		s.now = is;
		static constexpr const char* kSays[] = { "on the ground again", "in the air", "on a wall", "below the ground" };
		logger::info("Creature {:08X} is {} (Creature Motion)", id, kSays[static_cast<int>(is)]);
		return is;
	}

	Carry Of(RE::FormID a_id)
	{
		if (!Present()) return Carry::kNone;
		std::scoped_lock l(g_lock);
		const auto       it = g_seen.find(a_id);
		return it == g_seen.end() || Clock::now() - it->second.lookAt > std::chrono::milliseconds(600) ? Carry::kNone : it->second.now;
	}

	void Clear()
	{
		std::scoped_lock l(g_lock);
		g_seen.clear();
	}
}
