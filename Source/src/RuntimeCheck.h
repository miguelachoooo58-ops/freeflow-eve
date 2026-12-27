#pragma once

#include <Windows.h>

#include <vector>

// The locks of the C++ library changed with 14.40: a DLL built since then crashes at its first lock if the player's Visual C++ runtime is older.
// Nothing in here may lock, log or need CommonLib, because it has to run before all of that.
namespace TPC::RuntimeCheck
{
	struct Version
	{
		unsigned major = 0, minor = 0, build = 0;
	};

	inline constexpr unsigned kMajor = 14, kMinor = 40;

	constexpr bool TooOld(const Version& v) { return v.major != 0 && (v.major < kMajor || (v.major == kMajor && v.minor < kMinor)); }

	// All zero: could not be read. That is no reason to stay off.
	inline Version OfFile(const wchar_t* a_path)
	{
		DWORD       ignored = 0;
		const DWORD size = ::GetFileVersionInfoSizeW(a_path, &ignored);
		if (!size) return {};
		std::vector<unsigned char> data(size);
		VS_FIXEDFILEINFO*          info = nullptr;
		UINT                       n = 0;
		if (!::GetFileVersionInfoW(a_path, 0, size, data.data()) || !::VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &n) || !info || n < sizeof(VS_FIXEDFILEINFO)) return {};
		return { HIWORD(info->dwFileVersionMS), LOWORD(info->dwFileVersionMS), HIWORD(info->dwFileVersionLS) };
	}

	// The one this process really uses: it may come from the game's folder instead of Windows
	inline Version Loaded()
	{
		const auto mod = ::GetModuleHandleW(L"msvcp140.dll");
		if (!mod) return {};
		std::vector<wchar_t> path(32768, L'\0');
		const DWORD          n = ::GetModuleFileNameW(mod, path.data(), static_cast<DWORD>(path.size()));
		return n && n < path.size() ? OfFile(path.data()) : Version{};
	}
}
