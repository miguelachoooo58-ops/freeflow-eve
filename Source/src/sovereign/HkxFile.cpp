#include "sovereign/HkxFile.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <unordered_map>

namespace TPC::Import
{
	namespace
	{
		using Bytes = std::vector<std::uint8_t>;

		template <class T>
		T At(const Bytes& b, std::size_t o)
		{
			if (o > b.size() || b.size() - o < sizeof(T)) throw std::runtime_error("file ends too early");
			T v;
			std::memcpy(&v, b.data() + o, sizeof(T));
			return v;
		}

		std::string Text(const Bytes& b, std::size_t o)
		{
			std::string s;
			for (; At<char>(b, o); ++o) s.push_back(static_cast<char>(b[o]));
			return s;
		}

		struct Packfile
		{
			const Bytes&                                          b;
			std::unordered_map<std::uint32_t, std::uint32_t>      fix;
			std::vector<std::pair<std::string, std::uint32_t>>    objects;

			explicit Packfile(const Bytes& a_bytes) : b(a_bytes)
			{
				static constexpr std::uint8_t kMagic[8] = { 0x57, 0xe0, 0xe0, 0x57, 0x10, 0xc0, 0xc0, 0x10 };
				if (b.size() < 64 || std::memcmp(b.data(), kMagic, 8) != 0) throw std::runtime_error("not a Havok file");
				if (b[16] != 8) throw std::runtime_error("made for the old 32 bit Skyrim");
				const auto n = At<std::int32_t>(b, 20);
				if (n < 1 || n > 16) throw std::runtime_error("damaged header");
				struct Section { std::uint32_t start, loc, glob, virt, exp; };
				std::vector<Section> S;
				for (std::int32_t i = 0; i < n; ++i) {
					const std::size_t o = 64 + 48 * static_cast<std::size_t>(i) + 20;
					S.push_back({ At<std::uint32_t>(b, o), At<std::uint32_t>(b, o + 4), At<std::uint32_t>(b, o + 8), At<std::uint32_t>(b, o + 12), At<std::uint32_t>(b, o + 16) });
				}
				const auto base = [&](std::int32_t i) {
					if (i < 0 || i >= n) throw std::runtime_error("damaged header");
					return S[static_cast<std::size_t>(i)].start;
				};
				for (const auto& s : S) {
					for (std::size_t q = std::size_t{ s.start } + s.loc; q + 8 <= std::size_t{ s.start } + s.glob; q += 8) {
						if (const auto a = At<std::int32_t>(b, q); a != -1) fix[s.start + a] = s.start + At<std::int32_t>(b, q + 4);
					}
					for (std::size_t q = std::size_t{ s.start } + s.glob; q + 12 <= std::size_t{ s.start } + s.virt; q += 12) {
						if (const auto a = At<std::int32_t>(b, q); a != -1) fix[s.start + a] = base(At<std::int32_t>(b, q + 4)) + At<std::int32_t>(b, q + 8);
					}
					for (std::size_t q = std::size_t{ s.start } + s.virt; q + 12 <= std::size_t{ s.start } + s.exp; q += 12) {
						if (const auto a = At<std::int32_t>(b, q); a != -1) objects.emplace_back(Text(b, std::size_t{ base(At<std::int32_t>(b, q + 4)) } + At<std::int32_t>(b, q + 8)), s.start + a);
					}
				}
			}

			std::pair<std::uint32_t, int> Array(std::uint32_t o) const
			{
				const int n = At<std::int32_t>(b, std::size_t{ o } + 8);
				if (n < 0 || n > 50'000'000) throw std::runtime_error("damaged array");
				const auto it = fix.find(o);
				if (it == fix.end() && n > 0) throw std::runtime_error("damaged array");
				return { it == fix.end() ? 0 : it->second, n };
			}

			std::string String(std::uint32_t o) const
			{
				const auto it = fix.find(o);
				return it == fix.end() ? std::string{} : Text(b, it->second);
			}
		};

		using Quat = std::array<double, 4>;

		Quat Insert(const std::array<double, 3>& v, int a_at, double r)
		{
			Quat q{};
			for (int i = 0, k = 0; i < 4; ++i) q[i] = i == a_at ? r : v[k++];
			return q;
		}

		Quat Quat40(const Bytes& d, std::size_t o)
		{
			At<std::array<std::uint8_t, 5>>(d, o);
			std::uint64_t v = 0;
			for (int i = 0; i < 5; ++i) v |= static_cast<std::uint64_t>(d[o + i]) << (8 * i);
			std::array<double, 3> c;
			for (int i = 0; i < 3; ++i) c[i] = (static_cast<double>((v >> (12 * i)) & 0xFFF) - 2047.0) * 0.000345436;
			const double r = std::sqrt(std::max(0.0, 1.0 - (c[0] * c[0] + c[1] * c[1] + c[2] * c[2])));
			return Insert(c, static_cast<int>((v >> 36) & 3), (v >> 38) & 1 ? -r : r);
		}

		Quat Quat48(const Bytes& d, std::size_t o)
		{
			const auto            w = At<std::array<std::uint16_t, 3>>(d, o);
			const int             at = ((w[1] >> 14) & 2) | ((w[0] >> 15) & 1);
			std::array<double, 3> c;
			for (int i = 0; i < 3; ++i) c[i] = (static_cast<double>(w[i] & 0x7FFF) - 16383.0) * 0.000043161;
			const double r = std::sqrt(std::max(0.0, 1.0 - (c[0] * c[0] + c[1] * c[1] + c[2] * c[2])));
			return Insert(c, at, w[2] >> 15 ? -r : r);
		}

		Quat Quat128(const Bytes& d, std::size_t o)
		{
			const auto f = At<std::array<float, 4>>(d, o);
			return { f[0], f[1], f[2], f[3] };
		}

		// De Boor basis weights: the first control point and up to deg + 1 weights
		int Basis(const std::uint8_t* knots, int deg, int ncp, double t, double (&N)[16])
		{
			int span = deg;
			while (span < ncp - 1 && t >= knots[span + 1]) ++span;
			N[0] = 1.0;
			for (int i = 1; i <= deg; ++i) {
				double M[16]{};
				for (int j = 0; j < i; ++j) {
					const double lo = knots[span - i + 1 + j], hi = knots[span + 1 + j], a = hi > lo ? (t - lo) / (hi - lo) : 0.0;
					M[j] += N[j] * (1 - a);
					M[j + 1] += N[j] * a;
				}
				std::copy(M, M + i + 1, N);
			}
			return span - deg;
		}

		void Annotations(const Packfile& p, std::uint32_t o, HkxAnimation& out)
		{
			const auto [aa, an] = p.Array(o + 40);
			for (int i = 0; i < an; ++i) {
				const auto [e, en] = p.Array(aa + 24 * i + 8);
				for (int k = 0; k < en; ++k) {
					out.annotations.emplace_back(std::nearbyint(static_cast<double>(At<float>(p.b, std::size_t{ e } + 16 * k)) * 1e4) / 1e4, p.String(e + 16 * k + 8));
				}
			}
		}

		void Size(HkxAnimation& a, double a_duration, int a_frames, int a_tracks)
		{
			if (a_frames < 1 || a_tracks < 1 || a_frames > 40'000 || a_tracks > 2'000 || static_cast<std::int64_t>(a_frames) * a_tracks > 8'000'000 || !std::isfinite(a_duration) || a_duration < 0 || a_duration > 600) {
				throw std::runtime_error("impossible size");
			}
			a.duration = a_duration;
			a.frames = a_frames;
			a.tracks = a_tracks;
			const auto n = static_cast<std::size_t>(a_frames) * a_tracks;
			a.t.assign(n, { 0, 0, 0 });
			a.q.assign(n, { 0, 0, 0, 1 });
			a.s.assign(n, { 1, 1, 1 });
		}

		HkxAnimation Uncompressed(const Packfile& p, std::uint32_t o)
		{
			HkxAnimation out;
			const auto [a, n] = p.Array(o + 56);
			const int tracks = At<std::int32_t>(p.b, std::size_t{ o } + 24);
			Size(out, At<float>(p.b, std::size_t{ o } + 20), tracks > 0 ? n / tracks : 0, tracks);
			for (std::size_t i = 0; i < out.t.size(); ++i) {
				const auto x = At<std::array<float, 12>>(p.b, a + 48 * i);
				out.t[i] = { x[0], x[1], x[2] };
				out.q[i] = { x[4], x[5], x[6], x[7] };
				out.s[i] = { x[8], x[9], x[10] };
			}
			Annotations(p, o, out);
			return out;
		}
	}

	std::vector<std::uint8_t> ReadBytes(const std::filesystem::path& a_file)
	{
		std::ifstream is(a_file, std::ios::binary | std::ios::ate);
		if (!is.is_open()) return {};
		const auto n = static_cast<std::int64_t>(is.tellg());
		if (n <= 0 || n > 256'000'000) return {};
		std::vector<std::uint8_t> b(static_cast<std::size_t>(n));
		is.seekg(0);
		if (!is.read(reinterpret_cast<char*>(b.data()), n)) return {};
		return b;
	}

	HkxSkeleton ReadSkeleton(const std::vector<std::uint8_t>& a_bytes)
	{
		const Packfile p(a_bytes);
		HkxSkeleton    best;
		std::string    wrong;
		// There are several in one file. One that makes no sense, such as a ragdoll's made by an old tool, must not take the good one with it.
		for (const auto& [name, o] : p.objects) {
			if (name != "hkaSkeleton") continue;
			try {
				const auto [pa, pn] = p.Array(o + 24);
				const auto [ba, bn] = p.Array(o + 40);
				const auto [ra, rn] = p.Array(o + 56);
				if (bn < 1 || bn > 1000 || pn < bn || rn < bn) {  // more than needed does no harm
					throw std::runtime_error("damaged skeleton: " + std::to_string(bn) + " bones, " + std::to_string(pn) + " parents, " + std::to_string(rn) + " poses");
				}
				if (static_cast<std::size_t>(bn) <= best.bones.size()) continue;
				HkxSkeleton s;
				for (int i = 0; i < bn; ++i) {
					s.bones.push_back(p.String(ba + 16 * i));
					s.parents.push_back(At<std::int16_t>(p.b, std::size_t{ pa } + 2 * i));
					if (s.parents.back() >= bn) throw std::runtime_error("damaged skeleton: a parent that is not there");
					const auto x = At<std::array<float, 12>>(p.b, std::size_t{ ra } + 48 * i);
					s.pose.emplace_back();
					std::copy(x.begin(), x.end(), s.pose.back().begin());
				}
				best = std::move(s);
			} catch (const std::exception& e) {
				if (wrong.empty()) wrong = e.what();
			}
		}
		if (best.bones.empty()) throw std::runtime_error(wrong.empty() ? "no skeleton in it" : wrong);
		return best;
	}

	HkxAnimation ReadHkx(const std::vector<std::uint8_t>& a_bytes)
	{
		const Packfile p(a_bytes);
		std::uint32_t  o = 0;
		for (const auto& [name, at] : p.objects) {
			if (name == "hkaSplineCompressedAnimation" && !o) o = at;
		}
		if (!o) {
			for (const auto& [name, at] : p.objects) {
				if (name == "hkaInterleavedUncompressedAnimation") return Uncompressed(p, at);
			}
			throw std::runtime_error("no animation in it");
		}
		const auto&       b = p.b;
		const std::size_t O = o;
		HkxAnimation      out;
		const int         nfr = At<std::int32_t>(b, O + 56), nbl = At<std::int32_t>(b, O + 60), maxf = At<std::int32_t>(b, O + 64), maskq = At<std::int32_t>(b, O + 68);
		Size(out, At<float>(b, O + 20), nfr, At<std::int32_t>(b, O + 24));
		if (nbl < 1 || nbl > nfr + 1 || maxf < 2 || maxf > 4096 || maskq < 0) throw std::runtime_error("damaged animation");
		const auto [bo, bn] = p.Array(o + 88);
		const auto [da, dn] = p.Array(o + 152);
		if (bn < nbl || std::size_t{ da } + dn > b.size()) throw std::runtime_error("damaged animation");
		const Bytes d(b.begin() + da, b.begin() + da + dn);
		const int   ntr = out.tracks;

		struct Spline
		{
			int                       n{ 0 }, deg{ 0 };
			std::vector<std::uint8_t> knots;
		};
		const auto spline = [&](std::size_t& q) {
			Spline s;
			s.n = At<std::uint16_t>(d, q);
			s.deg = At<std::uint8_t>(d, q + 2);
			const auto count = static_cast<std::size_t>(s.n) + s.deg + 2;
			if (s.deg > 8 || s.n < s.deg || q + 3 + count > d.size()) throw std::runtime_error("damaged curve");
			s.knots.assign(d.begin() + static_cast<std::ptrdiff_t>(q) + 3, d.begin() + static_cast<std::ptrdiff_t>(q + 3 + count));
			q += 3 + count;
			return s;
		};

		std::vector<Quat>                  cq;
		std::vector<std::array<double, 3>> cp;
		for (int bi = 0; bi < nbl; ++bi) {
			const std::size_t base = At<std::uint32_t>(b, std::size_t{ bo } + 4 * bi);
			const int         f0 = bi * (maxf - 1), f1 = std::min(nfr, f0 + maxf);
			std::size_t       q = base + maskq;
			const auto        align = [&](std::size_t x, std::size_t a) { return base + ((x - base + a - 1) / a) * a; };
			for (int tr = 0; tr < ntr; ++tr) {
				const auto m = At<std::array<std::uint8_t, 4>>(d, base + 4 * static_cast<std::size_t>(tr));
				const auto vec = [&](std::vector<std::array<double, 3>>& dst, std::uint8_t mask, int quant, double none) {
					const bool dyn = (mask & 0x70) != 0;
					Spline     s;
					if (dyn) {
						s = spline(q);
						q = align(q, 4);
					}
					double lo[3]{}, hi[3]{};
					for (int i = 0; i < 3; ++i) {
						if (mask >> (4 + i) & 1) {
							lo[i] = At<float>(d, q);
							hi[i] = At<float>(d, q + 4);
							q += 8;
						} else {
							double v = none;
							if (mask >> i & 1) {
								v = At<float>(d, q);
								q += 4;
							}
							for (int f = f0; f < f1; ++f) dst[static_cast<std::size_t>(f) * ntr + tr][i] = v;
						}
					}
					if (dyn) {
						cp.assign(static_cast<std::size_t>(s.n) + 1, { 0, 0, 0 });
						for (auto& c : cp) {
							for (int i = 0; i < 3; ++i) {
								if (!(mask >> (4 + i) & 1)) continue;
								const double raw = quant == 1 ? At<std::uint16_t>(d, q) / 65535.0 : At<std::uint8_t>(d, q) / 255.0;
								q += quant == 1 ? 2 : 1;
								c[i] = lo[i] + (hi[i] - lo[i]) * raw;
							}
						}
						for (int f = f0; f < f1; ++f) {
							double    N[16];
							const int at = Basis(s.knots.data(), s.deg, s.n + 1, f - f0, N);
							for (int i = 0; i < 3; ++i) {
								if (!(mask >> (4 + i) & 1)) continue;
								double v = 0;
								for (int j = 0; j <= s.deg; ++j) v += N[j] * cp[static_cast<std::size_t>(at + j)][i];
								dst[static_cast<std::size_t>(f) * ntr + tr][i] = v;
							}
						}
					}
					q = align(q, 4);
				};
				vec(out.t, m[1], m[0] & 3, 0.0);

				const int quant = (m[0] >> 2) & 15;
				if (quant != 1 && quant != 2 && quant != 5) throw std::runtime_error("unknown rotation format");
				const auto        read = quant == 1 ? Quat40 : quant == 2 ? Quat48 : Quat128;
				const std::size_t size = quant == 1 ? 5 : quant == 2 ? 6 : 16, al = quant == 1 ? 1 : quant == 2 ? 2 : 4;
				if (m[2] & 0xF0) {
					const auto s = spline(q);
					q = align(q, al);
					cq.resize(static_cast<std::size_t>(s.n) + 1);
					for (auto& c : cq) {
						c = read(d, q);
						q += size;
					}
					for (int f = f0; f < f1; ++f) {
						double    N[16];
						const int at = Basis(s.knots.data(), s.deg, s.n + 1, f - f0, N);
						Quat      v{};
						for (int j = 0; j <= s.deg; ++j) {
							for (int i = 0; i < 4; ++i) v[i] += N[j] * cq[static_cast<std::size_t>(at + j)][i];
						}
						const double len = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2] + v[3] * v[3]);
						if (!(len > 1e-9)) throw std::runtime_error("damaged rotation");
						for (auto& x : v) x /= len;
						out.q[static_cast<std::size_t>(f) * ntr + tr] = v;
					}
				} else {
					Quat v{ 0, 0, 0, 1 };
					if (m[2] & 0x0F) {
						q = align(q, al);
						v = read(d, q);
						q += size;
					}
					for (int f = f0; f < f1; ++f) out.q[static_cast<std::size_t>(f) * ntr + tr] = v;
				}
				q = align(q, 4);

				vec(out.s, m[3], (m[0] >> 6) & 3, 1.0);
			}
		}
		Annotations(p, o, out);
		return out;
	}
}
