#include "sovereign/GameVersion.h"
#include "Config.h"

#include <Windows.h>

namespace TPC::Sovereign::GameVersion
{
	namespace
	{
		std::string g_whyOff;

		bool Code(std::uintptr_t a_address)
		{
			MEMORY_BASIC_INFORMATION m{};
			return a_address && ::VirtualQuery(reinterpret_cast<const void*>(a_address), &m, sizeof(m)) && m.State == MEM_COMMIT &&
			       (m.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY));
		}

		bool CallAt(const char* a_what, std::uintptr_t a_site)
		{
			if (CallLooksRight(a_site)) return true;
			std::string found;
			if (Code(a_site)) {
				for (int i = 0; i < 8; ++i) found += std::format("{:02X} ", reinterpret_cast<const std::uint8_t*>(a_site)[i]);
			}
			logger::error("GameVersion: {} looks different in this version of the game (at {:X}: {})", a_what, a_site - REL::Module::get().base(), found.empty() ? "no code" : found);
			return false;
		}

		bool SlotOf(const char* a_what, const REL::VariantID& a_table, std::string_view a_class, std::size_t a_slot)
		{
			const auto table = a_table.address();
			if (IsClass(a_table, a_class) && Code(*reinterpret_cast<const std::uintptr_t*>(table + 8 * a_slot))) return true;
			logger::error("GameVersion: {} (function {:X}) looks different in this version of the game", a_what, a_slot);
			return false;
		}

		bool PlacesLookRight()
		{
			bool ok = true;
			if (REL::Module::IsAE()) {
				ok &= CallAt("the pose update", REL::ID(63566).address() + 0x26);
				ok &= CallAt("the second pose update", REL::ID(63568).address() + 0x33C);
			} else {
				ok &= CallAt("the pose update", REL::ID(62625).address() + 0x26);
			}
			ok &= CallAt("the game's melee hit check", MeleeCheck());
			ok &= SlotOf("the player's update", RE::VTABLE_PlayerCharacter[0], "PlayerCharacter", 0xAD);
			ok &= SlotOf("an actor's death", RE::VTABLE_Character[0], "Character", 0x10E);
			ok &= SlotOf("an actor's animation events", RE::VTABLE_Character[3], "Character", 0x01);
			ok &= SlotOf("the player's animation events", RE::VTABLE_PlayerCharacter[3], "PlayerCharacter", 0x01);
			ok &= SlotOf("the movement stick", RE::VTABLE_MovementHandler[0], "MovementHandler", InputSlot(2));
			ok &= SlotOf("the movement keys", RE::VTABLE_MovementHandler[0], "MovementHandler", InputSlot(4));
			ok &= SlotOf("the attack button", RE::VTABLE_AttackBlockHandler[0], "AttackBlockHandler", InputSlot(4));
			ok &= SlotOf("the sprint button", RE::VTABLE_SprintHandler[0], "SprintHandler", InputSlot(4));
			ok &= SlotOf("the third-person camera", RE::VTABLE_ThirdPersonState[0], "ThirdPersonState", 0x03);
			ok &= SlotOf("looking around", RE::VTABLE_ThirdPersonState[0], "ThirdPersonState", 0x0F);
			ok &= SlotOf("the free camera", RE::VTABLE_ThirdPersonState[0], "ThirdPersonState", 0x0D);
			ok &= SlotOf("the player's body", RE::VTABLE_bhkCharProxyController[1], "bhkCharProxyController", 0x07);
			ok &= SlotOf("other bodies", RE::VTABLE_bhkCharRigidBodyController[0], "bhkCharRigidBodyController", 0x07);
			ok &= SlotOf("arrows", RE::VTABLE_ArrowProjectile[0], "ArrowProjectile", 0xAB) && SlotOf("what arrows hit", RE::VTABLE_ArrowProjectile[0], "ArrowProjectile", 0xBE);
			ok &= SlotOf("missiles", RE::VTABLE_MissileProjectile[0], "MissileProjectile", 0xAB) && SlotOf("what missiles hit", RE::VTABLE_MissileProjectile[0], "MissileProjectile", 0xBE);
			ok &= SlotOf("beams", RE::VTABLE_BeamProjectile[0], "BeamProjectile", 0xAB) && SlotOf("what beams hit", RE::VTABLE_BeamProjectile[0], "BeamProjectile", 0xB7);
			ok &= SlotOf("flames", RE::VTABLE_FlameProjectile[0], "FlameProjectile", 0xAB) && SlotOf("what flames hit", RE::VTABLE_FlameProjectile[0], "FlameProjectile", 0xB7);
			ok &= SlotOf("cones", RE::VTABLE_ConeProjectile[0], "ConeProjectile", 0xAB) && SlotOf("what cones hit", RE::VTABLE_ConeProjectile[0], "ConeProjectile", 0xB7);
			ok &= SlotOf("the pace of an actor's animations", RE::VTABLE_Character[0], "Character", 0x7D);
			ok &= SlotOf("how a body is moved", RE::VTABLE_Character[0], "Character", 0xAF);
			return ok;
		}
	}

	const std::string& WhyOff() { return g_whyOff; }
	std::string        Name() { return REL::Module::get().version().string("."); }

	bool CallLooksRight(std::uintptr_t a_site)
	{
		if (!Code(a_site) || !Code(a_site + 4) || *reinterpret_cast<const std::uint8_t*>(a_site) != 0xE8) return false;
		std::int32_t rel = 0;
		std::memcpy(&rel, reinterpret_cast<const void*>(a_site + 1), 4);
		const auto target = a_site + 5 + static_cast<std::intptr_t>(rel);
		if (!Code(target)) return false;
		// Small functions are not in the game's list of functions. Whatever is in it has to be called at its start.
		DWORD64     base = 0;
		const auto* f = ::RtlLookupFunctionEntry(target, &base, nullptr);
		return !f || base + f->BeginAddress == target;
	}

	bool IsClass(const REL::VariantID& a_table, std::string_view a_class)
	{
		const auto base = REL::Module::get().base();
		const auto size = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew)->OptionalHeader.SizeOfImage;
		const auto in = [&](std::uintptr_t a, std::size_t a_room) { return a >= base && a + a_room <= base + size; };
		const auto word = [](std::uintptr_t a) { return static_cast<std::uintptr_t>(*reinterpret_cast<const std::uint32_t*>(a)); };
		const auto table = a_table.address();
		if (!in(table, 16) || !in(table - 8, 8)) return false;
		const auto locator = *reinterpret_cast<const std::uintptr_t*>(table - 8);
		if (!in(locator, 24)) return false;
		const auto name = base + word(locator + 12) + 16;
		if (!in(name, a_class.size() + 7)) return false;
		const std::string_view n(reinterpret_cast<const char*>(name), a_class.size() + 6);  // .?AV or .?AU, the name, @@
		return n.starts_with(".?A") && n.substr(4, a_class.size()) == a_class && n.ends_with("@@");
	}

	std::uintptr_t     MeleeCheck() { return RELOCATION_ID(37650, 38603).address() + REL::Relocate(0x2C1, 0x2CA); }  // the call Precision hooks too
	std::uintptr_t     ObjectCheck() { return RELOCATION_ID(37650, 38603).address() + REL::Relocate(0x2DD, 0x2E6); }
	std::size_t        InputSlot(std::size_t a_slot) { return REL::VersionShift(a_slot, 2, SKSE::RUNTIME_SSE_1_7_99); }

	bool Supported()
	{
		const auto v = REL::Module::get().version();
		const bool played = v == SKSE::RUNTIME_SSE_1_6_1170;
		const bool expected = v == SKSE::RUNTIME_SSE_1_5_97 || (v >= SKSE::RUNTIME_SSE_1_6_317 && v <= SKSE::RUNTIME_SSE_1_6_1179) || (v >= SKSE::RUNTIME_SSE_1_7_99 && v <= SKSE::RUNTIME_SSE_LATEST);
		if (!played && !expected) {
			if (!GetSettings().allowUnverifiedGameVersion) {
				g_whyOff = "it does not know Skyrim " + Name();
				logger::error("GameVersion: Skyrim {} is not supported, so nothing is installed. bAllowUnverifiedGameVersion=1 under [General] in the INI tries it anyway", Name());
				return false;
			}
			logger::warn("GameVersion: Skyrim {} is not supported; trying anyway, as the INI says", Name());
		}
		if (!PlacesLookRight()) {
			g_whyOff = "a check failed on Skyrim " + Name() + " (see the log)";
			return false;
		}
		logger::info("GameVersion: Skyrim {}, {}", Name(), played ? "the version this mod was made on" : "all places look as they should");
		return true;
	}
}
