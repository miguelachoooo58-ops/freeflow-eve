#pragma once

namespace TPC::Sovereign
{
	// Slow motion has no sound of its own: the world goes quiet and the edges of the picture go dark, only the blades stay as they are.
	class Stillness
	{
	public:
		static Stillness& Get();

		static void Install();                    // once, before the first sound of a fight
		void Tick(bool a_still, float a_wallDt);  // main thread
		void Release();                           // at once: a menu, a loading screen
		float Vignette() const { return _vignette.load(std::memory_order_relaxed); }  // 0..1, for the thread that draws

	private:
		std::atomic<float> _vignette{ 0.0f };
		float              _amount{ 0.0f };
		bool               _ready{ false };
	};
}
