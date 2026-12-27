#include "sovereign/WorldTime.h"

namespace TPC::Sovereign
{
	namespace
	{
		std::atomic<float> g_commanded{ 1.0f };
	}

	void SetWorldTime(float a_scale)
	{
		const float v = std::clamp(a_scale, 0.15f, 1.0f);
		g_commanded.store(v, std::memory_order_relaxed);
		static REL::Relocation<float*> now{ RELOCATION_ID(511882, 388442) };
		static REL::Relocation<float*> target{ RELOCATION_ID(511883, 388443) };
		*target = v;
		*now = v;
		if (auto* timer = RE::BSTimer::GetSingleton()) timer->SetGlobalTimeMultiplier(v, true);
	}

	void NoteWorldTime(float a_scale) { g_commanded.store(std::clamp(a_scale, 0.15f, 1.0f), std::memory_order_relaxed); }

	float CommandedWorldTime() { return g_commanded.load(std::memory_order_relaxed); }
}
