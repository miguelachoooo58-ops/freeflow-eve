#pragma once

namespace TPC::Sovereign
{
	// The mark on the hand (claw, jaws) of an enemy whose blow a guard will not hold: flares up with the wind-up and stays until the blow lands or is broken off.
	// Out of sight it sits at the edge of the screen. Drawn over the picture, so it does not depend on what an effect shader does to a body.
	class PerilMark
	{
	public:
		static PerilMark& Get();

		struct Spot
		{
			float x{ 0.0f }, y{ 0.0f };  // 0..1 across the screen, from the top left
			float size{ 0.0f };          // share of the screen height
			float age{ 0.0f };           // seconds since it flared up
		};

		// Main thread. a_attack: the attack of a creature, which has no clip of ours: its mark stays until End.
		void                Start(RE::Actor* a_actor, const RE::BGSAttackData* a_attack = nullptr);
		void                End(RE::FormID a_id);             // any thread
		void                Clear();
		void                Place(RE::TESCamera* a_camera);   // once a frame, with the finished camera
		std::array<Spot, 4> Spots(int& a_outCount) const;     // for the thread that draws; none while the game stands still

	private:
		struct Mark
		{
			RE::FormID                            id{ 0 };
			std::chrono::steady_clock::time_point since{};
			bool                                  told{ false };
			bool                                  creature{ false };
			RE::BSFixedString                     bone, other;  // between the two, if there is another: both hands on one haft
		};
		mutable std::mutex                    _lock;
		std::vector<Mark>                     _marks;
		std::array<Spot, 4>                   _spots{};
		int                                   _count{ 0 };
		std::chrono::steady_clock::time_point _placed{};
	};
}
