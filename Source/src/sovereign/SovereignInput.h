#pragma once

#include <chrono>
#include <cstdint>

namespace TPC::Sovereign
{
	enum class CombatIntent : std::uint8_t
	{
		kNone = 0,
		kLightAttack,
		kHeavyAttack,
		kBlock,
		kDodge,
		kFinisher,
		kBash,
		kSkill  // the special attack of a pack
	};

	struct InputSnapshot
	{
		bool  attackHeld{ false };
		bool  powerHeld{ false };  // the power attack key of its own
		float powerHoldSec{ 0.0f };  // how long that one, not the special attack's
		float attackHoldSec{ 0.0f };
		bool  blockHeld{ false };
		float blockHoldSec{ 0.0f };
		bool  dodgeHeld{ false };

		// Normalized local stick/WASD vector: x = right (+1), y = forward (+1)
		float moveX{ 0.0f };
		float moveY{ 0.0f };
		bool  hasMoveInput{ false };
		float moveWorldYaw{ 0.0f };  // exact 360-degree camera-relative world heading (rad)
	};

	class SovereignInput : public RE::BSTEventSink<RE::InputEvent*>
	{
	public:
		static SovereignInput& Get();

		void Install();

	private:
		double _powerAt{ -1.0 };  // the last frame its key was down
		double _powerSince{ -1.0 };

	public:
		void Clear();

		// True when Sovereign owns player combat inputs (3rd person, armed, melee, no blocking menu)
		bool ShouldOwnPlayerCombat() const;
		// The dodge button is ours: as above, and also with a bow, crossbow, staff or spell. Everything else stays with the game then.
		bool ShouldOwnDodge() const;
		// Werewolf or vampire lord: the game's business altogether, its blows and the ones it takes included
		static bool BeastForm();
		// A menu that takes the controls is open (or the game is paused)
		static bool BlockingMenu();

		// Push an explicit intent into the 350ms priority queue (Block > Dodge > Heavy > Light)
		void QueueIntent(CombatIntent a_intent);

		// Peek / consume highest-priority unexpired intent
		CombatIntent PeekIntent() const;
		CombatIntent ConsumeIntent();
		bool         ConsumeSpecificIntent(CombatIntent a_intent);
		void         ClearIntents();
		void         ClearAttackIntents();

		// A dodge was asked for and cannot happen in this tick. Should nothing come of it, the log says why. a_wait: it stays asked for, up to
		// 0.8 s after the press, because what is in its way ends by itself.
		void         NoteDodge(const char* a_why, bool a_wait = false);

		// True when user is holding Sprint/Dodge long enough to engage continuous Sprint
		bool         IsSprintingOverride() const { return _sprintEngagedThisHold; }
		// Drops the native sprint state for a sprint attack lunge. Keeps the hold flag set so a still-held
		// Sprint key cannot instantly re-sprint mid-attack.
		void EndSprintForAttack();
		void EndSprintForGuard();  // raising the guard ends a sprint; to sprint again, press again

		// Tick once per frame on main thread: updates hold timers, promotes held LMB -> Heavy, computes 360° moveWorldYaw
		void Update(float a_dt);

		InputSnapshot GetSnapshot() const;

		// The menu waits for a key for this setting. It has to say so again and again; when it no longer does, the menu was closed.
		static void WaitForKey(int* a_setting);
		static bool WaitsForKey(const int* a_setting);
		static void AssignKey(int* a_setting, int a_code);  // 0 = none; a key can only do one of our things

		// BSTEventSink<RE::InputEvent*>
		RE::BSEventNotifyControl ProcessEvent(RE::InputEvent* const* a_event, RE::BSTEventSource<RE::InputEvent*>*) override;

	private:
		void InstallHandlerSuppressionHooks();
		bool PlayerReady() const { return !WhyNotReady(); }
		static const char* WhyNotReady();  // null: third person, weapon out, on foot, no menu, no killmove
		static bool RangedInHand();      // bow, crossbow, staff or spell where the blade would be

		struct QueuedItem
		{
			CombatIntent intent{ CombatIntent::kNone };
			double       timestampSec{ 0.0 };
		};

		static int PriorityOf(CombatIntent a_i);
		static double NowSec();

		bool                  _installed{ false };
		mutable std::mutex    _lock;
		InputSnapshot         _snap;
		bool                  _wDown{ false }, _sDown{ false }, _aDown{ false }, _dDown{ false };
		float                 _padX{ 0.0f }, _padY{ 0.0f };
		bool                  _heavyPromotedThisPress{ false };
		bool                  _dodgeBtnDown{ false };
		float                 _dodgeHoldSec{ 0.0f };
		bool                  _sprintEngagedThisHold{ false };
		bool                  _wasOwningCombat{ false };
		struct Seen  // when the game last said something about a button
		{
			double at{ 0.0 };
			int    ticks{ 0 };  // since then
		};
		Seen                  _blockSeen, _attackSeen, _sprintSeen;
		QueuedItem            _queue[8]{};
		int                   _queueCount{ 0 };
		double                _dodgeAskedAt{ -1.0 };  // a dodge nobody has carried out yet
		const char*           _dodgeWhy{ nullptr };
	};
}
