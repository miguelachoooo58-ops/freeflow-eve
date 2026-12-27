#include "sovereign/PerilMark.h"

#include "sovereign/ClipBank.h"
#include "sovereign/CreatureBlow.h"
#include "sovereign/GameText.h"
#include "sovereign/SovereignFSM.h"
#include "sovereign/SovereignPoseDriver.h"

namespace TPC::Sovereign
{
	namespace
	{
		using Clock = std::chrono::steady_clock;

		RE::NiCamera* Eye(RE::TESCamera* a_camera)
		{
			auto* root = a_camera ? a_camera->cameraRoot.get() : nullptr;
			if (!root) return nullptr;
			for (auto& child : root->GetChildren()) {
				if (auto* c = child ? netimmerse_cast<RE::NiCamera*>(child.get()) : nullptr) return c;
			}
			return nullptr;
		}

		constexpr float kLongest = BlowWatch::kLongest + 0.5f;  // a creature's mark goes out by itself, should nobody end it

		void FindLimbs(RE::NiAVObject* a_node, std::array<std::pair<int, RE::BSFixedString>, 5>& a_out, int a_depth = 0)
		{
			auto* node = a_node && a_depth < 60 ? a_node->AsNode() : nullptr;
			if (!node) return;
			int        rank = 0;
			const auto limb = static_cast<std::size_t>(LimbOf(TextOf(node->name.c_str()), rank));
			if (limb && (a_out[limb].second.empty() || rank < a_out[limb].first)) a_out[limb] = { rank, node->name };
			for (auto& child : node->GetChildren()) FindLimbs(child.get(), a_out, a_depth + 1);
		}

		// Where the blow will come from
		void Anchor(RE::Actor* a_actor, const RE::BGSAttackData* a_attack, RE::BSFixedString& a_bone, RE::BSFixedString& a_other)
		{
			if (!a_attack) {
				const auto cls = SovereignFSM::ClassifyWeapon(a_actor);
				a_bone = "NPC R Hand [RHnd]";
				if (cls == WeaponClassId::kGreatsword2H || cls == WeaponClassId::kHeavy2H) a_other = "NPC L Hand [LHnd]";
				return;
			}
			auto* root = a_actor->Get3D();
			if (!root) return;
			std::array<std::pair<int, RE::BSFixedString>, 5> limbs{};
			FindLimbs(root, limbs);
			const auto at = [&](Limb l) -> const RE::BSFixedString& { return limbs[static_cast<std::size_t>(l)].second; };
			const auto want = StrikingLimb(TextOf(a_attack->event.c_str()), !at(Limb::kRight).empty());
			for (const auto l : { want, Limb::kRight, Limb::kHead, Limb::kLeft }) {
				if (a_bone.empty()) a_bone = at(l);
			}
		}

		RE::NiPoint3 Where(RE::Actor* a_actor, const RE::BSFixedString& a_bone, const RE::BSFixedString& a_other)
		{
			auto*       root = a_actor->Get3D();
			const auto  find = [&](const RE::BSFixedString& n) { return root && !n.empty() ? root->GetObjectByName(n) : nullptr; };
			const auto* one = find(a_bone);
			const auto* two = find(a_other);
			if (one && two) return (one->world.translate + two->world.translate) * 0.5f;
			if (one) return one->world.translate;
			return root ? root->worldBound.center : a_actor->GetPosition() + RE::NiPoint3{ 0.0f, 0.0f, 80.0f * a_actor->GetScale() };
		}
	}

	PerilMark& PerilMark::Get()
	{
		static PerilMark instance;
		return instance;
	}

	void PerilMark::Start(RE::Actor* a_actor, const RE::BGSAttackData* a_attack)
	{
		if (!a_actor) return;
		Mark mark{ .id = a_actor->GetFormID(), .since = Clock::now(), .creature = a_attack != nullptr };
		Anchor(a_actor, a_attack, mark.bone, mark.other);
		std::scoped_lock l(_lock);
		std::erase_if(_marks, [&](const Mark& m) { return m.id == a_actor->GetFormID(); });
		_marks.push_back(std::move(mark));
	}

	void PerilMark::End(RE::FormID a_id)
	{
		std::scoped_lock l(_lock);
		std::erase_if(_marks, [&](const Mark& m) { return m.id == a_id; });
	}

	void PerilMark::Clear()
	{
		std::scoped_lock l(_lock);
		_marks.clear();
		_count = 0;
	}

	void PerilMark::Place(RE::TESCamera* a_camera)
	{
		std::vector<Mark> marks;
		{
			std::scoped_lock l(_lock);
			if (_marks.empty()) {
				_count = 0;
				return;
			}
			marks = _marks;
		}
		auto* eye = Eye(a_camera);
		if (!eye) return;
		const auto  now = Clock::now();
		const auto& rot = eye->world.rotate.entry;
		const auto& fr = eye->GetRuntimeData2().viewFrustum;
		const float wide = std::max(1e-4f, fr.fRight - fr.fLeft), high = std::max(1e-4f, fr.fTop - fr.fBottom);
		std::array<Spot, 4>     spots{};
		std::vector<RE::FormID> over;
		int                     n = 0;
		for (auto& m : marks) {
			auto*           a = RE::TESForm::LookupByID<RE::Actor>(m.id);
			float           t = 0.0f, dur = 0.0f;
			bool            finished = false;
			const ClipData* clip = nullptr;
			const auto over_ = [&] {
				if (!a || a->IsDead() || !a->Is3DLoaded()) return true;
				if (m.creature) return std::chrono::duration<float>(now - m.since).count() > kLongest;
				return !SovereignPoseDriver::Get().GetPlaybackStatus(m.id, t, dur, finished, clip) || !clip || finished || t >= clip->impactTime;
			};
			if (over_()) {
				over.push_back(m.id);
				continue;
			}
			if (n >= static_cast<int>(spots.size())) continue;
			const auto  at = Where(a, m.bone, m.other);
			const auto  d = at - eye->world.translate;
			// A camera looks along its x axis, y is up and z to the right
			const float ahead = d.x * rot[0][0] + d.y * rot[1][0] + d.z * rot[2][0];
			const float up = d.x * rot[0][1] + d.y * rot[1][1] + d.z * rot[2][1];
			const float right = d.x * rot[0][2] + d.y * rot[1][2] + d.z * rot[2][2];
			auto&       s = spots[n++];
			s.age = std::chrono::duration<float>(now - m.since).count();
			const float x = ahead > 5.0f ? (right / ahead - fr.fLeft) / wide : -1.0f, y = ahead > 5.0f ? (fr.fTop - up / ahead) / high : -1.0f;
			const bool  seen = ahead > 5.0f && x > 0.03f && x < 0.97f && y > -0.25f && y < 0.95f;
			if (seen) {
				s.x = x;
				s.y = std::max(y, 0.05f);  // an arm raised out of the picture: the mark stays inside
				s.size = std::clamp(9.75f / ahead / high, 0.011f, 0.0235f);
			} else {
				const float vx = right, vy = ahead > 0.0f ? -up : std::abs(right) * 0.35f, len = std::max(1.0f, std::hypot(vx, vy));
				s.x = 0.5f + 0.44f * vx / len;
				s.y = 0.5f + 0.38f * vy / len;
				s.size = 0.017f;
			}
			if (!m.told) {
				m.told = true;
				float ex = 0.0f, ey = 0.0f, ez = 0.0f;
				const bool ok = eye->WorldPtToScreenPt3(at, ex, ey, ez, 1e-5f);
				logger::info("Perilous attack {:08X} {}: mark ({}) at {:.2f} / {:.2f} (the game says {:.2f} / {:.2f}, {}), {:.0f} units away", m.id, clip ? clip->id : "of a creature", seen ? TextOf(m.bone.c_str()) : "at the edge", s.x, s.y, ex, 1.0f - ey, ok, ahead);
			}
		}
		std::scoped_lock l(_lock);
		std::erase_if(_marks, [&](const Mark& m) { return std::ranges::find(over, m.id) != over.end(); });
		for (auto& m : _marks) {
			for (const auto& o : marks) {
				if (o.id == m.id) m.told = o.told;
			}
		}
		_spots = spots;
		_count = n;
		_placed = now;
	}

	std::array<PerilMark::Spot, 4> PerilMark::Spots(int& a_outCount) const
	{
		std::scoped_lock l(_lock);
		a_outCount = Clock::now() - _placed < std::chrono::milliseconds(120) ? _count : 0;
		return _spots;
	}
}
