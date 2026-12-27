#pragma once

namespace TPC::Sovereign
{
	// Ray against everything this actor's own body would collide with (walls, ground, other characters; not itself).
	// Main thread only. Returns false when nothing was hit; a_frac is the hit position between a_from (0) and a_to (1).
	inline bool ProbeRay(RE::Actor* a_for, const RE::NiPoint3& a_from, const RE::NiPoint3& a_to, float& a_frac)
	{
		a_frac = 1.0f;
		auto* cell = a_for ? a_for->GetParentCell() : nullptr;
		auto* world = cell ? cell->GetbhkWorld() : nullptr;
		auto* ctrl = a_for ? a_for->GetCharController() : nullptr;
		if (!world || !ctrl) return false;
		const float     k = RE::bhkWorld::GetWorldScale();
		RE::bhkPickData pick;
		pick.rayInput.from = RE::hkVector4(a_from.x * k, a_from.y * k, a_from.z * k, 0.0f);
		pick.rayInput.to = RE::hkVector4(a_to.x * k, a_to.y * k, a_to.z * k, 0.0f);
		ctrl->GetCollisionFilterInfo(pick.rayInput.filterInfo);
		{
			RE::BSReadLockGuard l(world->worldLock);
			world->PickObject(pick);
		}
		if (!pick.rayOutput.HasHit()) return false;
		a_frac = std::clamp(pick.rayOutput.hitFraction, 0.0f, 1.0f);
		return true;
	}

	// Could an arrow from this archer reach the target's chest or head? What an arrow would stick in counts; people do not: they duck.
	// a_layer: what was in the way.
	inline bool ClearShot(RE::Actor* a_archer, RE::Actor* a_target, RE::COL_LAYER& a_layer)
	{
		auto* cell = a_archer ? a_archer->GetParentCell() : nullptr;
		auto* world = cell ? cell->GetbhkWorld() : nullptr;
		auto* ctrl = a_archer ? a_archer->GetCharController() : nullptr;
		if (!world || !ctrl || !a_target) return false;
		const auto from = a_archer->GetPosition() + RE::NiPoint3{ 0.0f, 0.0f, 0.80f * std::max(60.0f, a_archer->GetHeight()) };
		const float k = RE::bhkWorld::GetWorldScale();
		for (const float height : { 0.62f, 0.92f }) {
			const auto  to = a_target->GetPosition() + RE::NiPoint3{ 0.0f, 0.0f, height * std::max(60.0f, a_target->GetHeight()) };
			const float len = std::max(1.0f, from.GetDistance(to));
			const auto  dir = (to - from) / len;
			float       at = 0.0f;
			bool        blocked = false;
			for (int i = 0; i < 12 && at < len - 20.0f; ++i) {
				const auto      a = from + dir * at;
				RE::bhkPickData pick;
				pick.rayInput.from = RE::hkVector4(a.x * k, a.y * k, a.z * k, 0.0f);
				pick.rayInput.to = RE::hkVector4(to.x * k, to.y * k, to.z * k, 0.0f);
				ctrl->GetCollisionFilterInfo(pick.rayInput.filterInfo);
				pick.rayInput.filterInfo.SetCollisionLayer(RE::COL_LAYER::kProjectile);
				{
					RE::BSReadLockGuard l(world->worldLock);
					world->PickObject(pick);
				}
				if (!pick.rayOutput.HasHit() || !pick.rayOutput.rootCollidable) break;
				const auto layer = pick.rayOutput.rootCollidable->GetCollisionLayer();
				const bool body = layer == RE::COL_LAYER::kBiped || layer == RE::COL_LAYER::kBipedNoCC || layer == RE::COL_LAYER::kDeadBip ||
				                  layer == RE::COL_LAYER::kCharController || layer == RE::COL_LAYER::kWeapon || layer == RE::COL_LAYER::kProjectile ||
				                  layer >= RE::COL_LAYER::kUnused1;  // layers other mods add, such as Precision's blades and bodies (56)
				if (!body) {
					a_layer = layer;
					blocked = true;
					break;
				}
				at += pick.rayOutput.hitFraction * (len - at) + 22.0f;  // through the body and on
			}
			if (!blocked) return true;
		}
		return false;
	}

	// Ray against what nobody walks through: rock, ground, walls, trees. People and loose things do not count. a_frac as in ProbeRay.
	inline bool WallRay(RE::Actor* a_for, const RE::NiPoint3& a_from, const RE::NiPoint3& a_to, float& a_frac)
	{
		a_frac = 1.0f;
		auto* cell = a_for ? a_for->GetParentCell() : nullptr;
		auto* world = cell ? cell->GetbhkWorld() : nullptr;
		auto* ctrl = a_for ? a_for->GetCharController() : nullptr;
		const float len = a_from.GetDistance(a_to);
		if (!world || !ctrl || len < 1.0f) return false;
		const float k = RE::bhkWorld::GetWorldScale();
		const auto  dir = (a_to - a_from) / len;
		float       at = 0.0f;
		for (int i = 0; i < 6 && at < len; ++i) {
			const auto      a = a_from + dir * at;
			RE::bhkPickData pick;
			pick.rayInput.from = RE::hkVector4(a.x * k, a.y * k, a.z * k, 0.0f);
			pick.rayInput.to = RE::hkVector4(a_to.x * k, a_to.y * k, a_to.z * k, 0.0f);
			ctrl->GetCollisionFilterInfo(pick.rayInput.filterInfo);
			{
				RE::BSReadLockGuard l(world->worldLock);
				world->PickObject(pick);
			}
			if (!pick.rayOutput.HasHit() || !pick.rayOutput.rootCollidable) return false;
			at += pick.rayOutput.hitFraction * (len - at);
			using L = RE::COL_LAYER;
			const auto layer = pick.rayOutput.rootCollidable->GetCollisionLayer();
			if (layer == L::kStatic || layer == L::kAnimStatic || layer == L::kTransparent || layer == L::kTrees || layer == L::kTerrain || layer == L::kGround ||
			    layer == L::kProps || layer == L::kInvisibleWall || layer == L::kTransparentSmall || layer == L::kTransparentSmallAnim || layer == L::kStairHelper || layer == L::kCollisionBox) {
				a_frac = std::clamp(at / len, 0.0f, 1.0f);
				return true;
			}
			at += 22.0f;
		}
		return false;
	}

	// Can this actor walk straight towards the target, up to a_stop units before it? Follows the ground step by step: no wall at the knee or
	// the chest, no step higher than a leg, no drop deeper than somebody would take in a charge.
	inline bool WayClear(RE::Actor* a_who, RE::Actor* a_to, float a_stop)
	{
		if (!a_who || !a_to) return true;
		const auto  from = a_who->GetPosition(), to = a_to->GetPosition();
		const float flat = std::hypot(to.x - from.x, to.y - from.y), go = std::min(flat - a_stop, 640.0f);
		if (go < 25.0f) return true;
		const float ux = (to.x - from.x) / flat, uy = (to.y - from.y) / flat, step = go / std::ceil(go / 40.0f);
		RE::NiPoint3 at = from;
		for (float d = step; d < go + 1.0f; d += step) {
			RE::NiPoint3 next{ from.x + ux * d, from.y + uy * d, at.z };
			float        f = 1.0f;
			if (!WallRay(a_who, { next.x, next.y, at.z + 55.0f }, { next.x, next.y, at.z - 100.0f }, f)) return false;
			next.z = at.z + 55.0f - 155.0f * f;
			if (next.z - at.z > 48.0f) return false;
			for (const float h : { 45.0f, 95.0f }) {
				if (WallRay(a_who, { at.x, at.y, at.z + h }, { next.x, next.y, next.z + h }, f)) return false;
			}
			at = next;
		}
		return std::abs(at.z - to.z) < 110.0f;
	}

	// Where a body stands after this little step, following the ground. False: a wall, a step higher than a foot, an edge, or nothing underneath.
	inline bool StepAlong(RE::Actor* a_who, float a_dx, float a_dy, RE::NiPoint3& a_out)
	{
		const auto  at = a_who->GetPosition();
		const float len = std::hypot(a_dx, a_dy);
		if (len < 0.01f) return false;
		const float  ux = a_dx / len, uy = a_dy / len;
		RE::NiPoint3 to{ at.x + a_dx, at.y + a_dy, at.z };
		float        here = 1.0f, there = 1.0f, f = 1.0f;
		if (!WallRay(a_who, { at.x, at.y, at.z + 50.0f }, { at.x, at.y, at.z - 40.0f }, here)) return false;
		if (!WallRay(a_who, { to.x, to.y, at.z + 50.0f }, { to.x, to.y, at.z - 40.0f }, there)) return false;
		const float rise = (here - there) * 90.0f;  // the difference, so that however the body stands on the ground, it does not jump
		if (rise > std::max(20.0f, 1.2f * len) || rise < -30.0f) return false;
		for (const float h : { 45.0f, 95.0f }) {
			if (WallRay(a_who, { at.x, at.y, at.z + h }, { to.x + ux * 22.0f, to.y + uy * 22.0f, at.z + h + rise }, f)) return false;
		}
		to.z += rise;
		a_out = to;
		return true;
	}

	// An edge this actor could step off to get down to the target: free air in front, ground below that is nearer to the target's height.
	// a_yaw: which way, a_edge: how far to the edge.
	inline bool FindWayDown(RE::Actor* a_who, RE::Actor* a_to, float& a_yaw, float& a_edge)
	{
		const auto from = a_who->GetPosition(), to = a_to->GetPosition();
		const float above = from.z - to.z, ahead = std::atan2(to.x - from.x, to.y - from.y);
		if (above < 35.0f || above > 400.0f) return false;
		for (const float off : { 0.0f, 0.5f, -0.5f, 1.0f, -1.0f }) {
			const float yaw = ahead + off, ux = std::sin(yaw), uy = std::cos(yaw);
			float       z = from.z, f = 1.0f;
			for (float d = 25.0f; d <= 200.0f; d += 25.0f) {
				const RE::NiPoint3 p{ from.x + ux * d, from.y + uy * d, z };
				if (WallRay(a_who, { p.x - ux * 25.0f, p.y - uy * 25.0f, z + 45.0f }, { p.x + ux * 20.0f, p.y + uy * 20.0f, z + 45.0f }, f)) break;
				if (WallRay(a_who, { p.x, p.y, z + 40.0f }, { p.x, p.y, z - 40.0f }, f)) {
					z += 40.0f - 80.0f * f;
					continue;
				}
				// The edge. Where do the feet come down, a step further out?
				const RE::NiPoint3 out{ p.x + ux * 45.0f, p.y + uy * 45.0f, z };
				if (WallRay(a_who, { p.x, p.y, z + 45.0f }, { out.x, out.y, z + 45.0f }, f)) break;
				if (!WallRay(a_who, { out.x, out.y, z + 20.0f }, { out.x, out.y, z - 440.0f }, f)) break;
				const float land = z + 20.0f - 460.0f * f;
				if (std::abs(land - to.z) > std::min(100.0f, above - 25.0f) || std::hypot(out.x - to.x, out.y - to.y) < 45.0f) break;
				a_yaw = yaw;
				a_edge = d;
				return true;
			}
		}
		return false;
	}

	// Height of an actor's feet above whatever is below, at most a_max
	inline float HeightAboveGround(RE::Actor* a_actor, float a_max)
	{
		const auto p = a_actor->GetPosition();
		float      f = 1.0f;
		if (!ProbeRay(a_actor, { p.x, p.y, p.z + 25.0f }, { p.x, p.y, p.z - a_max }, f)) return a_max;
		return std::max(0.0f, f * (a_max + 25.0f) - 25.0f);
	}
}
