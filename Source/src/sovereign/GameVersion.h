#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

// Which versions of the game this mod runs on, and whether the places it hooks look the way they should. If not, nothing at all is installed.
namespace TPC::Sovereign::GameVersion
{
	bool               Supported();  // once, after the settings are read and before the first hook. False: install nothing
	const std::string& WhyOff();     // for the menu and the message in the game; empty while everything is fine
	std::string        Name();

	// A five byte call to the start of a function (or to another mod's code), ours to redirect
	bool CallLooksRight(std::uintptr_t a_site);
	// Is this the table of functions of that class? The compiler wrote the name next to it. Nothing is hooked in a table that says otherwise.
	bool IsClass(const REL::VariantID& a_table, std::string_view a_class);
	std::uintptr_t MeleeCheck();                // where the game asks whom a blow of its own hits
	std::uintptr_t ObjectCheck();               // and, if there was nobody, what else
	std::size_t InputSlot(std::size_t a_slot);  // 1.7.99 put two new functions in front of PlayerInputHandler's own
}
