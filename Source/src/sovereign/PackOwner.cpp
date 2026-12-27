#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <psapi.h>

#include "sovereign/PackOwner.h"

#include <fstream>
#include <memory>
#include <unordered_map>

namespace TPC::Import
{
	namespace fs = std::filesystem;

	namespace
	{
		std::wstring Lower(std::wstring s)
		{
			for (auto& c : s) c = c == L'/' ? L'\\' : c >= L'A' && c <= L'Z' ? static_cast<wchar_t>(c + 32) : c;
			return s;
		}
		std::string Utf8(const std::wstring& s)
		{
			const auto u = fs::path(s).u8string();
			return { reinterpret_cast<const char*>(u.data()), u.size() };
		}

		// Mod Organizer shows the files of all mods in one Data folder. A mapped file still knows where it really lies.
		std::wstring RealPath(const fs::path& a_file)
		{
			std::wstring out;
			const HANDLE f = ::CreateFileW(a_file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
			if (f == INVALID_HANDLE_VALUE) return out;
			if (const HANDLE m = ::CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 1, nullptr)) {
				if (void* v = ::MapViewOfFile(m, FILE_MAP_READ, 0, 0, 1)) {
					wchar_t    buf[2048];
					const auto n = ::K32GetMappedFileNameW(::GetCurrentProcess(), v, buf, 2048);
					out.assign(buf, n);
					::UnmapViewOfFile(v);
				}
				::CloseHandle(m);
			}
			::CloseHandle(f);
			return out;
		}

		// "Attack - MCO-DXP-70535-1-6-0-6-1675283940": Vortex adds the numbers of the download page
		std::string WithoutNumbers(std::string s)
		{
			std::size_t end = s.size();
			int         groups = 0;
			for (;;) {
				const auto at = s.rfind('-', end ? end - 1 : 0);
				if (at == std::string::npos || at == 0 || at + 1 == end || s.substr(at + 1, end - at - 1).find_first_not_of("0123456789") != std::string::npos) break;
				end = at;
				++groups;
			}
			if (groups >= 2) s.resize(end);
			return s;
		}

		// vortex.deployment.json: [{ "relPath": "meshes\\...", "source": "name of the mod", ... }]. Read piece by piece, it can be tens of megabytes.
		std::unordered_map<std::wstring, std::string> VortexFiles(const fs::path& a_data)
		{
			std::unordered_map<std::wstring, std::string> out;
			std::ifstream                                 is(a_data / L"vortex.deployment.json", std::ios::binary);
			if (!is.is_open()) return out;
			const std::string s((std::istreambuf_iterator<char>(is)), {});
			const auto        value = [&](const char* a_key, std::size_t a_from, std::size_t a_to) {
				std::string v;
				auto        i = s.find(a_key, a_from);
				if (i == std::string::npos || i >= a_to) return v;
				i = s.find('"', s.find(':', i));
				if (i == std::string::npos) return v;
				for (++i; i < s.size() && s[i] != '"'; ++i) {
					if (s[i] == '\\' && i + 1 < s.size()) ++i;
					v += s[i];
				}
				return v;
			};
			for (auto i = s.find("\"relPath\""); i != std::string::npos;) {
				const auto next = s.find("\"relPath\"", i + 9), end = next == std::string::npos ? s.size() : next;
				const auto rel = value("\"relPath\"", i, end), mod = value("\"source\"", i, end);
				const auto wide = Lower(fs::path(std::u8string(rel.begin(), rel.end())).wstring());
				if (wide.starts_with(L"meshes\\actors\\character\\animations\\") && !mod.empty()) out[wide] = WithoutNumbers(mod);
				i = next;
			}
			return out;
		}
	}

	std::function<std::string(const fs::path&)> OwnerLookup(const fs::path& a_data)
	{
		const auto vortex = std::make_shared<const std::unordered_map<std::wstring, std::string>>(VortexFiles(a_data));
		return [vortex, data = a_data](const fs::path& a_file) -> std::string {
			if (!vortex->empty()) {
				const auto it = vortex->find(Lower(a_file.lexically_relative(data).wstring()));
				if (it != vortex->end()) return it->second;
			}
			const auto real = RealPath(a_file), low = Lower(real);
			const auto at = low.find(L"\\meshes\\actors\\character\\animations\\");
			if (at == std::wstring::npos || at == 0) return {};
			const auto from = low.rfind(L'\\', at - 1);
			if (from == std::wstring::npos) return {};
			const auto name = real.substr(from + 1, at - from - 1);
			return Lower(name) == L"data" ? std::string{} : Utf8(name);
		};
	}
}
