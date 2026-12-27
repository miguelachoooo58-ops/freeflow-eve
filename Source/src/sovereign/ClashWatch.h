#pragma once

#include <algorithm>

// When does the weapon lock of the mod Cinematic Clash begin and end? It tells nobody, but it makes the player untouchable and puts both fighters into a
// block, face to face. No game code: tools/test_clash.cpp runs it offline.
namespace TPC::Sovereign
{
	class ClashWatch
	{
	public:
		struct Seen
		{
			bool ghost{ false };         // the game's "nothing can touch him" is set on the player
			bool blocks{ false };        // the player is in a block
			bool ours{ false };          // and it was us who raised it
			bool partner{ false };       // somebody right in front of him blocks as well, face to face
			bool partnerGone{ false };   // once it runs: dead, unloaded or far away
			bool killmove{ false };      // ours is running or about to
			bool playerReels{ false }, partnerReels{ false };
		};

		bool Running() const { return _on; }
		bool Player() const { return _on || _player; }          // the player's body is not ours
		bool Partner() const { return _on; }                    // nor is his opponent's
		bool PartnerReels() const { return !_on && _partner; }  // over, but he is still staggering from it

		// True when it begins or ends
		bool Step(float a_dt, const Seen& a_s)
		{
			_ghostFor = a_s.ghost ? _ghostFor + a_dt : 0.0f;
			if (_on) {
				_byGhost = _byGhost || a_s.ghost;
				_apart = a_s.blocks && a_s.partner ? 0.0f : _apart + a_dt;
				// Its own mark is the surest sign. A block may drop out for a moment; a mark somebody else left on the player must not keep us out for ever.
				if (!a_s.partnerGone && !(_byGhost && !a_s.ghost) && _apart < 0.60f) return false;
				_on = _byGhost = _armed = false;
				_player = _partner = true;
				_after = _foreign = 0.0f;
				return true;
			}
			if (_player || _partner) {
				_after += a_dt;
				const bool wait = _after < 0.10f;
				_player = _player && (wait || (a_s.playerReels && _after < kReel));
				_partner = _partner && (wait || (a_s.partnerReels && _after < kReel));
			}
			if (!a_s.blocks) _armed = true;  // the block it leaves behind is not the next clash
			const bool foreign = _armed && a_s.blocks && !a_s.ours && a_s.partner;
			_foreign = foreign ? _foreign + a_dt : 0.0f;
			if (a_s.killmove || !a_s.blocks || !a_s.partner) return false;
			if (!(a_s.ghost && _ghostFor < kFresh) && _foreign < 0.15f) return false;
			_on = true;
			_player = _partner = false;
			_byGhost = a_s.ghost;
			_apart = 0.0f;
			return true;
		}

	private:
		static constexpr float kFresh = 0.75f;  // older marks belong to something else
		static constexpr float kReel = 2.5f;

		bool  _on{ false }, _byGhost{ false }, _armed{ true }, _player{ false }, _partner{ false };
		float _ghostFor{ 0.0f }, _foreign{ 0.0f }, _apart{ 0.0f }, _after{ 0.0f };
	};
}
