#include "Cafe/Online/Smash4/Smash4Theme.h"

#include "Cafe/Filesystem/fsc.h"
#include "Common/CafeString.h"
#include "imgui/imgui_extension.h"
#include "util/helpers/helpers.h"

#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace Smash4Theme
{
namespace
{
	// ---- Small binary helpers ----
	uint16_t ReadLE16(const uint8_t* p) noexcept { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }
	int16_t ReadLES16(const uint8_t* p) noexcept { return static_cast<int16_t>(ReadLE16(p)); }
	uint32_t ReadLE32(const uint8_t* p) noexcept
	{
		return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
		       (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
	}
	uint16_t ReadBE16(const uint8_t* p) noexcept { return static_cast<uint16_t>((p[0] << 8) | p[1]); }
	int16_t ReadBES16(const uint8_t* p) noexcept { return static_cast<int16_t>(ReadBE16(p)); }
	uint32_t ReadBE32(const uint8_t* p) noexcept
	{
		return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
		       (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
	}

	uint32_t LsCrc32(std::string_view s) noexcept
	{
		uint32_t c = 0;
		for (unsigned char b : s)
		{
			c ^= b;
			for (int i = 0; i < 8; ++i)
				c = (c & 1u) ? ((c >> 1) ^ 0xEDB88320u) : (c >> 1);
		}
		return c ^ 0xFFFFFFFFu;
	}

	bool InflateZlib(const uint8_t* src, size_t srcLen, size_t expectedSize, std::vector<uint8_t>& out)
	{
		if (srcLen < 2 || src[0] != 0x78)
			return false;
		out.resize(expectedSize > 0 ? expectedSize : srcLen * 4);
		z_stream zs{};
		zs.next_in = const_cast<Bytef*>(src);
		zs.avail_in = static_cast<uInt>(srcLen);
		if (inflateInit(&zs) != Z_OK)
			return false;
		int rc = Z_OK;
		for (;;)
		{
			if (zs.total_out >= out.size())
				out.resize(out.size() * 2 + 1024);
			zs.next_out = out.data() + zs.total_out;
			zs.avail_out = static_cast<uInt>(out.size() - zs.total_out);
			rc = inflate(&zs, Z_NO_FLUSH);
			if (rc == Z_STREAM_END)
				break;
			if (rc != Z_OK)
			{
				inflateEnd(&zs);
				return false;
			}
		}
		out.resize(zs.total_out);
		inflateEnd(&zs);
		return true;
	}

	bool ReadFscSlice(const char* path, uint32_t offset, uint32_t size, std::vector<uint8_t>& out)
	{
		sint32 status = FSC_STATUS_FILE_NOT_FOUND;
		FSCVirtualFile* f = fsc_open(path, FSC_ACCESS_FLAG::OPEN_FILE | FSC_ACCESS_FLAG::READ_PERMISSION, &status);
		if (!f)
			return false;
		const uint32_t total = fsc_getFileSize(f);
		if (offset >= total || size > total - offset)
		{
			fsc_close(f);
			return false;
		}
		out.resize(size);
		fsc_setFileSeek(f, offset);
		const uint32_t got = fsc_readFile(f, out.data(), size);
		fsc_close(f);
		return got == size;
	}

	struct LsEntry
	{
		uint32_t offset = 0;
		uint32_t size = 0;
		uint16_t dtIndex = 0;
	};

	struct ResEntry
	{
		uint32_t offset = 0;
		uint32_t csize = 0;
		uint32_t dsize = 0;
	};

	// ---- Minimal GX2 TM4 deswizzler + BC4 (0x34) / BC5 (0x35) decoder for Smash 4 .nut fonts ----
	uint32_t PixelIdxMicro(uint32_t x, uint32_t y, uint32_t bpp) noexcept
	{
		if (bpp == 64)
			return (((y >> 2) & 1u) << 5) | (((y >> 1) & 1u) << 4) | (((x >> 2) & 1u) << 3) |
			       (((x >> 1) & 1u) << 2) | ((y & 1u) << 1) | (x & 1u);
		if (bpp == 128)
			return (((y >> 2) & 1u) << 5) | (((y >> 1) & 1u) << 4) | (((x >> 2) & 1u) << 3) |
			       (((x >> 1) & 1u) << 2) | ((x & 1u) << 1) | (y & 1u);
		return (((y >> 2) & 1u) << 5) | (((y >> 1) & 1u) << 4) | (((x >> 2) & 1u) << 3) |
		       ((y & 1u) << 2) | (((x >> 1) & 1u) << 1) | (x & 1u);
	}

	void DecodeBcAlphaBlock(const uint8_t blk[8], uint8_t out[16]) noexcept
	{
		const int a0 = blk[0];
		const int a1 = blk[1];
		uint8_t lut[8];
		lut[0] = static_cast<uint8_t>(a0);
		lut[1] = static_cast<uint8_t>(a1);
		if (a0 > a1)
		{
			for (int i = 0; i < 6; ++i)
				lut[2 + i] = static_cast<uint8_t>(((6 - i) * a0 + (1 + i) * a1) / 7);
		}
		else
		{
			for (int i = 0; i < 4; ++i)
				lut[2 + i] = static_cast<uint8_t>(((4 - i) * a0 + (1 + i) * a1) / 5);
			lut[6] = 0;
			lut[7] = 255;
		}
		uint64_t bits = 0;
		for (int i = 0; i < 6; ++i)
			bits |= static_cast<uint64_t>(blk[2 + i]) << (8 * i);
		for (int i = 0; i < 16; ++i)
			out[i] = lut[(bits >> (3 * i)) & 7u];
	}

	struct DecodedImage
	{
		uint32_t w = 0;
		uint32_t h = 0;
		std::vector<uint8_t> rgba;
	};

	bool DecodeFontNut(const std::vector<uint8_t>& nut, bool stripOutlineToTintable, DecodedImage& out)
	{
		if (nut.size() < 0x80)
			return false;
		const uint32_t dataOff = 0x10u + ReadBE32(nut.data() + 0x10 + 8 * 4);
		const uint32_t gx2Off = 0x10u + ReadBE32(nut.data() + 0x10 + 10 * 4);
		if (gx2Off + 64 > nut.size() || dataOff >= nut.size())
			return false;
		const uint32_t w = ReadBE32(nut.data() + gx2Off + 1 * 4);
		const uint32_t h = ReadBE32(nut.data() + gx2Off + 2 * 4);
		const uint32_t fmt = ReadBE32(nut.data() + gx2Off + 5 * 4);
		const uint32_t imgSz = ReadBE32(nut.data() + gx2Off + 8 * 4);
		const uint32_t tileMode = ReadBE32(nut.data() + gx2Off + 12 * 4);
		const uint32_t swizzle = ReadBE32(nut.data() + gx2Off + 13 * 4);
		const uint32_t pitch = ReadBE32(nut.data() + gx2Off + 15 * 4);
		if (w == 0 || h == 0 || w > 8192 || h > 4096 || (fmt != 0x34u && fmt != 0x35u))
			return false;
		if (dataOff + imgSz > nut.size())
			return false;

		const uint8_t* raw = nut.data() + dataOff;
		const uint32_t bw = (w + 3u) / 4u;
		const uint32_t bh = (h + 3u) / 4u;
		const uint32_t bpp = (fmt == 0x35u) ? 128u : 64u;
		const uint32_t bsize = bpp / 8u;

		std::vector<uint8_t> lin(static_cast<size_t>(bw) * bh * bsize, 0);
		if (tileMode == 4u)
		{
			const uint32_t ps = (swizzle >> 8) & 1u;
			const uint32_t bs = (swizzle >> 9) & 3u;
			constexpr uint32_t macroW = 32u;
			constexpr uint32_t macroH = 16u;
			const uint32_t macroTilesPerRow = std::max(1u, pitch / macroW);
			const uint32_t macroTileBytes = (bpp * macroW * macroH) >> 3;
			for (uint32_t y = 0; y < bh; ++y)
			{
				const uint32_t ym = (y / macroH) * macroTilesPerRow;
				const uint32_t bn = (y >> 4) & 3u;
				const uint32_t bnSw = (bn >> 1) | ((bn & 1u) << 1);
				for (uint32_t x = 0; x < bw; ++x)
				{
					const uint32_t elemOffset = (PixelIdxMicro(x, y, bpp) * bpp) >> 3;
					uint32_t pipe = ((y >> 3) ^ (x >> 3)) & 1u;
					uint32_t bank = (bnSw ^ (x >> 3)) & 3u;
					const uint32_t bp = ((pipe + 2u * bank) ^ (ps + 2u * bs)) & 7u;
					pipe = bp & 1u;
					bank = bp >> 1;
					const uint32_t mto = ((x / macroW) + ym) * macroTileBytes;
					const uint32_t tot = elemOffset + (mto >> 3);
					const uint32_t addr = ((tot & ~0xFFu) << 3) | (bank << 9) | (pipe << 8) | (tot & 0xFFu);
					if (addr + bsize <= imgSz)
						std::memcpy(lin.data() + (static_cast<size_t>(y) * bw + x) * bsize, raw + addr, bsize);
				}
			}
		}
		else
		{
			const size_t copySz = std::min<size_t>(lin.size(), imgSz);
			std::memcpy(lin.data(), raw, copySz);
		}

		out.w = w;
		out.h = h;
		out.rgba.resize(static_cast<size_t>(w) * h * 4);
		uint8_t rVals[16];
		uint8_t aVals[16];
		for (uint32_t by = 0; by < bh; ++by)
		{
			for (uint32_t bx = 0; bx < bw; ++bx)
			{
				const uint8_t* blk = lin.data() + (static_cast<size_t>(by) * bw + bx) * bsize;
				if (fmt == 0x34u)
				{
					DecodeBcAlphaBlock(blk, aVals);
					std::memset(rVals, 255, sizeof(rVals));
				}
				else
				{
					DecodeBcAlphaBlock(blk, rVals);
					DecodeBcAlphaBlock(blk + 8, aVals);
				}
				for (uint32_t py = 0; py < 4; ++py)
				{
					const uint32_t iy = by * 4 + py;
					if (iy >= h) continue;
					for (uint32_t px = 0; px < 4; ++px)
					{
						const uint32_t ix = bx * 4 + px;
						if (ix >= w) continue;
						const uint32_t si = py * 4 + px;
						uint8_t* d = out.rgba.data() + (static_cast<size_t>(iy) * w + ix) * 4;
						if (stripOutlineToTintable)
						{
							const uint8_t fa = (fmt == 0x35u)
								? static_cast<uint8_t>((static_cast<uint32_t>(rVals[si]) * aVals[si]) / 255u)
								: aVals[si];
							d[0] = 255;
							d[1] = 255;
							d[2] = 255;
							d[3] = fa;
						}
						else
						{
							d[0] = rVals[si];
							d[1] = rVals[si];
							d[2] = rVals[si];
							d[3] = aVals[si];
						}
					}
				}
			}
		}
		return true;
	}

	// ---- Extracted bitmap font storage ----
	struct PackedGlyph
	{
		ImWchar cp = 0;
		int w = 0;
		int h = 0;
		float bearX = 0.0f;
		float bearY = 0.0f;
		float advance = 0.0f;
		std::vector<uint8_t> rgba; // w * h * 4
		int customRectIdx = -1;
	};

	struct ExtractedBitmapFont
	{
		float em = 64.0f;
		float targetSize = 32.0f;
		float ascent = 28.0f;
		float descent = -4.0f;
		float spaceAdvance = 10.0f;
		std::vector<PackedGlyph> glyphs;
		ImFont* imFont = nullptr;
	};

	void DownsampleGlyphRgba(const DecodedImage& src, int sx, int sy, int sw, int sh,
	                         int dw, int dh, std::vector<uint8_t>& outRgba)
	{
		outRgba.assign(static_cast<size_t>(dw) * dh * 4, 0);
		if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0)
			return;
		const float xRatio = static_cast<float>(sw) / static_cast<float>(dw);
		const float yRatio = static_cast<float>(sh) / static_cast<float>(dh);
		for (int dy = 0; dy < dh; ++dy)
		{
			const float fy0 = static_cast<float>(dy) * yRatio;
			const float fy1 = fy0 + yRatio;
			const int iy0 = std::max(0, static_cast<int>(std::floor(fy0)));
			const int iy1 = std::min(sh, static_cast<int>(std::ceil(fy1)));
			for (int dx = 0; dx < dw; ++dx)
			{
				const float fx0 = static_cast<float>(dx) * xRatio;
				const float fx1 = fx0 + xRatio;
				const int ix0 = std::max(0, static_cast<int>(std::floor(fx0)));
				const int ix1 = std::min(sw, static_cast<int>(std::ceil(fx1)));

				double sumA = 0.0, sumR = 0.0, sumG = 0.0, sumB = 0.0, sumW = 0.0;
				for (int iy = iy0; iy < iy1; ++iy)
				{
					const int py = sy + iy;
					if (py < 0 || py >= static_cast<int>(src.h)) continue;
					const float wy = std::min(static_cast<float>(iy + 1), fy1) - std::max(static_cast<float>(iy), fy0);
					for (int ix = ix0; ix < ix1; ++ix)
					{
						const int px = sx + ix;
						if (px < 0 || px >= static_cast<int>(src.w)) continue;
						const float wx = std::min(static_cast<float>(ix + 1), fx1) - std::max(static_cast<float>(ix), fx0);
						const float w = wx * wy;
						if (w <= 0.0f) continue;
						const uint8_t* p = src.rgba.data() + (static_cast<size_t>(py) * src.w + px) * 4;
						const double a = static_cast<double>(p[3]) / 255.0;
						sumW += w;
						sumA += w * a;
						sumR += w * a * p[0];
						sumG += w * a * p[1];
						sumB += w * a * p[2];
					}
				}
				uint8_t* dst = outRgba.data() + (static_cast<size_t>(dy) * dw + dx) * 4;
				if (sumW > 0.0 && sumA > 0.0)
				{
					const double outA = std::clamp(sumA / sumW, 0.0, 1.0);
					dst[0] = static_cast<uint8_t>(std::clamp(sumR / sumA + 0.5, 0.0, 255.0));
					dst[1] = static_cast<uint8_t>(std::clamp(sumG / sumA + 0.5, 0.0, 255.0));
					dst[2] = static_cast<uint8_t>(std::clamp(sumB / sumA + 0.5, 0.0, 255.0));
					dst[3] = static_cast<uint8_t>(std::clamp(outA * 255.0 + 0.5, 0.0, 255.0));
				}
			}
		}
	}

	bool ShouldIncludeGlyph(ImWchar cp, bool isExtraIcons) noexcept
	{
		if (isExtraIcons)
		{
			return (cp >= 0xE300u && cp <= 0xE306u) || cp == 0xE345u || cp == 0xE346u;
		}
		if (cp >= 0x21u && cp <= 0x7Eu) return true;
		if (cp >= 0xA0u && cp <= 0xFFu) return true;
		switch (cp)
		{
		case 0x2013u: case 0x2014u: case 0x2018u: case 0x2019u:
		case 0x201Cu: case 0x201Du: case 0x2022u: case 0x2026u:
		case 0x2190u: case 0x2191u: case 0x2192u: case 0x2193u:
			return true;
		default:
			return false;
		}
	}

	bool BuildExtractedFont(const std::vector<uint8_t>& fgb, const DecodedImage& atlas,
	                        float targetSize, bool isExtraIcons, ExtractedBitmapFont& out)
	{
		if (fgb.size() < 16 || std::memcmp(fgb.data(), "FGB", 3) != 0)
			return false;
		const float em = std::max(1.0f, static_cast<float>(ReadLE16(fgb.data() + 4)));
		const uint16_t count = ReadLE16(fgb.data() + 8);
		const float asc = static_cast<float>(ReadLE16(fgb.data() + 10));
		const float scale = targetSize / em;

		out = {};
		out.em = em;
		out.targetSize = targetSize;
		out.ascent = asc * scale;
		out.descent = -(em - asc) * scale;
		out.spaceAdvance = em * 0.28f * scale;

		for (uint32_t i = 0; i < count; ++i)
		{
			const size_t o = 16 + static_cast<size_t>(i) * 32;
			if (o + 26 > fgb.size())
				break;
			const ImWchar cp = ReadBE16(fgb.data() + o + 24);
			if (!ShouldIncludeGlyph(cp, isExtraIcons))
				continue;
			const int gx = ReadLE16(fgb.data() + o + 4);
			const int gy = ReadLE16(fgb.data() + o + 6);
			const int bearX = ReadLES16(fgb.data() + o + 8);
			const int bearY = ReadLES16(fgb.data() + o + 10);
			const float adv = static_cast<float>(ReadLE16(fgb.data() + o + 12));
			const int gw = ReadLE16(fgb.data() + o + 20);
			const int gh = ReadLE16(fgb.data() + o + 22);
			if (gw <= 0 || gh <= 0)
				continue;
			const int dw = std::max(1, static_cast<int>(std::lround(static_cast<float>(gw) * scale)));
			const int dh = std::max(1, static_cast<int>(std::lround(static_cast<float>(gh) * scale)));
			PackedGlyph pg;
			pg.cp = cp;
			pg.w = dw;
			pg.h = dh;
			pg.bearX = static_cast<float>(bearX) * scale;
			pg.bearY = static_cast<float>(bearY) * scale;
			pg.advance = adv * scale;
			DownsampleGlyphRgba(atlas, gx, gy, gw, gh, dw, dh, pg.rgba);
			out.glyphs.push_back(std::move(pg));
		}
		return !out.glyphs.empty();
	}

	// ---- RF06 resource(us_en) parser ----
	bool ParseResourceIndex(const std::vector<uint8_t>& raw, std::unordered_map<std::string, ResEntry>& out)
	{
		if (raw.size() < 0x80)
			return false;
		const uint32_t h1 = ReadLE32(raw.data() + 1 * 4);
		const uint32_t h8 = ReadLE32(raw.data() + 8 * 4);
		const uint32_t num = ReadLE32(raw.data() + 10 * 4);
		std::vector<uint8_t> res;
		if (!InflateZlib(raw.data() + 0x80, raw.size() - 0x80, 0, res))
			return false;
		if (h8 < h1 || h8 - h1 + 4 > res.size())
			return false;
		const uint32_t sso = h8 - h1;
		const uint32_t nch = ReadLE32(res.data() + sso);
		const size_t base = static_cast<size_t>(sso) + 4;
		const size_t etp = base + static_cast<size_t>(nch) * 0x2000;
		if (etp + 4 > res.size())
			return false;
		const uint32_t ec = ReadLE32(res.data() + etp);
		if (etp + 4 + static_cast<size_t>(ec) * 4 > res.size())
			return false;
		std::vector<std::string> exts;
		exts.reserve(ec);
		for (uint32_t i = 0; i < ec; ++i)
		{
			const size_t eo = base + ReadLE32(res.data() + etp + 4 + i * 4);
			if (eo >= res.size())
			{
				exts.emplace_back();
				continue;
			}
			const char* s = reinterpret_cast<const char*>(res.data() + eo);
			const size_t maxLen = res.size() - eo;
			exts.emplace_back(s, ::strnlen(s, maxLen));
		}

		auto readName = [&](uint32_t ne) -> std::string {
			const size_t p = base + (ne & 0x7FFFFFu);
			if (p >= res.size())
				return {};
			if (ne & 0x800000u)
			{
				if (p + 2 >= res.size())
					return {};
				const uint8_t b0 = res[p];
				const uint8_t b1 = res[p + 1];
				const size_t rl = (b0 & 0x3Fu) + 4u;
				const size_t back = ((static_cast<size_t>(b0 & 0xC0u) << 2) | b1);
				std::string head;
				if (back <= p && p - back + rl <= res.size())
				{
					bool printable = true;
					for (size_t k = 0; k < rl; ++k)
					{
						const uint8_t ch = res[p - back + k];
						if (ch < 32 || ch >= 127) { printable = false; break; }
					}
					if (printable)
						head.assign(reinterpret_cast<const char*>(res.data() + p - back), rl);
				}
				const char* tail = reinterpret_cast<const char*>(res.data() + p + 2);
				head.append(tail, ::strnlen(tail, res.size() - (p + 2)));
				return head;
			}
			const char* s = reinterpret_cast<const char*>(res.data() + p);
			return std::string(s, ::strnlen(s, res.size() - p));
		};

		std::string stack[32];
		for (uint32_t i = 0; i < num; ++i)
		{
			const size_t eo = static_cast<size_t>(i) * 24;
			if (eo + 24 > res.size())
				break;
			const uint32_t off = ReadLE32(res.data() + eo);
			const uint32_t ne = ReadLE32(res.data() + eo + 4);
			const uint32_t csz = ReadLE32(res.data() + eo + 8);
			const uint32_t dsz = ReadLE32(res.data() + eo + 12);
			const uint32_t fl = ReadLE32(res.data() + eo + 20);
			const uint32_t d = fl & 0xFFu;
			if (d >= 32)
				continue;
			const uint32_t ei = (ne >> 24) & 0xFFu;
			stack[d] = readName(ne) + (ei < exts.size() ? exts[ei] : std::string{});
			std::string full;
			for (uint32_t k = 0; k <= d; ++k)
			{
				std::string_view part = stack[k];
				while (!part.empty() && part.front() == '/') part.remove_prefix(1);
				while (!part.empty() && part.back() == '/') part.remove_suffix(1);
				if (!part.empty())
				{
					full.push_back('/');
					full.append(part);
				}
			}
			if (!full.empty())
				out[std::move(full)] = ResEntry{ off, csz, dsz };
		}
		return !out.empty();
	}

	bool ReadResourceBlob(const std::unordered_map<std::string, ResEntry>& resMap,
	                      const std::unordered_map<uint32_t, LsEntry>& lsMap,
	                      const std::string& path,
	                      const std::string& packKeyHint,
	                      std::vector<uint8_t>& cachedPack,
	                      std::string& cachedPackKey,
	                      std::vector<uint8_t>& out)
	{
		const auto it = resMap.find(path);
		if (it == resMap.end())
			return false;
		std::string packKey = packKeyHint;
		auto lsIt = lsMap.find(LsCrc32(packKey));
		if (lsIt == lsMap.end())
		{
			// Walk up parent folders to match Smash 4's nearest 'packed' archive rule.
			const size_t lastSlash = path.rfind('/');
			std::string folder = (lastSlash != std::string::npos) ? path.substr(0, lastSlash) : std::string{};
			while (!folder.empty())
			{
				const std::string candidate = "data" + folder + "/packed";
				if (auto it2 = lsMap.find(LsCrc32(candidate)); it2 != lsMap.end())
				{
					packKey = candidate;
					lsIt = it2;
					break;
				}
				const size_t s = folder.rfind('/');
				if (s == std::string::npos) break;
				folder.resize(s);
			}
		}
		if (lsIt == lsMap.end())
			return false;
		if (cachedPackKey != packKey)
		{
			char dtPath[32];
			std::snprintf(dtPath, sizeof(dtPath), "/vol/content/dt0%u", static_cast<unsigned>(lsIt->second.dtIndex));
			if (!ReadFscSlice(dtPath, lsIt->second.offset, lsIt->second.size, cachedPack))
				return false;
			cachedPackKey = packKey;
		}
		const ResEntry& re = it->second;
		if (re.offset >= cachedPack.size() || re.csize > cachedPack.size() - re.offset)
			return false;
		const uint8_t* ptr = cachedPack.data() + re.offset;
		if (re.csize != re.dsize && re.csize >= 2 && ptr[0] == 0x78)
			return InflateZlib(ptr, re.csize, re.dsize, out);
		out.assign(ptr, ptr + re.csize);
		return true;
	}

	// ---- Lumen kTagColors (0xF002) palette sampling ----
	bool ExtractLmColors(const std::vector<uint8_t>& lm, std::vector<ImU32>& outColors)
	{
		outColors.clear();
		size_t p = 0;
		for (size_t start : { size_t{0x40}, size_t{0x38}, size_t{0x30} })
		{
			if (start + 8 <= lm.size())
			{
				const uint32_t tag = ReadBE32(lm.data() + start);
				if (tag >= 0xF000u && tag <= 0xF110u)
				{
					p = start;
					break;
				}
			}
		}
		if (p == 0)
			return false;
		while (p + 8 <= lm.size())
		{
			const uint32_t tag = ReadBE32(lm.data() + p);
			const uint32_t nwords = ReadBE32(lm.data() + p + 4);
			if (tag == 0xF002u && nwords > 0 && p + 12 <= lm.size())
			{
				const uint32_t n = std::min<uint32_t>(ReadBE32(lm.data() + p + 8), 256u);
				for (uint32_t i = 0; i < n && p + 12 + (i + 1) * 8 <= lm.size(); ++i)
				{
					const uint8_t* c = lm.data() + p + 12 + i * 8;
					const int r = std::clamp<int>(ReadBES16(c), 0, 255);
					const int g = std::clamp<int>(ReadBES16(c + 2), 0, 255);
					const int b = std::clamp<int>(ReadBES16(c + 4), 0, 255);
					const int a = std::clamp<int>(ReadBES16(c + 6), 0, 255);
					outColors.push_back(IM_COL32(r, g, b, a));
				}
				return !outColors.empty();
			}
			if (tag < 0xF000u || tag > 0xFFFFu || nwords > 200000u)
				break;
			p += 8 + static_cast<size_t>(nwords) * 4;
		}
		return false;
	}

	ImU32 FindFirstColor(const std::vector<ImU32>& cols, auto pred, ImU32 fallback)
	{
		for (ImU32 c : cols)
		{
			const int r = (c >> IM_COL32_R_SHIFT) & 0xFF;
			const int g = (c >> IM_COL32_G_SHIFT) & 0xFF;
			const int b = (c >> IM_COL32_B_SHIFT) & 0xFF;
			const int a = (c >> IM_COL32_A_SHIFT) & 0xFF;
			if (a >= 200 && pred(r, g, b))
				return IM_COL32(r, g, b, 255);
		}
		return fallback;
	}

	// ---- Module state ----
	std::mutex g_mtx;
	Palette g_palette{};
	ExtractedBitmapFont g_folkDisplay;
	ExtractedBitmapFont g_gothicBody;
	ExtractedBitmapFont g_gothicSmall;
	ExtractedBitmapFont g_extraIcons;
	std::atomic<int> g_loadState{ 0 }; // 0=idle, 1=loading, 2=ready, 3=failed
	std::atomic<bool> g_hookRegistered{ false };
	std::atomic<bool> g_fontsRegisteredInAtlas{ false };
	std::thread g_loaderThread;

	void ExtractPaletteFromGame(const std::unordered_map<std::string, ResEntry>& resMap,
	                            const std::unordered_map<uint32_t, LsEntry>& lsMap,
	                            Palette& pal)
	{
		std::vector<uint8_t> pack;
		std::string packKey;
		std::vector<uint8_t> lm;
		std::vector<ImU32> cols;
		bool anyExtracted = false;

		if (ReadResourceBlob(resMap, lsMap, "/ui/lumen/chara_base/chara_base.lm",
		                     "data/ui/lumen/chara_base/packed", pack, packKey, lm) &&
		    ExtractLmColors(lm, cols))
		{
			// Exact P1-P4 saturated port colors from Smash 4 CSS panel layout
			pal.portColors[0] = FindFirstColor(cols, [](int r, int g, int b) { return r > 180 && g < 60 && b < 60; }, pal.portColors[0]);
			pal.portColors[1] = FindFirstColor(cols, [](int r, int g, int b) { return b > 180 && g > 60 && r < 90; }, pal.portColors[1]);
			pal.portColors[2] = FindFirstColor(cols, [](int r, int g, int b) { return r > 180 && g > 140 && b < 60; }, pal.portColors[2]);
			pal.portColors[3] = FindFirstColor(cols, [](int r, int g, int b) { return g > 150 && r < 60 && b < 60; }, pal.portColors[3]);
			anyExtracted = true;
		}
		if (ReadResourceBlob(resMap, lsMap, "/ui/lumen/com_hdr/com_hdr.lm",
		                     "data/ui/lumen/com_hdr/packed", pack, packKey, lm) &&
		    ExtractLmColors(lm, cols))
		{
			const ImU32 dark = FindFirstColor(cols, [](int r, int g, int b) { return r >= 16 && r <= 48 && std::abs(r - g) < 6 && std::abs(g - b) < 6; }, pal.cardFill);
			const ImU32 light = FindFirstColor(cols, [](int r, int g, int b) { return r >= 220 && r <= 248 && std::abs(r - g) < 6 && std::abs(g - b) < 6; }, pal.textPrimary);
			pal.cardFill = (dark & ~IM_COL32_A_MASK) | (240u << IM_COL32_A_SHIFT);
			pal.cardFillSoft = (dark & ~IM_COL32_A_MASK) | (222u << IM_COL32_A_SHIFT);
			pal.textPrimary = light;
			anyExtracted = true;
		}
		if (ReadResourceBlob(resMap, lsMap, "/ui/lumen/popup2/popup2.lm",
		                     "data/ui/lumen/popup2/packed", pack, packKey, lm) &&
		    ExtractLmColors(lm, cols))
		{
			const ImU32 hdr = FindFirstColor(cols, [](int r, int g, int b) { return r >= 20 && r <= 48 && std::abs(r - g) < 6; }, pal.cardHeaderFill);
			const ImU32 bev = FindFirstColor(cols, [](int r, int g, int b) { return r >= 75 && r <= 115 && std::abs(r - g) < 6; }, pal.cardBevel);
			const ImU32 crim = FindFirstColor(cols, [](int r, int g, int b) { return r > 200 && g < 30 && b < 30; }, pal.accentRed);
			const ImU32 coral = FindFirstColor(cols, [](int r, int g, int b) { return r > 220 && g > 120 && g < 180 && b > 120 && b < 180; }, pal.accentCoral);
			pal.cardHeaderFill = (hdr & ~IM_COL32_A_MASK) | (248u << IM_COL32_A_SHIFT);
			pal.cardBevel = (bev & ~IM_COL32_A_MASK) | (170u << IM_COL32_A_SHIFT);
			pal.accentRed = crim;
			pal.accentCoral = coral;
			anyExtracted = true;
		}
		if (ReadResourceBlob(resMap, lsMap, "/ui/lumen/chara_ready/chara_ready.lm",
		                     "data/ui/lumen/chara_ready/packed", pack, packKey, lm) &&
		    ExtractLmColors(lm, cols))
		{
			pal.accentRanked = FindFirstColor(cols, [](int r, int g, int b) { return r > 235 && g < 40 && b < 40; }, pal.accentRanked);
			pal.accentUnranked = FindFirstColor(cols, [](int r, int g, int b) { return g > 175 && r < 80 && b < 80; }, pal.accentUnranked);
			anyExtracted = true;
		}
		pal.extractedFromGame = anyExtracted;
	}

	void LoaderWorker()
	{
		if (!fsc_doesFileExist("/vol/content/ls"))
		{
			cemuLog_log(LogType::Force, "[Smash4Theme] /vol/content/ls not found in LoaderWorker");
			g_loadState.store(0, std::memory_order_release);
			return;
		}
		auto lsOpt = fsc_extractFile("/vol/content/ls");
		if (!lsOpt || lsOpt->size() < 8)
		{
			cemuLog_log(LogType::Force, "[Smash4Theme] Failed to extract /vol/content/ls (hasOpt={}, sz={})", lsOpt.has_value(), lsOpt ? lsOpt->size() : 0);
			g_loadState.store(3, std::memory_order_release);
			return;
		}
		const uint32_t count = ReadLE32(lsOpt->data() + 4);
		if (8 + static_cast<size_t>(count) * 16 > lsOpt->size())
		{
			cemuLog_log(LogType::Force, "[Smash4Theme] Invalid ls table count={} sz={}", count, lsOpt->size());
			g_loadState.store(3, std::memory_order_release);
			return;
		}
		std::unordered_map<uint32_t, LsEntry> lsMap;
		lsMap.reserve(count);
		for (uint32_t i = 0; i < count; ++i)
		{
			const uint8_t* e = lsOpt->data() + 8 + i * 16;
			lsMap[ReadLE32(e)] = LsEntry{ ReadLE32(e + 4), ReadLE32(e + 8), ReadLE16(e + 12) };
		}

		const auto resLsIt = lsMap.find(LsCrc32("resource(us_en)"));
		if (resLsIt == lsMap.end())
		{
			cemuLog_log(LogType::Force, "[Smash4Theme] 'resource(us_en)' not found in ls (entries={}, crc=0x{:08x})", count, LsCrc32("resource(us_en)"));
			g_loadState.store(3, std::memory_order_release);
			return;
		}
		char resDt[32];
		std::snprintf(resDt, sizeof(resDt), "/vol/content/dt0%u", static_cast<unsigned>(resLsIt->second.dtIndex));
		std::vector<uint8_t> resRaw;
		if (!ReadFscSlice(resDt, resLsIt->second.offset, resLsIt->second.size, resRaw))
		{
			cemuLog_log(LogType::Force, "[Smash4Theme] Failed ReadFscSlice({}, off={}, sz={})", resDt, resLsIt->second.offset, resLsIt->second.size);
			g_loadState.store(3, std::memory_order_release);
			return;
		}
		std::unordered_map<std::string, ResEntry> resMap;
		if (!ParseResourceIndex(resRaw, resMap))
		{
			cemuLog_log(LogType::Force, "[Smash4Theme] Failed ParseResourceIndex(sz={})", resRaw.size());
			g_loadState.store(3, std::memory_order_release);
			return;
		}

		// Extract fonts from data/ui/font/packed (~1.6 MB)
		std::vector<uint8_t> fontPack;
		std::string fontPackKey;
		const std::string kFontPack = "data/ui/font/packed";

		std::vector<uint8_t> fgbBuf, nutBuf;
		DecodedImage img;
		ExtractedBitmapFont folkDisp, gothicBody, gothicSmall, extraIcons;
		bool okFolk = false, okGothic = false, okExtra = false;

		if (ReadResourceBlob(resMap, lsMap, "/ui/font/lumen/static/Folk/Folk.fgb", kFontPack, fontPack, fontPackKey, fgbBuf) &&
		    ReadResourceBlob(resMap, lsMap, "/ui/font/lumen/static/Folk/Folk_00000000.nut", kFontPack, fontPack, fontPackKey, nutBuf) &&
		    DecodeFontNut(nutBuf, true, img))
		{
			okFolk = BuildExtractedFont(fgbBuf, img, 40.0f, false, folkDisp);
		}

		if (ReadResourceBlob(resMap, lsMap, "/ui/font/lumen/static/Gothic/Gothic.fgb", kFontPack, fontPack, fontPackKey, fgbBuf) &&
		    ReadResourceBlob(resMap, lsMap, "/ui/font/lumen/static/Gothic/Gothic_00000000.nut", kFontPack, fontPack, fontPackKey, nutBuf) &&
		    DecodeFontNut(nutBuf, true, img))
		{
			okGothic = BuildExtractedFont(fgbBuf, img, 28.0f, false, gothicBody) &&
			           BuildExtractedFont(fgbBuf, img, 18.0f, false, gothicSmall);
		}

		if (ReadResourceBlob(resMap, lsMap, "/ui/font/lumen_extra/lumen_extra.fgb", kFontPack, fontPack, fontPackKey, fgbBuf) &&
		    ReadResourceBlob(resMap, lsMap, "/ui/font/lumen_extra/lumen_extra_00000000.nut", kFontPack, fontPack, fontPackKey, nutBuf) &&
		    DecodeFontNut(nutBuf, false, img))
		{
			okExtra = BuildExtractedFont(fgbBuf, img, 24.0f, true, extraIcons);
		}

		Palette pal{};
		ExtractPaletteFromGame(resMap, lsMap, pal);

		size_t nFolk = 0, nGothicBody = 0, nGothicSmall = 0, nIcons = 0;
		{
			std::lock_guard lk(g_mtx);
			g_palette = pal;
			if (okFolk) g_folkDisplay = std::move(folkDisp);
			if (okGothic)
			{
				g_gothicBody = std::move(gothicBody);
				g_gothicSmall = std::move(gothicSmall);
			}
			if (okExtra) g_extraIcons = std::move(extraIcons);
			nFolk = okFolk ? g_folkDisplay.glyphs.size() : 0;
			nGothicBody = okGothic ? g_gothicBody.glyphs.size() : 0;
			nGothicSmall = okGothic ? g_gothicSmall.glyphs.size() : 0;
			nIcons = okExtra ? g_extraIcons.glyphs.size() : 0;
		}

		const bool anyFont = okFolk || okGothic || okExtra;
		g_loadState.store(anyFont ? 2 : 3, std::memory_order_release);
		if (anyFont)
			ImGui_MarkCustomAtlasDirty();

		cemuLog_log(LogType::Force,
			"[Smash4Theme] Extracted Smash 4 UI assets (Folk={} [{}g], Gothic={} [{}g/{}g], Icons={} [{}g], paletteLm={})",
			okFolk ? 1 : 0, nFolk,
			okGothic ? 1 : 0, nGothicBody, nGothicSmall,
			okExtra ? 1 : 0, nIcons,
			pal.extractedFromGame ? 1 : 0);
	}

	void RegisterOneFont(ImFontAtlas* atlas, void* fallbackTtfData, int fallbackTtfSize, ExtractedBitmapFont& f)
	{
		if (f.glyphs.empty() || f.imFont != nullptr)
			return;
		static const ImWchar kSpaceOnlyRange[] = { 0x0020, 0x0020, 0 };
		ImFontConfig cfg{};
		cfg.FontDataOwnedByAtlas = false;
		cfg.OversampleH = 1;
		cfg.OversampleV = 1;
		f.imFont = atlas->AddFontFromMemoryTTF(fallbackTtfData, fallbackTtfSize, f.targetSize, &cfg, kSpaceOnlyRange);
		if (!f.imFont)
			return;
		for (auto& g : f.glyphs)
		{
			const ImVec2 off(g.bearX, f.ascent - g.bearY);
			g.customRectIdx = atlas->AddCustomRectFontGlyph(f.imFont, g.cp, g.w, g.h, g.advance, off);
		}
	}

	void FixMetricsAndStampOneFont(ImFontAtlas* atlas, unsigned char* rgbaPixels, int atlasW, int atlasH,
	                               ExtractedBitmapFont& f)
	{
		if (!f.imFont || f.glyphs.empty())
			return;
		f.imFont->Ascent = f.ascent;
		f.imFont->Descent = f.descent;
		if (ImFontGlyph* sp = const_cast<ImFontGlyph*>(f.imFont->FindGlyphNoFallback(0x0020u)))
			sp->AdvanceX = f.spaceAdvance;
		for (const auto& g : f.glyphs)
		{
			if (g.customRectIdx < 0 || g.customRectIdx >= atlas->CustomRects.Size)
				continue;
			const ImFontAtlasCustomRect* rect = atlas->GetCustomRectByIndex(g.customRectIdx);
			if (!rect || !rect->IsPacked())
				continue;
			if (ImFontGlyph* ig = const_cast<ImFontGlyph*>(f.imFont->FindGlyphNoFallback(g.cp)))
			{
				ig->X0 = g.bearX;
				ig->X1 = g.bearX + static_cast<float>(g.w);
				ig->Y0 = f.ascent - g.bearY;
				ig->Y1 = ig->Y0 + static_cast<float>(g.h);
				ig->AdvanceX = g.advance;
			}
			for (int row = 0; row < g.h; ++row)
			{
				const int dstY = static_cast<int>(rect->Y) + row;
				if (dstY < 0 || dstY >= atlasH) continue;
				const int copyW = std::min(g.w, atlasW - static_cast<int>(rect->X));
				if (copyW <= 0) continue;
				std::memcpy(
					rgbaPixels + (static_cast<size_t>(dstY) * atlasW + rect->X) * 4,
					g.rgba.data() + static_cast<size_t>(row) * g.w * 4,
					static_cast<size_t>(copyW) * 4);
			}
		}
		f.imFont->BuildLookupTable();
	}
} // namespace

void RequestLoad() noexcept
{
	if (!g_hookRegistered.exchange(true, std::memory_order_acq_rel))
		ImGui_SetCustomAtlasHook(&RegisterAtlasFonts, &StampAtlasPixels, &ClearAtlasRefs);

	int expected = 0;
	if (!g_loadState.compare_exchange_strong(expected, 1, std::memory_order_acq_rel))
		return;
	if (!fsc_doesFileExist("/vol/content/ls"))
	{
		static std::atomic<bool> s_loggedMissing{ false };
		if (!s_loggedMissing.exchange(true, std::memory_order_relaxed))
			cemuLog_log(LogType::Force, "[Smash4Theme] RequestLoad: /vol/content/ls not yet mounted");
		g_loadState.store(0, std::memory_order_release);
		return;
	}
	cemuLog_log(LogType::Force, "[Smash4Theme] RequestLoad: starting extraction thread");
	if (g_loaderThread.joinable())
		g_loaderThread.join();
	g_loaderThread = std::thread(&LoaderWorker);
}

const Palette& GetPalette() noexcept
{
	return g_palette;
}

Fonts GetFonts() noexcept
{
	Fonts out;
	if (!g_fontsRegisteredInAtlas.load(std::memory_order_acquire))
		return out;
	std::lock_guard lk(g_mtx);
	out.display = g_folkDisplay.imFont;
	out.body = g_gothicBody.imFont;
	out.small = g_gothicSmall.imFont;
	out.icons = g_extraIcons.imFont;
	out.ready = (out.display != nullptr || out.body != nullptr);
	return out;
}

ImWchar ButtonIconCodepoint(const char* label) noexcept
{
	if (!label)
		return 0;
	if (std::strcmp(label, "A") == 0) return 0xE300u;
	if (std::strcmp(label, "B") == 0) return 0xE301u;
	if (std::strcmp(label, "X") == 0) return 0xE302u;
	if (std::strcmp(label, "Y") == 0) return 0xE303u;
	if (std::strcmp(label, "L") == 0) return 0xE304u;
	if (std::strcmp(label, "R") == 0) return 0xE305u;
	if (std::strcmp(label, "D-Pad") == 0) return 0xE306u;
	if (std::strcmp(label, "+") == 0) return 0xE345u;
	if (std::strcmp(label, "-") == 0) return 0xE346u;
	return 0;
}

void RegisterAtlasFonts(ImFontAtlas* atlas, void* fallbackTtfData, int fallbackTtfSize)
{
	if (g_loadState.load(std::memory_order_acquire) != 2 || !atlas || !fallbackTtfData || fallbackTtfSize <= 0)
		return;
	std::lock_guard lk(g_mtx);
	RegisterOneFont(atlas, fallbackTtfData, fallbackTtfSize, g_folkDisplay);
	RegisterOneFont(atlas, fallbackTtfData, fallbackTtfSize, g_gothicBody);
	RegisterOneFont(atlas, fallbackTtfData, fallbackTtfSize, g_gothicSmall);
	RegisterOneFont(atlas, fallbackTtfData, fallbackTtfSize, g_extraIcons);
	g_fontsRegisteredInAtlas.store(true, std::memory_order_release);
}

void StampAtlasPixels(ImFontAtlas* atlas, unsigned char* rgbaPixels, int atlasW, int atlasH)
{
	if (!g_fontsRegisteredInAtlas.load(std::memory_order_acquire) || !atlas || !rgbaPixels || atlasW <= 0 || atlasH <= 0)
		return;
	std::lock_guard lk(g_mtx);
	FixMetricsAndStampOneFont(atlas, rgbaPixels, atlasW, atlasH, g_folkDisplay);
	FixMetricsAndStampOneFont(atlas, rgbaPixels, atlasW, atlasH, g_gothicBody);
	FixMetricsAndStampOneFont(atlas, rgbaPixels, atlasW, atlasH, g_gothicSmall);
	FixMetricsAndStampOneFont(atlas, rgbaPixels, atlasW, atlasH, g_extraIcons);
}

void ClearAtlasRefs()
{
	if (g_loaderThread.joinable())
		g_loaderThread.join();
	std::lock_guard lk(g_mtx);
	g_folkDisplay.imFont = nullptr;
	g_gothicBody.imFont = nullptr;
	g_gothicSmall.imFont = nullptr;
	g_extraIcons.imFont = nullptr;
	g_fontsRegisteredInAtlas.store(false, std::memory_order_release);
}

} // namespace Smash4Theme
