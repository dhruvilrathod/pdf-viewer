#include "pdf_document.h"
#include "ocr.h"
#include "word_convert.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

extern "C" {
#include <mupdf/pdf.h>
}

namespace {
std::wstring longPath(const std::wstring& p);
}
std::wstring LongPathW(const std::wstring& p) { return longPath(p); }

namespace {

// Convert a wide (UTF-16) path to UTF-8 for MuPDF, which takes UTF-8 paths
// and re-widens them internally for the Win32 file APIs.
std::string toUtf8(const wchar_t* w)
{
	if (!w) return {};
	int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
	if (n <= 0) return {};
	std::string s(static_cast<size_t>(n - 1), '\0');
	WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
	return s;
}

// Win32 file APIs (and the CRT's _wfopen that MuPDF uses) reject paths of
// MAX_PATH (260) chars or more unless they carry the "\\?\" prefix -- deep
// OneDrive/SharePoint folders routinely exceed that. Only paths near the
// limit are touched so everything shorter behaves exactly as before; the
// threshold leaves headroom for the ".pdfviewer_tmp" style suffixes that get
// appended to a target path.
std::wstring longPath(const std::wstring& p)
{
	if (p.size() < 240) return p;
	if (p.compare(0, 4, L"\\\\?\\") == 0) return p;
	std::wstring q = p;
	std::replace(q.begin(), q.end(), L'/', L'\\');
	if (q.compare(0, 2, L"\\\\") == 0) return L"\\\\?\\UNC\\" + q.substr(2);
	if (q.size() > 2 && q[1] == L':' && q[2] == L'\\') return L"\\\\?\\" + q;
	return p;
}

// ---------------------------------------------------------------------------
// Windows system-font loader for MuPDF.
//
// When a PDF references a font that is NOT embedded in the file (extremely
// common -- e.g. plain "Arial", "Calibri", "Times New Roman"), MuPDF by default
// falls back to its own built-in base14 look-alikes, whose letterforms (notably
// 's') and stroke weight differ from the real font. Installing this hook lets
// MuPDF pull the ACTUAL installed Windows font instead, so those PDFs render the
// way Adobe/Edge/Chrome show them. (Embedded fonts are unaffected -- MuPDF only
// calls this when it needs a substitute.)
// ---------------------------------------------------------------------------

// Turn a PDF/PostScript font name into a Windows family name, inferring style.
// Handles subset prefixes ("ABCDEF+Arial"), style separators ("Arial-BoldMT",
// "Arial,Italic"), PS decorations ("MT"/"PS"), and a few base14 aliases.
std::wstring cleanFontFamily(const char* rawName, int& bold, int& italic)
{
	std::string n = rawName ? rawName : "";
	if (n.size() > 7 && n[6] == '+') n = n.substr(7); // subset tag "ABCDEF+"

	std::string low = n;
	std::transform(low.begin(), low.end(), low.begin(),
		[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	if (low.find("bold") != std::string::npos) bold = 1;
	if (low.find("italic") != std::string::npos || low.find("oblique") != std::string::npos) italic = 1;

	size_t cut = n.find_first_of(",-"); // "Arial,Bold" / "Arial-BoldMT"
	if (cut != std::string::npos) n = n.substr(0, cut);

	auto endsWith = [&](const char* s) {
		size_t l = std::strlen(s);
		return n.size() >= l && _stricmp(n.c_str() + n.size() - l, s) == 0;
	};
	for (bool more = true; more; ) {
		if (endsWith("PSMT")) n.resize(n.size() - 4);
		else if (endsWith("MT")) n.resize(n.size() - 2);
		else if (endsWith("PS")) n.resize(n.size() - 2);
		else more = false;
	}

	static const struct { const char* ps; const wchar_t* win; } kAliases[] = {
		{ "Helvetica", L"Arial" }, { "Arial", L"Arial" },
		{ "TimesNewRoman", L"Times New Roman" }, { "Times", L"Times New Roman" },
		{ "Courier", L"Courier New" }, { "CourierNew", L"Courier New" },
	};
	for (auto& a : kAliases)
		if (_stricmp(n.c_str(), a.ps) == 0) return a.win;

	// PDF/PostScript font names are typically spaceless CamelCase
	// ("CenturyGothic", "MyriadPro"), but Windows family names have spaces
	// ("Century Gothic"). Insert a space at each lowercase->uppercase boundary
	// so CreateFontW can find the installed family instead of falling back.
	std::string spaced;
	spaced.reserve(n.size() + 4);
	for (size_t i = 0; i < n.size(); ++i) {
		if (i > 0 && std::isupper(static_cast<unsigned char>(n[i])) &&
			std::islower(static_cast<unsigned char>(n[i - 1])))
			spaced.push_back(' ');
		spaced.push_back(n[i]);
	}
	n = spaced;

	int wn = MultiByteToWideChar(CP_UTF8, 0, n.c_str(), -1, nullptr, 0);
	if (wn <= 0) return {};
	std::wstring w(static_cast<size_t>(wn - 1), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, n.c_str(), -1, w.data(), wn);
	return w;
}

// ---------------------------------------------------------------------------
// Giving system fonts glyph names.
//
// MuPDF looks glyphs up BY NAME when a PDF's font dictionary says /Type1 (even
// for a non-embedded "Helvetica" that we substitute with the installed Arial,
// a TrueType font): WinAnsi code 0x92 becomes "quoteright", and
// ft_name_index() asks FreeType for that name. Windows' own fonts (Arial,
// Times New Roman, Calibri...) ship a format-3 'post' table, i.e. NO glyph
// names, so every non-ASCII Latin character (curly quotes, bullets, dashes,
// accents) came out as .notdef -- a box. ft_name_index() also tries
// "uniXXXX" for the name's Unicode value, so it is enough to name each glyph
// that way, derived from the font's own cmap.
// ---------------------------------------------------------------------------
inline unsigned be16(const unsigned char* p) { return static_cast<unsigned>((p[0] << 8) | p[1]); }
inline uint32_t be32(const unsigned char* p) { return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) | (static_cast<uint32_t>(p[2]) << 8) | p[3]; }
inline void put16(std::vector<unsigned char>& v, unsigned x) { v.push_back(static_cast<unsigned char>(x >> 8)); v.push_back(static_cast<unsigned char>(x)); }
inline void put32(unsigned char* p, uint32_t x) { p[0] = static_cast<unsigned char>(x >> 24); p[1] = static_cast<unsigned char>(x >> 16); p[2] = static_cast<unsigned char>(x >> 8); p[3] = static_cast<unsigned char>(x); }

// Rewrites `data` and returns true when it is a plain TrueType font whose
// 'post' table has no names. Any irregularity leaves `data` untouched.
bool addUnicodeGlyphNames(std::vector<unsigned char>& data)
{
	const size_t size = data.size();
	if (size < 12) return false;
	const uint32_t tag0 = be32(data.data());
	if (tag0 != 0x00010000 && tag0 != 0x74727565 /* 'true' */) return false;
	const unsigned numTables = be16(data.data() + 4);
	if (12 + static_cast<size_t>(numTables) * 16 > size) return false;

	size_t postRec = 0, cmapOff = 0, cmapLen = 0, maxpOff = 0;
	for (unsigned i = 0; i < numTables; ++i) {
		const unsigned char* r = data.data() + 12 + i * 16;
		const uint32_t t = be32(r), off = be32(r + 8), len = be32(r + 12);
		if (static_cast<size_t>(off) + len > size) continue;
		if (t == 0x706f7374) postRec = 12 + i * 16;                  // 'post'
		else if (t == 0x636d6170) { cmapOff = off; cmapLen = len; }  // 'cmap'
		else if (t == 0x6d617870) maxpOff = off;                     // 'maxp'
	}
	if (!postRec || !cmapOff || !maxpOff || cmapLen < 4) return false;
	const size_t postOff = be32(data.data() + postRec + 8), postLen = be32(data.data() + postRec + 12);
	if (postLen < 32 || postOff + 32 > size) return false;
	if (be32(data.data() + postOff) != 0x00030000) return false; // already has names (or an unknown format)
	const unsigned numGlyphs = be16(data.data() + maxpOff + 4);
	if (numGlyphs < 2) return false;

	// Unicode cmap subtable: (3,10) format 12, else (3,1)/(0,*) format 4.
	const unsigned char* cm = data.data() + cmapOff;
	const unsigned nSub = be16(cm + 2);
	size_t sub12 = 0, sub4 = 0;
	for (unsigned i = 0; i < nSub && 4 + (i + 1) * 8 <= cmapLen; ++i) {
		const unsigned plat = be16(cm + 4 + i * 8), enc = be16(cm + 6 + i * 8);
		const size_t off = be32(cm + 8 + i * 8);
		if (off + 4 > cmapLen) continue;
		const unsigned fmt = be16(cm + off);
		if (plat == 3 && enc == 10 && fmt == 12) sub12 = off;
		else if (((plat == 3 && enc == 1) || plat == 0) && fmt == 4 && !sub4) sub4 = off;
	}
	if (!sub12 && !sub4) return false;

	std::vector<uint32_t> uniOf(numGlyphs, 0); // lowest Unicode value mapped to each glyph
	auto note = [&](uint32_t u, unsigned g) {
		if (g == 0 || g >= numGlyphs || u == 0 || u > 0x10FFFF) return;
		if (uniOf[g] == 0 || u < uniOf[g]) uniOf[g] = u;
	};
	if (sub12) {
		const unsigned char* s = cm + sub12;
		if (sub12 + 16 > cmapLen) return false;
		const uint32_t n = be32(s + 12);
		if (sub12 + 16 + static_cast<size_t>(n) * 12 > cmapLen) return false;
		for (uint32_t i = 0; i < n; ++i) {
			const unsigned char* g = s + 16 + i * 12;
			const uint32_t a = be32(g), b = be32(g + 4), gid = be32(g + 8);
			if (b < a || b - a > 0x10FFFF) continue;
			for (uint32_t u = a; u <= b; ++u) note(u, gid + (u - a));
		}
	} else {
		const unsigned char* s = cm + sub4;
		if (sub4 + 14 > cmapLen) return false;
		const unsigned segX2 = be16(s + 6), segs = segX2 / 2;
		const size_t endP = 14, startP = 16 + segX2, deltaP = startP + segX2, rangeP = deltaP + segX2;
		if (sub4 + rangeP + segX2 > cmapLen) return false;
		for (unsigned i = 0; i < segs; ++i) {
			const unsigned end = be16(s + endP + i * 2), start = be16(s + startP + i * 2);
			const int delta = static_cast<int16_t>(be16(s + deltaP + i * 2));
			const unsigned ro = be16(s + rangeP + i * 2);
			for (unsigned u = start; u <= end && u != 0xFFFF; ++u) {
				unsigned g;
				if (ro == 0) g = static_cast<unsigned>(static_cast<int>(u) + delta) & 0xFFFF;
				else {
					const size_t at = rangeP + i * 2 + ro + static_cast<size_t>(u - start) * 2; // relative to subtable
					if (sub4 + at + 2 > cmapLen) continue;
					g = be16(s + at);
					if (g) g = static_cast<unsigned>(static_cast<int>(g) + delta) & 0xFFFF;
				}
				note(u, g);
			}
		}
	}

	// New 'post' (format 2.0): same 32-byte header, one name per glyph.
	std::vector<unsigned char> post(data.begin() + postOff, data.begin() + postOff + 32);
	put32(post.data(), 0x00020000);
	put16(post, numGlyphs);
	std::vector<std::string> names; // custom string i is name number 258+i
	names.push_back("_");           // shared by every glyph the cmap never reaches
	std::vector<unsigned> nameIdx(numGlyphs, 258);
	for (unsigned g = 1; g < numGlyphs; ++g) {
		if (uniOf[g] == 0) continue;
		char buf[16];
		std::snprintf(buf, sizeof buf, uniOf[g] > 0xFFFF ? "u%05X" : "uni%04X", static_cast<unsigned>(uniOf[g]));
		names.push_back(buf);
		nameIdx[g] = static_cast<unsigned>(258 + names.size() - 1);
	}
	for (unsigned g = 0; g < numGlyphs; ++g) put16(post, g == 0 ? 0 : nameIdx[g]); // 0 = ".notdef"
	for (const std::string& n : names) { post.push_back(static_cast<unsigned char>(n.size())); post.insert(post.end(), n.begin(), n.end()); }

	// Append it to the file and repoint the directory entry.
	while (data.size() % 4) data.push_back(0);
	const size_t newOff = data.size();
	data.insert(data.end(), post.begin(), post.end());
	put32(data.data() + postRec + 8, static_cast<uint32_t>(newOff));
	put32(data.data() + postRec + 12, static_cast<uint32_t>(post.size()));
	return true;
}

// nameGlyphs: add "uniXXXX" glyph names (see above). True for MuPDF's
// substitution hook; false when the raw font file is about to be embedded.
fz_font* loadWindowsFontImpl(fz_context* ctx, const char* name, int bold, int italic, bool nameGlyphs)
{
	std::wstring family = cleanFontFamily(name, bold, italic);
	if (family.empty()) return nullptr;

	HDC hdc = CreateCompatibleDC(nullptr);
	if (!hdc) return nullptr;
	HFONT hf = CreateFontW(0, 0, 0, 0, bold ? FW_BOLD : FW_NORMAL, italic ? TRUE : FALSE,
		FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
		DEFAULT_QUALITY, DEFAULT_PITCH | FF_DONTCARE, family.c_str());
	if (!hf) { DeleteDC(hdc); return nullptr; }
	HGDIOBJ oldFont = SelectObject(hdc, hf);

	// Guard against GDI silently substituting an unrelated family (e.g. the PDF
	// names a font that isn't installed): if the face GDI actually resolved to
	// doesn't match what we asked for, bail and let MuPDF use its own fallback
	// rather than shipping a random system face (which would be worse, e.g. for
	// CJK-named fonts we don't have installed).
	wchar_t actual[LF_FACESIZE] = {};
	GetTextFaceW(hdc, LF_FACESIZE, actual);

	fz_font* font = nullptr;
	if (_wcsicmp(actual, family.c_str()) == 0) {
		DWORD size = GetFontData(hdc, 0, 0, nullptr, 0); // whole file
		if (size != GDI_ERROR && size > 0) {
			std::vector<unsigned char> data(size);
			if (GetFontData(hdc, 0, 0, data.data(), size) == size) {
				if (nameGlyphs) addUnicodeGlyphNames(data);
				std::string fname = toUtf8(family.c_str());
				fz_buffer* buf = nullptr;
				fz_var(buf);
				fz_try(ctx) {
					buf = fz_new_buffer_from_copied_data(ctx, data.data(), data.size());
					font = fz_new_font_from_buffer(ctx, fname.c_str(), buf, 0, 0);
				}
				fz_always(ctx) {
					fz_drop_buffer(ctx, buf);
				}
				fz_catch(ctx) {
					font = nullptr;
				}
			}
		}
	}

	SelectObject(hdc, oldFont);
	DeleteObject(hf);
	DeleteDC(hdc);
	return font;
}

// The hook MuPDF calls for fonts a PDF doesn't embed.
fz_font* loadWindowsFont(fz_context* ctx, const char* name, int bold, int italic, int /*needs_exact_metrics*/)
{
	return loadWindowsFontImpl(ctx, name, bold, italic, true);
}

// Install the Windows font hook on a context. Latin/named lookups go through
// loadWindowsFont; CJK-ordering and script-fallback hooks are left default
// (MuPDF's built-in Noto handling) since those aren't the substitution problem.
void installSystemFontHook(fz_context* ctx)
{
	if (ctx) fz_install_load_system_font_funcs(ctx, loadWindowsFont, nullptr, nullptr);
}

// Build a 32-bit top-down BGRA DIB section from an RGB (3-component) pixmap.
// If targetW/targetH are given (and differ from the pixmap's own size), the
// source is box-filtered down to that size instead of copied 1:1 -- each
// destination pixel averages the rectangle of source pixels that map onto
// it, so partially-covered/anti-aliased glyph edges from a higher-resolution
// source blend into smoother, denser-looking output instead of each output
// pixel only sampling a single (possibly barely-covered) source pixel.
HBITMAP pixmapToDIB(fz_context* ctx, fz_pixmap* pix, int& outW, int& outH, int targetW = 0, int targetH = 0)
{
	int w = fz_pixmap_width(ctx, pix);
	int h = fz_pixmap_height(ctx, pix);
	int n = fz_pixmap_components(ctx, pix);
	ptrdiff_t stride = fz_pixmap_stride(ctx, pix);
	const unsigned char* src = fz_pixmap_samples(ctx, pix);
	if (w <= 0 || h <= 0 || n < 3) return nullptr;

	int dstW = (targetW > 0) ? targetW : w;
	int dstH = (targetH > 0) ? targetH : h;

	BITMAPINFO bmi = {};
	bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
	bmi.bmiHeader.biWidth = dstW;
	bmi.bmiHeader.biHeight = -dstH; // negative => top-down
	bmi.bmiHeader.biPlanes = 1;
	bmi.bmiHeader.biBitCount = 32;
	bmi.bmiHeader.biCompression = BI_RGB;

	void* bits = nullptr;
	HBITMAP hbmp = CreateDIBSection(nullptr, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
	if (!hbmp || !bits) { if (hbmp) DeleteObject(hbmp); return nullptr; }

	auto* dst = static_cast<unsigned char*>(bits);
	if (dstW == w && dstH == h) {
		for (int y = 0; y < h; ++y) {
			const unsigned char* srow = src + static_cast<ptrdiff_t>(y) * stride;
			unsigned char* drow = dst + static_cast<ptrdiff_t>(y) * w * 4;
			for (int x = 0; x < w; ++x) {
				const unsigned char* sp = srow + static_cast<ptrdiff_t>(x) * n;
				unsigned char* dp = drow + static_cast<ptrdiff_t>(x) * 4;
				dp[0] = sp[2]; // B
				dp[1] = sp[1]; // G
				dp[2] = sp[0]; // R
				dp[3] = 255;   // A (opaque)
			}
		}
	} else {
		for (int dy = 0; dy < dstH; ++dy) {
			int sy0 = static_cast<int>(static_cast<int64_t>(dy) * h / dstH);
			int sy1 = static_cast<int>(static_cast<int64_t>(dy + 1) * h / dstH);
			if (sy1 <= sy0) sy1 = sy0 + 1;
			if (sy1 > h) sy1 = h;
			unsigned char* drow = dst + static_cast<ptrdiff_t>(dy) * dstW * 4;
			for (int dx = 0; dx < dstW; ++dx) {
				int sx0 = static_cast<int>(static_cast<int64_t>(dx) * w / dstW);
				int sx1 = static_cast<int>(static_cast<int64_t>(dx + 1) * w / dstW);
				if (sx1 <= sx0) sx1 = sx0 + 1;
				if (sx1 > w) sx1 = w;
				unsigned int sr = 0, sg = 0, sb = 0, count = 0;
				for (int sy = sy0; sy < sy1; ++sy) {
					const unsigned char* srow = src + static_cast<ptrdiff_t>(sy) * stride;
					for (int sx = sx0; sx < sx1; ++sx) {
						const unsigned char* sp = srow + static_cast<ptrdiff_t>(sx) * n;
						sr += sp[0]; sg += sp[1]; sb += sp[2];
						++count;
					}
				}
				if (count == 0) count = 1;
				unsigned char* dp = drow + static_cast<ptrdiff_t>(dx) * 4;
				dp[0] = static_cast<unsigned char>(sb / count); // B
				dp[1] = static_cast<unsigned char>(sg / count); // G
				dp[2] = static_cast<unsigned char>(sr / count); // R
				dp[3] = 255;                                    // A (opaque)
			}
		}
	}
	outW = dstW; outH = dstH;
	return hbmp;
}

} // namespace

PdfDocument::PdfDocument()
{
	ctx_ = fz_new_context(nullptr, nullptr, FZ_STORE_DEFAULT);
	if (ctx_) {
		installSystemFontHook(ctx_); // use real installed fonts for non-embedded refs
		fz_try(ctx_) {
			fz_register_document_handlers(ctx_);
		}
		fz_catch(ctx_) {
			fz_drop_context(ctx_);
			ctx_ = nullptr;
		}
	}
}

PdfDocument::~PdfDocument()
{
	close();
	if (ctx_) { fz_drop_context(ctx_); ctx_ = nullptr; }
}

bool PdfDocument::open(const wchar_t* path, std::string& error, bool& needsPassword)
{
	needsPassword = false;
	neededPassword_ = false;
	if (!ctx_) { error = "MuPDF context not initialized"; return false; }

	close();
	std::wstring lpath = longPath(path);
	std::string upath = toUtf8(lpath.c_str());

	// Read the whole file into an in-memory buffer and open from that,
	// rather than fz_open_document(path) -- the latter keeps a FILE* open
	// via _wfopen for the document's entire lifetime, and the CRT's default
	// share mode doesn't include FILE_SHARE_DELETE, so Explorer can't
	// rename/move/cut-paste the file while it's open in a tab. Reading it
	// once up front means no handle lingers at all once open() returns.
	fz_try(ctx_) {
		fz_buffer* buf = fz_read_file(ctx_, upath.c_str());
		fz_try(ctx_) {
			doc_ = fz_open_document_with_buffer(ctx_, "application/pdf", buf);
		}
		fz_always(ctx_) { fz_drop_buffer(ctx_, buf); }
		fz_catch(ctx_) { fz_rethrow(ctx_); }
	}
	fz_catch(ctx_) {
		doc_ = nullptr;
		error = fz_caught_message(ctx_);
		return false;
	}

	openedPath_ = lpath;

	if (fz_needs_password(ctx_, doc_)) {
		needsPassword = true;
		neededPassword_ = true;
		authed_ = false;
		return false; // caller must authenticate()
	}

	authed_ = true;
	loadInfo();
	return true;
}

bool PdfDocument::reopenCurrentPath(std::string& err, const char* authPassword)
{
	if (!ctx_ || openedPath_.empty()) { err = "no path to reopen"; return false; }
	std::string upath = toUtf8(openedPath_.c_str());
	if (doc_) { fz_drop_document(ctx_, doc_); doc_ = nullptr; }
	editFontObjs_.clear();
	editFontGids_.clear();
	// Same in-memory-buffer approach as open() -- see its comment. Keeps this
	// reopen-after-save step from re-pinning a share-mode-limited handle to
	// the file, which would undo the whole point of fixing open().
	fz_try(ctx_) {
		fz_buffer* buf = fz_read_file(ctx_, upath.c_str());
		fz_try(ctx_) {
			doc_ = fz_open_document_with_buffer(ctx_, "application/pdf", buf);
		}
		fz_always(ctx_) { fz_drop_buffer(ctx_, buf); }
		fz_catch(ctx_) { fz_rethrow(ctx_); }
	}
	fz_catch(ctx_) {
		doc_ = nullptr;
		err = fz_caught_message(ctx_);
		authed_ = false;
		return false;
	}
	if (authPassword && fz_needs_password(ctx_, doc_))
		fz_authenticate_password(ctx_, doc_, authPassword);
	authed_ = true; // editing requires we were already authenticated before
	loadInfo();
	return true;
}

bool PdfDocument::authenticate(const char* password)
{
	if (!ctx_ || !doc_) return false;
	int ok = 0;
	fz_try(ctx_) {
		ok = fz_authenticate_password(ctx_, doc_, password ? password : "");
	}
	fz_catch(ctx_) {
		ok = 0;
	}
	if (ok) {
		authed_ = true;
		loadInfo();
	}
	return ok != 0;
}

bool PdfDocument::isEncrypted() const
{
	pdf_document* pdf = ctx_ && doc_ ? pdf_document_from_fz_document(ctx_, doc_) : nullptr;
	if (!pdf) return false;
	// Check the trailer directly rather than pdf_document_permissions(): that
	// reports full access (0xFFFFFFFC) once authenticated as the *owner*,
	// even though the file is still structurally encrypted and will demand
	// a password again on next open -- which is exactly the common case
	// right after unlocking a password-protected PDF in this app.
	bool encrypted = false;
	fz_try(ctx_) {
		encrypted = pdf_dict_gets(ctx_, pdf_trailer(ctx_, pdf), "Encrypt") != nullptr;
	}
	fz_catch(ctx_) {
		encrypted = false;
	}
	return encrypted;
}

void PdfDocument::loadInfo()
{
	if (!ctx_ || !doc_) return;
	std::lock_guard<std::recursive_mutex> lock(mutex_);
	pageCount_ = 0;
	sizes_.clear();
	bounds_.clear();
	// Page indices may mean something else now: forget what OCR has done.
	++docGen_;
	{
		std::lock_guard<std::mutex> ol(ocrMutex_);
		ocrState_.clear();
		ocrPages_.clear();
	}
	isPdf_ = (pdf_document_from_fz_document(ctx_, doc_) != nullptr);
	fz_try(ctx_) {
		pageCount_ = fz_count_pages(ctx_, doc_);
		sizes_.reserve(pageCount_);
		bounds_.reserve(pageCount_);
		for (int i = 0; i < pageCount_; ++i) {
			fz_page* page = fz_load_page(ctx_, doc_, i);
			fz_rect r = fz_bound_page(ctx_, page);
			fz_drop_page(ctx_, page);
			sizes_.push_back({ r.x1 - r.x0, r.y1 - r.y0 });
			bounds_.push_back({ r.x0, r.y0, r.x1, r.y1 });
		}
	}
	fz_catch(ctx_) {
		// leave whatever we managed to read
	}
	{
		std::lock_guard<std::mutex> ol(ocrMutex_);
		ocrState_.assign(static_cast<size_t>(pageCount_), static_cast<signed char>(-1));
	}
}

PageSizePt PdfDocument::pageSize(int index) const
{
	if (index < 0 || index >= static_cast<int>(sizes_.size())) return {};
	return sizes_[index];
}

PageRectPt PdfDocument::pageBound(int index) const
{
	if (index < 0 || index >= static_cast<int>(bounds_.size())) return {};
	return bounds_[index];
}

std::vector<PageRectPt> PdfDocument::searchPage(int index, const char* needle, int maxHits)
{
	std::vector<PageRectPt> out;
	if (!ctx_ || !doc_ || !authed_ || !needle || !*needle) return out;
	if (index < 0 || index >= pageCount_) return out;
	if (maxHits <= 0) return out;

	std::lock_guard<std::recursive_mutex> lock(mutex_);
	if (ocrEnabled_ && pageHasOcr(index)) {
		// A page with an OCR layer has no real text to search, so match
		// against the recognized words instead (case-insensitive).
		std::vector<int> lineIdx;
		std::vector<PageChar> oc = ocrChars(index, &lineIdx);
		std::wstring hay, needleW;
		{
			int n = MultiByteToWideChar(CP_UTF8, 0, needle, -1, nullptr, 0);
			if (n > 1) {
				needleW.resize(static_cast<size_t>(n - 1));
				MultiByteToWideChar(CP_UTF8, 0, needle, -1, needleW.data(), n);
			}
		}
		for (auto& c : needleW) c = static_cast<wchar_t>(towlower(c));
		for (const auto& c : oc) {
			wchar_t w = c.unicode ? static_cast<wchar_t>(c.unicode) : L' ';
			hay.push_back(static_cast<wchar_t>(towlower(w)));
		}
		if (!needleW.empty()) {
			for (size_t pos = hay.find(needleW); pos != std::wstring::npos && static_cast<int>(out.size()) < maxHits;
				pos = hay.find(needleW, pos + needleW.size())) {
				// One rectangle per line a match touches.
				size_t i = pos, end = pos + needleW.size();
				while (i < end) {
					size_t j = i;
					PageRectPt r = oc[i].quad;
					while (j + 1 < end && lineIdx[j + 1] == lineIdx[i]) {
						++j;
						const PageRectPt& q = oc[j].quad;
						r.x0 = std::min(r.x0, q.x0); r.y0 = std::min(r.y0, q.y0);
						r.x1 = std::max(r.x1, q.x1); r.y1 = std::max(r.y1, q.y1);
					}
					out.push_back(r);
					i = j + 1;
				}
			}
		}
		return out;
	}
	std::vector<fz_quad> quads(static_cast<size_t>(maxHits));
	int n = 0;
	fz_try(ctx_) {
		n = fz_search_page_number(ctx_, doc_, index, needle, nullptr, quads.data(), maxHits);
	}
	fz_catch(ctx_) {
		n = 0;
	}
	out.reserve(n);
	for (int i = 0; i < n; ++i) {
		fz_rect r = fz_rect_from_quad(quads[i]);
		out.push_back({ r.x0, r.y0, r.x1, r.y1 });
	}
	return out;
}

PageBitmap PdfDocument::renderPage(int index, float scale, int rotate)
{
	PageBitmap result;
	if (!ctx_ || !doc_ || !authed_) return result;
	if (index < 0 || index >= pageCount_) return result;
	if (scale <= 0.0f) return result;

	// Normalize to one of the four quarter turns; anything else is a caller
	// bug and is treated as "upright" rather than producing a skewed page.
	rotate = ((rotate % 360) + 360) % 360;
	if (rotate % 90 != 0) rotate = 0;

	std::lock_guard<std::recursive_mutex> lock(mutex_);
	fz_page* page = nullptr;
	fz_pixmap* pix = nullptr;
	fz_device* dev = nullptr;
	fz_try(ctx_) {
		page = fz_load_page(ctx_, doc_, index);

		// Target (final) pixel box -- exactly what a direct render at `scale`
		// produces (fz_new_pixmap_from_page uses this same round_rect, see
		// util.c) and the size the on-screen layout (pagePixelSize) expects.
		// Rotation goes into the matrix rather than being applied to the
		// finished bitmap, so glyphs are rasterized in their final orientation
		// (a post-hoc bitmap rotation would resample already-anti-aliased
		// pixels). fz_pre_rotate turns clockwise on screen, since the page
		// space MuPDF renders into already has y pointing down.
		fz_matrix baseCtm = fz_pre_rotate(fz_scale(scale, scale), static_cast<float>(rotate));
		fz_irect targetBox = fz_round_rect(fz_transform_rect(fz_bound_page(ctx_, page), baseCtm));
		int targetW = std::max(1, targetBox.x1 - targetBox.x0);
		int targetH = std::max(1, targetBox.y1 - targetBox.y0);

		if (scale < 1.5f) {
			// Below 150% zoom, rasterizing straight at `scale` leaves thin
			// glyph stems only partially covering a single output pixel --
			// grainy/washed-out next to Chrome, especially on bold text.
			// Supersample at 2x, then box-filter back down to the target size
			// (pixmapToDIB) for extra effective anti-aliasing.
			//
			// The supersampled pixmap MUST be EXACTLY 2x the target box in each
			// axis, so every output pixel averages a uniform 2x2 source block.
			// Letting MuPDF round a `scale*2` matrix into its own bbox gives a
			// non-integer size ratio, so different glyph stems land on 2- vs
			// 3-pixel averaging boxes -- which shows up as visibly uneven
			// per-letter boldness (a real bug this exact-2x construction fixes).
			// Otherwise this mirrors fz_new_pixmap_from_page (util.c) exactly:
			// the ctm goes to the draw device, the page runs with fz_identity,
			// opaque pixmap => white clear.
			fz_irect ssBox = { targetBox.x0 * 2, targetBox.y0 * 2, targetBox.x1 * 2, targetBox.y1 * 2 };
			fz_matrix ctm = fz_pre_rotate(fz_scale(scale * 2.0f, scale * 2.0f), static_cast<float>(rotate));
			pix = fz_new_pixmap_with_bbox(ctx_, fz_device_rgb(ctx_), ssBox, nullptr, 0);
			fz_clear_pixmap_with_value(ctx_, pix, 0xFF);
			dev = fz_new_draw_device(ctx_, ctm, pix);
			fz_run_page(ctx_, page, dev, fz_identity, nullptr);
			fz_close_device(ctx_, dev);
			int w = 0, h = 0;
			HBITMAP hbmp = pixmapToDIB(ctx_, pix, w, h, targetW, targetH);
			if (hbmp) { result.hbmp = hbmp; result.width = w; result.height = h; }
		} else {
			// At/above 150% zoom a glyph stem already spans several device
			// pixels, so supersampling wouldn't help -- render straight.
			pix = fz_new_pixmap_from_page(ctx_, page, baseCtm, fz_device_rgb(ctx_), 0);
			int w = 0, h = 0;
			HBITMAP hbmp = pixmapToDIB(ctx_, pix, w, h);
			if (hbmp) { result.hbmp = hbmp; result.width = w; result.height = h; }
		}
	}
	fz_always(ctx_) {
		if (dev) fz_drop_device(ctx_, dev);
		if (pix) fz_drop_pixmap(ctx_, pix);
		if (page) fz_drop_page(ctx_, page);
	}
	fz_catch(ctx_) {
		// return empty on failure
	}
	return result;
}

PageBitmap PdfDocument::renderRegion(int index, float scale, int rotate, int rx0, int ry0, int rx1, int ry1)
{
	PageBitmap result;
	if (!ctx_ || !doc_ || !authed_) return result;
	if (index < 0 || index >= pageCount_) return result;
	if (scale <= 0.0f) return result;

	rotate = ((rotate % 360) + 360) % 360;
	if (rotate % 90 != 0) rotate = 0;

	std::lock_guard<std::recursive_mutex> lock(mutex_);
	fz_page* page = nullptr;
	fz_pixmap* pix = nullptr;
	fz_device* dev = nullptr;
	fz_try(ctx_) {
		page = fz_load_page(ctx_, doc_, index);

		// Same target box renderPage() computes, so a region here is exactly
		// the same pixels of the same render -- tiles cut from it butt together
		// with no seam (every pixel is computed independently of its neighbours).
		fz_matrix baseCtm = fz_pre_rotate(fz_scale(scale, scale), static_cast<float>(rotate));
		fz_irect targetBox = fz_round_rect(fz_transform_rect(fz_bound_page(ctx_, page), baseCtm));
		int targetW = std::max(1, targetBox.x1 - targetBox.x0);
		int targetH = std::max(1, targetBox.y1 - targetBox.y0);
		rx0 = std::max(0, std::min(rx0, targetW)); rx1 = std::max(rx0, std::min(rx1, targetW));
		ry0 = std::max(0, std::min(ry0, targetH)); ry1 = std::max(ry0, std::min(ry1, targetH));
		int rw = rx1 - rx0, rh = ry1 - ry0;
		if (rw > 0 && rh > 0) {
			fz_irect want = { targetBox.x0 + rx0, targetBox.y0 + ry0, targetBox.x0 + rx1, targetBox.y0 + ry1 };
			int w = 0, h = 0;
			HBITMAP hbmp = nullptr;
			if (scale < 1.5f) {
				// Supersample 2x and box-filter back down, as renderPage() does
				// (see its comment); the region is an exact 2x block of pixels.
				fz_irect ssBox = { want.x0 * 2, want.y0 * 2, want.x1 * 2, want.y1 * 2 };
				fz_matrix ctm = fz_pre_rotate(fz_scale(scale * 2.0f, scale * 2.0f), static_cast<float>(rotate));
				pix = fz_new_pixmap_with_bbox(ctx_, fz_device_rgb(ctx_), ssBox, nullptr, 0);
				fz_clear_pixmap_with_value(ctx_, pix, 0xFF);
				dev = fz_new_draw_device(ctx_, ctm, pix);
				fz_run_page(ctx_, page, dev, fz_identity, nullptr);
				fz_close_device(ctx_, dev);
				hbmp = pixmapToDIB(ctx_, pix, w, h, rw, rh);
			} else {
				pix = fz_new_pixmap_with_bbox(ctx_, fz_device_rgb(ctx_), want, nullptr, 0);
				fz_clear_pixmap_with_value(ctx_, pix, 0xFF);
				dev = fz_new_draw_device(ctx_, baseCtm, pix);
				fz_run_page(ctx_, page, dev, fz_identity, nullptr);
				fz_close_device(ctx_, dev);
				hbmp = pixmapToDIB(ctx_, pix, w, h);
			}
			if (hbmp) { result.hbmp = hbmp; result.width = w; result.height = h; }
		}
	}
	fz_always(ctx_) {
		if (dev) fz_drop_device(ctx_, dev);
		if (pix) fz_drop_pixmap(ctx_, pix);
		if (page) fz_drop_page(ctx_, page);
	}
	fz_catch(ctx_) {
		// return empty on failure
	}
	return result;
}

void PdfDocument::close()
{
	std::lock_guard<std::recursive_mutex> lock(mutex_);
	closeExternalFiles();
	if (ctx_ && doc_) { fz_drop_document(ctx_, doc_); }
	doc_ = nullptr;
	authed_ = false;
	isPdf_ = false;
	dirty_ = false;
	fullRewriteProbed_ = false;
	fullRewriteRisky_ = false;
	widgetBaseFontSize_.clear();
	pageCount_ = 0;
	sizes_.clear();
	bounds_.clear();
	openedPath_.clear();
	editFontObjs_.clear();
	editFontGids_.clear();
}

// --- Editing ---------------------------------------------------------------
namespace {

// Every caller passes a COLORREF (built via Win32's RGB() macro: R in the
// low byte, B in the high byte -- 0x00BBGGRR), not a packed 0xRRGGBB
// integer. Use GetRValue/GetGValue/GetBValue rather than manual shifts, or
// red and blue end up swapped in the saved PDF.
void colorToFloat(unsigned long rgb, float out[3])
{
	out[0] = GetRValue(rgb) / 255.0f;
	out[1] = GetGValue(rgb) / 255.0f;
	out[2] = GetBValue(rgb) / 255.0f;
}

fz_rect normRect(PageRectPt r)
{
	fz_rect out;
	out.x0 = std::min(r.x0, r.x1); out.x1 = std::max(r.x0, r.x1);
	out.y0 = std::min(r.y0, r.y1); out.y1 = std::max(r.y0, r.y1);
	return out;
}

// EXIF orientations 2/4/6/8 (MuPDF's numbering) are quarter turns, so the
// upright picture is the stored one with width and height swapped.
bool orientationSwapsAxes(uint8_t o) { return o != 0 && (o & 1) == 0; }

// The image's upright size in points, at its own encoded resolution (96 DPI
// when it carries none -- screenshots and most web images).
void imageDisplaySizePt(fz_context* ctx, fz_image* img, float& wPt, float& hPt)
{
	int xres = 0, yres = 0;
	fz_image_resolution(img, &xres, &yres);
	if (xres <= 0) xres = 96;
	if (yres <= 0) yres = 96;
	float w = img->w * 72.0f / xres, h = img->h * 72.0f / yres;
	if (orientationSwapsAxes(fz_image_orientation(ctx, img))) std::swap(w, h);
	wPt = w; hPt = h;
}

// Adds a Stamp annotation over `r` whose appearance is `img`, stretched to
// fill it and turned upright per its EXIF orientation. Throws on failure.
void createImageStampAnnot(fz_context* ctx, pdf_document* pdf, int page, fz_rect r, fz_image* img)
{
	pdf_page* pg = nullptr;
	pdf_annot* annot = nullptr;
	pdf_obj* imgRef = nullptr;
	pdf_obj* res = nullptr;
	fz_buffer* contents = nullptr;
	fz_try(ctx) {
		pg = pdf_load_page(ctx, pdf, page);
		annot = pdf_create_annot(ctx, pg, PDF_ANNOT_STAMP);
		pdf_set_annot_rect(ctx, annot, r);
		// Must print: a signature or pasted image has to show up on paper and
		// in every other viewer, not just on screen here.
		pdf_set_annot_flags(ctx, annot, PDF_ANNOT_IS_PRINT);

		float bw = r.x1 - r.x0, bh = r.y1 - r.y0;
		imgRef = pdf_add_image(ctx, pdf, img);
		res = pdf_new_dict(ctx, pdf, 1);
		pdf_obj* xobj = pdf_dict_put_dict(ctx, res, PDF_NAME(XObject), 1);
		pdf_dict_puts(ctx, xobj, "Im0", imgRef);
		// fz_image_orientation_matrix works in MuPDF's y-down image space;
		// conjugating it with a unit-square y-flip (F*O*F) expresses the same
		// turn in PDF's y-up image space, where "Do" draws row 0 at the top.
		fz_matrix flip = { 1, 0, 0, -1, 0, 1 };
		fz_matrix o = fz_concat(fz_concat(flip, fz_image_orientation_matrix(ctx, img)), flip);
		contents = fz_new_buffer(ctx, 96);
		// An image XObject always draws into the unit square of the current
		// transform, so this scales it to exactly fill the form's BBox --
		// which the viewer in turn maps onto the annotation's /Rect.
		fz_append_printf(ctx, contents, "q %g 0 0 %g 0 0 cm %g %g %g %g %g %g cm /Im0 Do Q",
			bw, bh, o.a, o.b, o.c, o.d, o.e, o.f);
		// Sets /AP /N directly (and marks the annotation as already
		// resynthesised), so do NOT follow this with pdf_update_annot --
		// that would hand the appearance back to MuPDF's own generator.
		pdf_set_annot_appearance(ctx, annot, "N", nullptr, fz_identity,
			fz_make_rect(0, 0, bw, bh), res, contents);
	}
	fz_always(ctx) {
		if (contents) fz_drop_buffer(ctx, contents);
		if (res) pdf_drop_obj(ctx, res);
		if (imgRef) pdf_drop_obj(ctx, imgRef);
		if (annot) pdf_drop_annot(ctx, annot);
		if (pg) fz_drop_page(ctx, reinterpret_cast<fz_page*>(pg));
	}
	fz_catch(ctx) { fz_rethrow(ctx); }
}

} // namespace

std::vector<PageRectPt> PdfDocument::textQuadsInRect(int page, PageRectPt rect)
{
	std::vector<PageRectPt> out;
	if (!ctx_ || !doc_ || !authed_) return out;
	if (page < 0 || page >= pageCount_) return out;

	std::lock_guard<std::recursive_mutex> lock(mutex_);
	fz_rect sel = normRect(rect);
	if (ocrEnabled_ && pageHasOcr(page)) {
		for (const PageChar& c : ocrChars(page)) {
			if (!c.unicode || c.unicode == L' ') continue;
			float cx = (c.quad.x0 + c.quad.x1) * 0.5f, cy = (c.quad.y0 + c.quad.y1) * 0.5f;
			if (cx >= sel.x0 && cx <= sel.x1 && cy >= sel.y0 && cy <= sel.y1) out.push_back(c.quad);
		}
		return out;
	}
	fz_page* pg = nullptr;
	fz_stext_page* stext = nullptr;
	fz_try(ctx_) {
		pg = fz_load_page(ctx_, doc_, page);
		fz_stext_options opts = {};
		stext = fz_new_stext_page_from_page(ctx_, pg, &opts);
		for (fz_stext_block* b = stext->first_block; b; b = b->next) {
			if (b->type != FZ_STEXT_BLOCK_TEXT) continue;
			for (fz_stext_line* ln = b->u.t.first_line; ln; ln = ln->next) {
				for (fz_stext_char* ch = ln->first_char; ch; ch = ch->next) {
					fz_rect cq = fz_rect_from_quad(ch->quad);
					float cx = (cq.x0 + cq.x1) * 0.5f, cy = (cq.y0 + cq.y1) * 0.5f;
					if (cx >= sel.x0 && cx <= sel.x1 && cy >= sel.y0 && cy <= sel.y1)
						out.push_back({ cq.x0, cq.y0, cq.x1, cq.y1 });
				}
			}
		}
	}
	fz_always(ctx_) {
		if (stext) fz_drop_stext_page(ctx_, stext);
		if (pg) fz_drop_page(ctx_, pg);
	}
	fz_catch(ctx_) {
		out.clear();
	}
	return out;
}

std::vector<PageChar> PdfDocument::pageChars(int page)
{
	std::vector<PageChar> out;
	if (!ctx_ || !doc_ || !authed_) return out;
	if (page < 0 || page >= pageCount_) return out;

	std::lock_guard<std::recursive_mutex> lock(mutex_);
	if (ocrEnabled_ && pageHasOcr(page)) return ocrChars(page);
	fz_page* pg = nullptr;
	fz_stext_page* stext = nullptr;
	fz_try(ctx_) {
		pg = fz_load_page(ctx_, doc_, page);
		fz_stext_options opts = {};
		stext = fz_new_stext_page_from_page(ctx_, pg, &opts);
		for (fz_stext_block* b = stext->first_block; b; b = b->next) {
			if (b->type != FZ_STEXT_BLOCK_TEXT) continue;
			for (fz_stext_line* ln = b->u.t.first_line; ln; ln = ln->next) {
				for (fz_stext_char* ch = ln->first_char; ch; ch = ch->next) {
					fz_rect cq = fz_rect_from_quad(ch->quad);
					PageChar pc;
					pc.quad = { cq.x0, cq.y0, cq.x1, cq.y1 };
					pc.unicode = ch->c;
					out.push_back(pc);
				}
				if (!out.empty()) out.back().lineBreakAfter = true;
			}
			if (!out.empty()) out.back().paragraphBreakAfter = true;
		}
	}
	fz_always(ctx_) {
		if (stext) fz_drop_stext_page(ctx_, stext);
		if (pg) fz_drop_page(ctx_, pg);
	}
	fz_catch(ctx_) {
		out.clear();
	}
	return out;
}

std::vector<LinkInfo> PdfDocument::pageLinks(int page)
{
	std::vector<LinkInfo> out;
	if (!ctx_ || !doc_ || !authed_) return out;
	if (page < 0 || page >= pageCount_) return out;

	std::lock_guard<std::recursive_mutex> lock(mutex_);
	fz_page* pg = nullptr;
	fz_link* links = nullptr;
	fz_try(ctx_) {
		pg = fz_load_page(ctx_, doc_, page);
		links = fz_load_links(ctx_, pg);
		for (fz_link* l = links; l; l = l->next) {
			if (!l->uri || !*l->uri) continue;
			LinkInfo info;
			info.rect = { l->rect.x0, l->rect.y0, l->rect.x1, l->rect.y1 };
			info.uri = l->uri;
			info.external = fz_is_external_link(ctx_, l->uri) != 0;
			if (!info.external) {
				fz_location loc = fz_resolve_link(ctx_, doc_, l->uri, nullptr, nullptr);
				info.targetPage = fz_page_number_from_location(ctx_, doc_, loc);
			}
			out.push_back(std::move(info));
		}
	}
	fz_always(ctx_) {
		if (links) fz_drop_link(ctx_, links);
		if (pg) fz_drop_page(ctx_, pg);
	}
	fz_catch(ctx_) {
		out.clear();
	}
	return out;
}

bool PdfDocument::addHighlight(int page, const std::vector<PageRectPt>& quads,
	unsigned long color, float opacity, std::string& err)
{
	if (quads.empty()) { err = "no text selected"; return false; }
	pdf_document* pdf = ctx_ && doc_ ? pdf_document_from_fz_document(ctx_, doc_) : nullptr;
	if (!pdf) { err = "not a PDF"; return false; }

	std::lock_guard<std::recursive_mutex> lock(mutex_);
	pdf_page* pg = nullptr;
	pdf_annot* annot = nullptr;
	bool ok = false;
	fz_try(ctx_) {
		pg = pdf_load_page(ctx_, pdf, page);
		annot = pdf_create_annot(ctx_, pg, PDF_ANNOT_HIGHLIGHT);
		float col[3]; colorToFloat(color, col);
		pdf_set_annot_color(ctx_, annot, 3, col);
		pdf_set_annot_opacity(ctx_, annot, opacity);
		for (const auto& q : quads)
			pdf_add_annot_quad_point(ctx_, annot, fz_quad_from_rect(normRect(q)));
		pdf_update_annot(ctx_, annot);
		ok = true;
	}
	fz_always(ctx_) {
		if (annot) pdf_drop_annot(ctx_, annot);
		if (pg) fz_drop_page(ctx_, reinterpret_cast<fz_page*>(pg));
	}
	fz_catch(ctx_) {
		err = fz_caught_message(ctx_); ok = false;
	}
	if (ok) dirty_ = true;
	return ok;
}

bool PdfDocument::addInk(int page, const std::vector<std::vector<PagePointF>>& strokes,
	unsigned long color, float widthPt, std::string& err)
{
	bool hasPoints = false;
	for (const auto& s : strokes) if (!s.empty()) { hasPoints = true; break; }
	if (!hasPoints) { err = "empty stroke"; return false; }
	pdf_document* pdf = ctx_ && doc_ ? pdf_document_from_fz_document(ctx_, doc_) : nullptr;
	if (!pdf) { err = "not a PDF"; return false; }

	std::lock_guard<std::recursive_mutex> lock(mutex_);
	pdf_page* pg = nullptr;
	pdf_annot* annot = nullptr;
	bool ok = false;
	fz_try(ctx_) {
		pg = pdf_load_page(ctx_, pdf, page);
		annot = pdf_create_annot(ctx_, pg, PDF_ANNOT_INK);
		float col[3]; colorToFloat(color, col);
		pdf_set_annot_color(ctx_, annot, 3, col);
		pdf_set_annot_border_width(ctx_, annot, widthPt);
		for (const auto& stroke : strokes) {
			if (stroke.empty()) continue;
			pdf_add_annot_ink_list_stroke(ctx_, annot);
			for (const auto& p : stroke) {
				fz_point pt = { p.x, p.y };
				pdf_add_annot_ink_list_stroke_vertex(ctx_, annot, pt);
			}
		}
		pdf_update_annot(ctx_, annot);
		ok = true;
	}
	fz_always(ctx_) {
		if (annot) pdf_drop_annot(ctx_, annot);
		if (pg) fz_drop_page(ctx_, reinterpret_cast<fz_page*>(pg));
	}
	fz_catch(ctx_) {
		err = fz_caught_message(ctx_); ok = false;
	}
	if (ok) dirty_ = true;
	return ok;
}

namespace {

// MuPDF's appearance layout starts a new line on EITHER '\r' or '\n' and
// resumes at the very next character, so a CRLF pair (what a Win32 multi-line
// EDIT hands back) lays out as two breaks -- one typed newline would render as
// a blank line, pushing the rest of the text down and out of the box, which
// clips its contents. Store one break character per line instead.
std::string normalizeNewlines(const std::string& s)
{
	std::string out;
	out.reserve(s.size());
	for (size_t i = 0; i < s.size(); ++i) {
		if (s[i] == '\r' && i + 1 < s.size() && s[i + 1] == '\n') continue;
		out += (s[i] == '\r') ? '\n' : s[i];
	}
	return out;
}

} // namespace

// ---------------------------------------------------------------------------
// Strike-out lines: the marks clerks draw over a section that doesn't apply
// (a Z or inverted Z, a single line, or rows/columns of lines). Stored as a
// Stamp annotation whose appearance is the vector lines, marked with custom
// /PDFastStrike (line width) and /PDFastStrikeShape keys. Resizing
// REGENERATES the appearance at the new size rather than letting a viewer
// stretch it, so the line thickness stays what was chosen however wide or
// tall the box gets, and row/column counts follow the box.
// ---------------------------------------------------------------------------
std::vector<StrikeSeg> StrikeSegments(int shape, float w, float h, float lw)
{
	std::vector<StrikeSeg> s;
	// Inset by half the width so round caps stay inside the box.
	const float m = std::min(lw * 0.5f, std::min(w, h) * 0.5f);
	const float xl = m, xr = w - m, yt = m, yb = h - m; // y-down, top edge is yt
	switch (shape) {
	case kStrikeZ:
		s = { { xl, yt, xr, yt }, { xr, yt, xl, yb }, { xl, yb, xr, yb } };
		break;
	case kStrikeStraight: s = { { xl, (yt + yb) * 0.5f, xr, (yt + yb) * 0.5f } }; break;
	case kStrikeLine:   s = { { xl, yt, xr, yb } }; break;
	case kStrikeLineUp: s = { { xl, yb, xr, yt } }; break;
	case kStrikeHorizontal: {
		// Evenly spaced from the top edge to the bottom edge, about one every
		// kStrikeGapPt; a box too thin for two gets a single mid-height line.
		const float inner = yb - yt;
		const int n = std::clamp(static_cast<int>(std::lround(inner / kStrikeGapPt)) + 1, 1, 200);
		for (int i = 0; i < n; ++i) {
			float y = n == 1 ? (yt + yb) * 0.5f : yt + inner * i / (n - 1);
			s.push_back({ xl, y, xr, y });
		}
		break;
	}
	case kStrikeVertical: {
		const float inner = xr - xl;
		const int n = std::clamp(static_cast<int>(std::lround(inner / kStrikeGapPt)) + 1, 1, 200);
		for (int i = 0; i < n; ++i) {
			float x = n == 1 ? (xl + xr) * 0.5f : xl + inner * i / (n - 1);
			s.push_back({ x, yt, x, yb });
		}
		break;
	}
	default: // kStrikeInvertedZ: top, diagonal top-left to bottom-right, bottom
		s = { { xl, yt, xr, yt }, { xl, yt, xr, yb }, { xl, yb, xr, yb } };
		break;
	}
	return s;
}

namespace {

constexpr const char* kStrikeKey = "PDFastStrike";            // real: line width (pt); marks a strike-out
constexpr const char* kStrikeShapeKey = "PDFastStrikeShape";   // int: StrikeShape (absent = inverted Z)

void writeStrikeAppearance(fz_context* ctx, pdf_document* pdf, pdf_annot* annot,
	float w, float h, float lw, int shape, const float rgb[3])
{
	fz_buffer* contents = nullptr;
	pdf_obj* res = nullptr;
	fz_var(contents);
	fz_var(res);
	fz_try(ctx) {
		contents = fz_new_buffer(ctx, 512);
		fz_append_printf(ctx, contents, "q %g %g %g RG %g w 1 J 1 j ", rgb[0], rgb[1], rgb[2], lw);
		for (const StrikeSeg& s : StrikeSegments(shape, w, h, lw)) // y-down -> PDF y-up
			fz_append_printf(ctx, contents, "%g %g m %g %g l S ", s.x0, h - s.y0, s.x1, h - s.y1);
		fz_append_string(ctx, contents, "Q");
		res = pdf_new_dict(ctx, pdf, 1);
		// Sets /AP /N directly (see createImageStampAnnot): do NOT follow with
		// pdf_update_annot, which would regenerate a generic rubber stamp.
		pdf_set_annot_appearance(ctx, annot, "N", nullptr, fz_identity, fz_make_rect(0, 0, w, h), res, contents);
	}
	fz_always(ctx) {
		if (contents) fz_drop_buffer(ctx, contents);
		if (res) pdf_drop_obj(ctx, res);
	}
	fz_catch(ctx) { fz_rethrow(ctx); }
}

int strikeShapeOf(fz_context* ctx, pdf_annot* a)
{
	pdf_obj* o = pdf_dict_gets(ctx, pdf_annot_obj(ctx, a), kStrikeShapeKey);
	return o ? pdf_to_int(ctx, o) : kStrikeInvertedZ;
}

// Distance from p to the segment a-b.
float distToSegment(float px, float py, float ax, float ay, float bx, float by)
{
	float dx = bx - ax, dy = by - ay;
	float len2 = dx * dx + dy * dy;
	float t = len2 > 0 ? ((px - ax) * dx + (py - ay) * dy) / len2 : 0.0f;
	t = std::clamp(t, 0.0f, 1.0f);
	float cx = ax + t * dx - px, cy = ay + t * dy - py;
	return std::sqrt(cx * cx + cy * cy);
}

// A strike-out only "is there" where its lines are, not across the whole box:
// the box usually sits over form fields and text that must stay clickable.
bool strikeLineHit(const AnnotInfo& a, float px, float py)
{
	float tol = std::max(4.0f, a.strikeWidth * 0.5f + 3.0f);
	const PageRectPt& r = a.rect;
	for (const StrikeSeg& s : StrikeSegments(a.strikeShape, r.x1 - r.x0, r.y1 - r.y0, a.strikeWidth))
		if (distToSegment(px, py, r.x0 + s.x0, r.y0 + s.y0, r.x0 + s.x1, r.y0 + s.y1) <= tol) return true;
	return false;
}

} // namespace

bool PdfDocument::addStrikeLines(int page, PageRectPt rect, unsigned long color, float widthPt, int shape, std::string& err)
{
	pdf_document* pdf = ctx_ && doc_ ? pdf_document_from_fz_document(ctx_, doc_) : nullptr;
	if (!pdf) { err = "not a PDF"; return false; }
	fz_rect r = normRect(rect);
	if (r.x1 - r.x0 < 2.0f || r.y1 - r.y0 < 2.0f) { err = "area too small"; return false; }
	if (shape < 0 || shape >= kStrikeShapeCount) shape = kStrikeInvertedZ;

	std::lock_guard<std::recursive_mutex> lock(mutex_);
	pdf_page* pg = nullptr;
	pdf_annot* annot = nullptr;
	bool ok = false;
	fz_try(ctx_) {
		pg = pdf_load_page(ctx_, pdf, page);
		annot = pdf_create_annot(ctx_, pg, PDF_ANNOT_STAMP);
		pdf_set_annot_rect(ctx_, annot, r);
		pdf_set_annot_flags(ctx_, annot, PDF_ANNOT_IS_PRINT); // must show on paper too
		float col[3]; colorToFloat(color, col);
		pdf_set_annot_color(ctx_, annot, 3, col);
		float lw = std::clamp(widthPt, 0.25f, 24.0f);
		pdf_dict_puts_drop(ctx_, pdf_annot_obj(ctx_, annot), kStrikeKey, pdf_new_real(ctx_, lw));
		pdf_dict_puts_drop(ctx_, pdf_annot_obj(ctx_, annot), kStrikeShapeKey, pdf_new_int(ctx_, shape));
		writeStrikeAppearance(ctx_, pdf, annot, r.x1 - r.x0, r.y1 - r.y0, lw, shape, col);
		ok = true;
	}
	fz_always(ctx_) {
		if (annot) pdf_drop_annot(ctx_, annot);
		if (pg) fz_drop_page(ctx_, reinterpret_cast<fz_page*>(pg));
	}
	fz_catch(ctx_) { err = fz_caught_message(ctx_); ok = false; }
	if (ok) dirty_ = true;
	return ok;
}

bool PdfDocument::addTextBox(int page, PageRectPt rect, const std::string& utf8,
	const std::string& font, float sizePt, unsigned long color, std::string& err)
{
	pdf_document* pdf = ctx_ && doc_ ? pdf_document_from_fz_document(ctx_, doc_) : nullptr;
	if (!pdf) { err = "not a PDF"; return false; }

	std::lock_guard<std::recursive_mutex> lock(mutex_);
	const std::string contents = normalizeNewlines(utf8);
	pdf_page* pg = nullptr;
	pdf_annot* annot = nullptr;
	bool ok = false;
	fz_try(ctx_) {
		pg = pdf_load_page(ctx_, pdf, page);
		annot = pdf_create_annot(ctx_, pg, PDF_ANNOT_FREE_TEXT);
		pdf_set_annot_rect(ctx_, annot, normRect(rect));
		float col[3]; colorToFloat(color, col);
		const char* f = font.empty() ? "Helv" : font.c_str();
		pdf_set_annot_default_appearance(ctx_, annot, f, sizePt, 3, col);
		pdf_set_annot_contents(ctx_, annot, contents.c_str());
		pdf_update_annot(ctx_, annot);
		ok = true;
	}
	fz_always(ctx_) {
		if (annot) pdf_drop_annot(ctx_, annot);
		if (pg) fz_drop_page(ctx_, reinterpret_cast<fz_page*>(pg));
	}
	fz_catch(ctx_) {
		err = fz_caught_message(ctx_); ok = false;
	}
	if (ok) dirty_ = true;
	return ok;
}

namespace {

// The base-14 face MuPDF's appearance generator resolves a /DA font name to
// (mirrors full_font_name() in pdf-appearance.c -- anything unknown is
// Helvetica).
const char* base14ForDA(const std::string& name)
{
	if (name == "Cour") return "Courier";
	if (name == "TiRo") return "Times-Roman";
	if (name == "Symb") return "Symbol";
	if (name == "ZaDb") return "ZapfDingbats";
	return "Helvetica";
}

// Advance of one codepoint in multiples of the font size, mirroring MuPDF's
// text walk (next_text_walk in pdf-appearance.c): every non-CJK character is
// measured with the base-14 font's own glyph advance -- including Greek and
// Cyrillic, which are written with a different font but measured with this
// one -- while CJK is treated as full width.
float codepointAdvance(fz_context* ctx, fz_font* font, int u)
{
	if ((u >= 0x1100 && u <= 0x11FF) || (u >= 0x2E80 && u <= 0xD7FF) ||
		(u >= 0xF900 && u <= 0xFAFF) || (u >= 0x20000 && u <= 0x3FFFF))
		return 1.0f;
	return fz_advance_glyph(ctx, font, fz_encode_character(ctx, font, u), 0);
}

} // namespace

PageSizePt PdfDocument::measureFreeText(const std::string& utf8, const std::string& font,
	float sizePt, float maxWidthPt) const
{
	PageSizePt out;
	if (!ctx_ || sizePt <= 0) return out;

	std::lock_guard<std::recursive_mutex> lock(mutex_);
	fz_font* f = nullptr;
	fz_try(ctx_) { f = fz_new_base14_font(ctx_, base14ForDA(font)); }
	fz_catch(ctx_) { return out; }

	// Greedy word-wrap identical to break_string(): a line is only broken at
	// the last space seen once the running width passes the limit, so a line
	// survives intact exactly while its full width stays within maxWidthPt.
	float widest = 0.0f;
	int lines = 0;
	float x = 0.0f;      // width of the current line so far
	float spaceX = 0.0f; // width up to (not including) the last space on it
	bool haveSpace = false;
	const std::string text = normalizeNewlines(utf8); // as addTextBox will store it
	fz_try(ctx_) {
		const float spaceAdv = codepointAdvance(ctx_, f, ' ') * sizePt;
		const char* p = text.c_str();
		while (*p) {
			int u = 0;
			p += fz_chartorune(&u, p);
			if (u == '\n' || u == '\r') {
				widest = std::max(widest, x);
				++lines;
				x = spaceX = 0.0f;
				haveSpace = false;
				continue;
			}
			if (u == ' ') { haveSpace = true; spaceX = x; }
			x += codepointAdvance(ctx_, f, u) * sizePt;
			if (haveSpace && maxWidthPt > 0 && x > maxWidthPt) {
				// Break at that space: the line keeps everything before it,
				// and whatever came after it moves down with us.
				widest = std::max(widest, spaceX);
				++lines;
				x = std::max(0.0f, x - spaceX - spaceAdv);
				spaceX = 0.0f;
				haveSpace = false;
			}
		}
		widest = std::max(widest, x); // trailing (or only) line
		++lines;
	}
	fz_always(ctx_) { fz_drop_font(ctx_, f); }
	fz_catch(ctx_) { return out; }

	// Line n's baseline sits 0.8*size below the box top plus n*1.2*size; the
	// box also clips its contents, so a full 1.2*size line box per line is
	// what keeps descenders on the last line from being cut off.
	out.w = widest;
	out.h = std::max(1, lines) * 1.2f * sizePt;
	return out;
}

bool PdfDocument::addImageStamp(int page, PageRectPt rect, const unsigned char* bgra,
	int w, int h, std::string& err)
{
	if (!bgra || w <= 0 || h <= 0) { err = "empty image"; return false; }
	pdf_document* pdf = ctx_ && doc_ ? pdf_document_from_fz_document(ctx_, doc_) : nullptr;
	if (!pdf) { err = "not a PDF"; return false; }
	fz_rect r = normRect(rect);
	if (r.x1 - r.x0 < 1.0f || r.y1 - r.y0 < 1.0f) { err = "target area too small"; return false; }

	std::lock_guard<std::recursive_mutex> lock(mutex_);
	fz_pixmap* pix = nullptr;
	fz_image* img = nullptr;
	bool ok = false;
	fz_try(ctx_) {
		// MuPDF pixmaps with an alpha channel are premultiplied, same as the
		// incoming GDI+ PARGB buffer, so only the component ORDER differs
		// (BGRA -> RGBA). pdf_add_image then splits the alpha back out into an
		// /SMask and un-premultiplies the color planes itself.
		pix = fz_new_pixmap(ctx_, fz_device_rgb(ctx_), w, h, nullptr, 1);
		for (int y = 0; y < h; ++y) {
			const unsigned char* src = bgra + static_cast<size_t>(y) * w * 4;
			unsigned char* dst = pix->samples + static_cast<size_t>(y) * pix->stride;
			for (int x = 0; x < w; ++x) {
				dst[0] = src[2]; dst[1] = src[1]; dst[2] = src[0]; dst[3] = src[3];
				src += 4; dst += 4;
			}
		}
		img = fz_new_image_from_pixmap(ctx_, pix, nullptr);
		createImageStampAnnot(ctx_, pdf, page, r, img);
		ok = true;
	}
	fz_always(ctx_) {
		if (img) fz_drop_image(ctx_, img);
		if (pix) fz_drop_pixmap(ctx_, pix);
	}
	fz_catch(ctx_) {
		err = fz_caught_message(ctx_); ok = false;
	}
	if (ok) dirty_ = true;
	return ok;
}

bool PdfDocument::encodedImageSizePt(const std::vector<unsigned char>& bytes, float& wPt, float& hPt,
	std::string& err)
{
	if (bytes.empty()) { err = "empty image"; return false; }
	if (!ctx_) { err = "no context"; return false; }
	std::lock_guard<std::recursive_mutex> lock(mutex_);
	fz_buffer* buf = nullptr;
	fz_image* img = nullptr;
	bool ok = false;
	fz_try(ctx_) {
		buf = fz_new_buffer_from_copied_data(ctx_, bytes.data(), bytes.size());
		img = fz_new_image_from_buffer(ctx_, buf);
		imageDisplaySizePt(ctx_, img, wPt, hPt);
		ok = wPt > 0 && hPt > 0;
		if (!ok) err = "image has no size";
	}
	fz_always(ctx_) {
		if (img) fz_drop_image(ctx_, img);
		if (buf) fz_drop_buffer(ctx_, buf);
	}
	fz_catch(ctx_) { err = fz_caught_message(ctx_); ok = false; }
	return ok;
}

bool PdfDocument::addEncodedImageStamp(int page, PageRectPt rect, const std::vector<unsigned char>& bytes,
	std::string& err)
{
	if (bytes.empty()) { err = "empty image"; return false; }
	pdf_document* pdf = ctx_ && doc_ ? pdf_document_from_fz_document(ctx_, doc_) : nullptr;
	if (!pdf) { err = "not a PDF"; return false; }
	fz_rect r = normRect(rect);
	if (r.x1 - r.x0 < 1.0f || r.y1 - r.y0 < 1.0f) { err = "target area too small"; return false; }

	std::lock_guard<std::recursive_mutex> lock(mutex_);
	fz_buffer* buf = nullptr;
	fz_image* img = nullptr;
	bool ok = false;
	fz_try(ctx_) {
		// Kept in its original encoding: pdf_add_image passes a JPEG through
		// as-is (DCTDecode) and turns a PNG's alpha into an /SMask, so a photo
		// isn't bloated into raw pixels and a transparent logo stays transparent.
		buf = fz_new_buffer_from_copied_data(ctx_, bytes.data(), bytes.size());
		img = fz_new_image_from_buffer(ctx_, buf);
		createImageStampAnnot(ctx_, pdf, page, r, img);
		ok = true;
	}
	fz_always(ctx_) {
		if (img) fz_drop_image(ctx_, img);
		if (buf) fz_drop_buffer(ctx_, buf);
	}
	fz_catch(ctx_) { err = fz_caught_message(ctx_); ok = false; }
	if (ok) dirty_ = true;
	return ok;
}

bool PdfDocument::addRedaction(int page, PageRectPt rect, std::string& err)
{
	pdf_document* pdf = ctx_ && doc_ ? pdf_document_from_fz_document(ctx_, doc_) : nullptr;
	if (!pdf) { err = "not a PDF"; return false; }

	std::lock_guard<std::recursive_mutex> lock(mutex_);
	pdf_page* pg = nullptr;
	pdf_annot* annot = nullptr;
	bool ok = false;
	fz_try(ctx_) {
		pg = pdf_load_page(ctx_, pdf, page);
		annot = pdf_create_annot(ctx_, pg, PDF_ANNOT_REDACT);
		pdf_set_annot_rect(ctx_, annot, normRect(rect));
		// Redact annotations don't support an interior/fill color (only a
		// border color) -- pdf_set_annot_interior_color throws for this
		// subtype. The box fill itself (black or white, whichever the redact
		// bar has selected) is drawn by applyRedactions() at apply time;
		// before that, the border is the only visual cue this app draws for
		// a pending mark.
		float black[3] = { 0.0f, 0.0f, 0.0f };
		pdf_set_annot_color(ctx_, annot, 3, black);
		pdf_update_annot(ctx_, annot);
		ok = true;
	}
	fz_always(ctx_) {
		if (annot) pdf_drop_annot(ctx_, annot);
		if (pg) fz_drop_page(ctx_, reinterpret_cast<fz_page*>(pg));
	}
	fz_catch(ctx_) {
		err = fz_caught_message(ctx_); ok = false;
	}
	if (ok) dirty_ = true;
	return ok;
}

namespace {

WidgetInfo describeWidget(fz_context* ctx, pdf_annot* w, int idx)
{
	WidgetInfo info;
	fz_rect r = pdf_bound_widget(ctx, w);
	info.index = idx;
	info.rect = { r.x0, r.y0, r.x1, r.y1 };
	switch (pdf_widget_type(ctx, w)) {
	case PDF_WIDGET_TYPE_TEXT: info.kind = WidgetKind::Text; break;
	case PDF_WIDGET_TYPE_CHECKBOX: info.kind = WidgetKind::Checkbox; break;
	case PDF_WIDGET_TYPE_RADIOBUTTON: info.kind = WidgetKind::Radio; break;
	case PDF_WIDGET_TYPE_COMBOBOX: info.kind = WidgetKind::Combo; break;
	case PDF_WIDGET_TYPE_LISTBOX: info.kind = WidgetKind::ListBox; break;
	case PDF_WIDGET_TYPE_BUTTON: info.kind = WidgetKind::Button; break;
	case PDF_WIDGET_TYPE_SIGNATURE: info.kind = WidgetKind::Signature; break;
	default: info.kind = WidgetKind::None; break;
	}
	const char* val = pdf_annot_field_value(ctx, w);
	if (val) info.value = val;
	if (info.kind == WidgetKind::Text)
		info.multiline = (pdf_annot_field_flags(ctx, w) & PDF_TX_FIELD_IS_MULTILINE) != 0;
	if (info.kind == WidgetKind::Combo || info.kind == WidgetKind::ListBox) {
		int n = pdf_choice_widget_options(ctx, w, 0, nullptr);
		if (n > 0) {
			std::vector<const char*> opts(n);
			pdf_choice_widget_options(ctx, w, 0, opts.data());
			for (int i = 0; i < n; ++i) if (opts[i]) info.options.push_back(opts[i]);
		}
	}
	return info;
}

std::wstring toWide(const std::string& utf8)
{
	if (utf8.empty()) return {};
	int wn = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, nullptr, 0);
	if (wn <= 0) return {};
	std::wstring w(static_cast<size_t>(wn - 1), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, w.data(), wn);
	return w;
}

// Rough GDI-measured width, in PDF points, of `text` set at `sizePt`. Uses
// Arial as a metrically-close stand-in for Helvetica (MuPDF's "Helv" base-14
// alias, what the overwhelming majority of real-world form fields use) --
// this is a shrink-to-fit decision, not meant to be pixel-exact.
float measureTextWidthPt(const std::wstring& text, float sizePt)
{
	if (text.empty()) return 0.0f;
	constexpr int kRefDpi = 96;
	HDC dc = GetDC(nullptr);
	LOGFONTW lf = {};
	lf.lfHeight = -MulDiv(std::max(1, static_cast<int>(std::lround(sizePt))), kRefDpi, 72);
	lf.lfWeight = FW_NORMAL;
	lf.lfCharSet = DEFAULT_CHARSET;
	wcscpy_s(lf.lfFaceName, L"Arial");
	HFONT f = CreateFontIndirectW(&lf);
	HFONT old = static_cast<HFONT>(SelectObject(dc, f));
	SIZE sz{};
	GetTextExtentPoint32W(dc, text.c_str(), static_cast<int>(text.size()), &sz);
	SelectObject(dc, old);
	DeleteObject(f);
	ReleaseDC(nullptr, dc);
	return sz.cx * 72.0f / kRefDpi;
}

} // namespace

void PdfDocument::autoFitTextWidgetFontSize(pdf_annot* w, int page, int widgetIndex, const std::string& utf8)
{
	// MuPDF's own appearance generator already does a correct shrink-to-fit
	// for single-line fields whose DA font size is 0 ("auto", per spec) --
	// see write_variable_text() in pdf-appearance.c, which measures the text
	// with the real embedded font and solves for the size that exactly fills
	// the box width. Multiline/comb fields are a different story: multiline
	// auto-size always falls back to a fixed 12pt there (no fit computation
	// at all) and comb fields are fixed-width cells by design -- neither is
	// this bug (a FIXED nonzero DA size silently clipping the box's own
	// render-time clip rect), so leave both alone rather than fighting
	// MuPDF's own behavior for them.
	int ff = pdf_annot_field_flags(ctx_, w);
	if (ff & (PDF_TX_FIELD_IS_MULTILINE | PDF_TX_FIELD_IS_COMB)) return;

	const char* font = nullptr;
	float size = 0.0f, color[4] = {};
	int n = 0;
	pdf_annot_default_appearance(ctx_, w, &font, &size, &n, color);
	if (size <= 0) return; // already auto -- MuPDF fits this on its own

	// Fit FROM the field's size the first time this session touches it, not
	// from whatever it may already have been shrunk to by an earlier edit --
	// otherwise typing a long value then deleting it back down to something
	// short would leave the font permanently small.
	long long key = (static_cast<long long>(page) << 32) | static_cast<unsigned>(widgetIndex);
	auto it = widgetBaseFontSize_.find(key);
	float base = it != widgetBaseFontSize_.end() ? it->second : size;
	if (it == widgetBaseFontSize_.end()) widgetBaseFontSize_[key] = base;

	fz_rect r = pdf_bound_widget(ctx_, w);
	constexpr float kPad = 4.0f; // rough border/padding allowance
	float avail = std::max(1.0f, (r.x1 - r.x0) - kPad);

	std::wstring wtext = toWide(utf8);
	constexpr float kFloor = 4.0f;
	float fitted = base;
	while (fitted > kFloor && measureTextWidthPt(wtext, fitted) > avail)
		fitted -= 0.5f;

	if (fitted != size)
		pdf_set_annot_default_appearance(ctx_, w, font, fitted, n, color);
}

std::vector<WidgetInfo> PdfDocument::pageWidgets(int page)
{
	std::vector<WidgetInfo> out;
	pdf_document* pdf = ctx_ && doc_ ? pdf_document_from_fz_document(ctx_, doc_) : nullptr;
	if (!pdf) return out;

	std::lock_guard<std::recursive_mutex> lock(mutex_);
	pdf_page* pg = nullptr;
	fz_try(ctx_) {
		pg = pdf_load_page(ctx_, pdf, page);
		int idx = 0;
		for (pdf_annot* w = pdf_first_widget(ctx_, pg); w; w = pdf_next_widget(ctx_, w), ++idx) {
			if (pdf_widget_type(ctx_, w) == PDF_WIDGET_TYPE_SIGNATURE) continue;
			out.push_back(describeWidget(ctx_, w, idx));
		}
	}
	fz_always(ctx_) { if (pg) fz_drop_page(ctx_, reinterpret_cast<fz_page*>(pg)); }
	fz_catch(ctx_) { out.clear(); }
	return out;
}

WidgetInfo PdfDocument::widgetAt(int page, PagePointF pt)
{
	WidgetInfo info;
	pdf_document* pdf = ctx_ && doc_ ? pdf_document_from_fz_document(ctx_, doc_) : nullptr;
	if (!pdf) return info;

	std::lock_guard<std::recursive_mutex> lock(mutex_);
	pdf_page* pg = nullptr;
	fz_try(ctx_) {
		pg = pdf_load_page(ctx_, pdf, page);
		int idx = 0;
		for (pdf_annot* w = pdf_first_widget(ctx_, pg); w; w = pdf_next_widget(ctx_, w), ++idx) {
			fz_rect r = pdf_bound_widget(ctx_, w);
			if (pt.x < r.x0 || pt.x > r.x1 || pt.y < r.y0 || pt.y > r.y1) continue;
			info = describeWidget(ctx_, w, idx);
			break;
		}
	}
	fz_always(ctx_) {
		if (pg) fz_drop_page(ctx_, reinterpret_cast<fz_page*>(pg));
	}
	fz_catch(ctx_) {
		info = WidgetInfo{};
	}
	return info;
}

namespace {
// Walk to the widget at `index` on an already-loaded page.
pdf_annot* widgetByIndex(fz_context* ctx, pdf_page* pg, int index)
{
	int i = 0;
	for (pdf_annot* w = pdf_first_widget(ctx, pg); w; w = pdf_next_widget(ctx, w), ++i)
		if (i == index) return w;
	return nullptr;
}
} // namespace

bool PdfDocument::setTextWidget(int page, int widgetIndex, const std::string& utf8, std::string& err)
{
	pdf_document* pdf = ctx_ && doc_ ? pdf_document_from_fz_document(ctx_, doc_) : nullptr;
	if (!pdf) { err = "not a PDF"; return false; }
	std::lock_guard<std::recursive_mutex> lock(mutex_);
	pdf_page* pg = nullptr;
	bool ok = false;
	fz_try(ctx_) {
		pg = pdf_load_page(ctx_, pdf, page);
		pdf_annot* w = widgetByIndex(ctx_, pg, widgetIndex);
		if (w) {
			autoFitTextWidgetFontSize(w, page, widgetIndex, utf8);
			pdf_set_text_field_value(ctx_, w, utf8.c_str());
			pdf_update_annot(ctx_, w);
			ok = true;
		}
	}
	fz_always(ctx_) { if (pg) fz_drop_page(ctx_, reinterpret_cast<fz_page*>(pg)); }
	fz_catch(ctx_) { err = fz_caught_message(ctx_); ok = false; }
	if (ok) dirty_ = true;
	return ok;
}

bool PdfDocument::toggleWidget(int page, int widgetIndex, std::string& err)
{
	pdf_document* pdf = ctx_ && doc_ ? pdf_document_from_fz_document(ctx_, doc_) : nullptr;
	if (!pdf) { err = "not a PDF"; return false; }
	std::lock_guard<std::recursive_mutex> lock(mutex_);
	pdf_page* pg = nullptr;
	bool ok = false;
	fz_try(ctx_) {
		pg = pdf_load_page(ctx_, pdf, page);
		pdf_annot* w = widgetByIndex(ctx_, pg, widgetIndex);
		if (w) { pdf_toggle_widget(ctx_, w); pdf_update_annot(ctx_, w); ok = true; }
	}
	fz_always(ctx_) { if (pg) fz_drop_page(ctx_, reinterpret_cast<fz_page*>(pg)); }
	fz_catch(ctx_) { err = fz_caught_message(ctx_); ok = false; }
	if (ok) dirty_ = true;
	return ok;
}

bool PdfDocument::setChoiceWidget(int page, int widgetIndex, const std::string& value, std::string& err)
{
	pdf_document* pdf = ctx_ && doc_ ? pdf_document_from_fz_document(ctx_, doc_) : nullptr;
	if (!pdf) { err = "not a PDF"; return false; }
	std::lock_guard<std::recursive_mutex> lock(mutex_);
	pdf_page* pg = nullptr;
	bool ok = false;
	fz_try(ctx_) {
		pg = pdf_load_page(ctx_, pdf, page);
		pdf_annot* w = widgetByIndex(ctx_, pg, widgetIndex);
		if (w) {
			const char* v = value.c_str();
			pdf_choice_widget_set_value(ctx_, w, 1, &v);
			pdf_update_annot(ctx_, w);
			ok = true;
		}
	}
	fz_always(ctx_) { if (pg) fz_drop_page(ctx_, reinterpret_cast<fz_page*>(pg)); }
	fz_catch(ctx_) { err = fz_caught_message(ctx_); ok = false; }
	if (ok) dirty_ = true;
	return ok;
}

namespace {

AnnotInfo describeAnnot(fz_context* ctx, pdf_annot* a, int idx)
{
	AnnotInfo info;
	info.index = idx;
	fz_rect r = pdf_bound_annot(ctx, a);
	info.rect = { r.x0, r.y0, r.x1, r.y1 };
	switch (pdf_annot_type(ctx, a)) {
	case PDF_ANNOT_FREE_TEXT: {
		info.kind = AnnotKind::FreeText;
		const char* c = pdf_annot_contents(ctx, a);
		if (c) info.contents = c;
		const char* font = nullptr; float size = 12.0f; int n = 0; float col[4] = {};
		pdf_annot_default_appearance(ctx, a, &font, &size, &n, col);
		info.fontSize = size;
		info.font = font ? font : "Helv";
		// Build a proper COLORREF (RGB() macro layout) to match what
		// colorToFloat() expects back on the way in -- not a packed
		// 0xRRGGBB integer, which would swap red and blue for every
		// caller that treats info.color as a COLORREF (e.g. textColor_).
		if (n >= 3) info.color = RGB(static_cast<int>(col[0] * 255),
			static_cast<int>(col[1] * 255), static_cast<int>(col[2] * 255));
		break;
	}
	case PDF_ANNOT_HIGHLIGHT: info.kind = AnnotKind::Highlight; break;
	case PDF_ANNOT_INK: info.kind = AnnotKind::Ink; break;
	case PDF_ANNOT_STAMP: {
		info.kind = AnnotKind::Stamp;
		pdf_obj* sk = pdf_dict_gets(ctx, pdf_annot_obj(ctx, a), kStrikeKey);
		if (sk) { info.strike = true; info.strikeWidth = pdf_to_real(ctx, sk); info.strikeShape = strikeShapeOf(ctx, a); }
		break;
	}
	default: info.kind = AnnotKind::Other; break;
	}
	return info;
}

// Walk to the annotation at `index` on an already-loaded page (mirrors
// widgetByIndex, but over pdf_first_annot/pdf_next_annot).
pdf_annot* annotByIndex(fz_context* ctx, pdf_page* pg, int index)
{
	int i = 0;
	for (pdf_annot* a = pdf_first_annot(ctx, pg); a; a = pdf_next_annot(ctx, a), ++i)
		if (i == index) return a;
	return nullptr;
}

} // namespace

bool PdfDocument::restyleStrike(int page, int annotIndex, int shape, unsigned long color, float widthPt, std::string& err)
{
	pdf_document* pdf = ctx_ && doc_ ? pdf_document_from_fz_document(ctx_, doc_) : nullptr;
	if (!pdf) { err = "not a PDF"; return false; }
	std::lock_guard<std::recursive_mutex> lock(mutex_);
	pdf_page* pg = nullptr;
	bool ok = false;
	fz_try(ctx_) {
		pg = pdf_load_page(ctx_, pdf, page);
		pdf_annot* a = annotByIndex(ctx_, pg, annotIndex);
		pdf_obj* sk = a ? pdf_dict_gets(ctx_, pdf_annot_obj(ctx_, a), kStrikeKey) : nullptr;
		if (!sk) { err = "not a strike-out"; }
		else {
			int curShape = strikeShapeOf(ctx_, a);
			if (shape >= 0 && shape < kStrikeShapeCount) curShape = shape;
			float lw = widthPt > 0 ? std::clamp(widthPt, 0.25f, 24.0f) : pdf_to_real(ctx_, sk);
			float col[4] = { 0, 0, 0, 0 }; int n = 0;
			pdf_annot_color(ctx_, a, &n, col);
			if (n != 3) col[0] = col[1] = col[2] = 0;
			if (color != kStrikeKeepColor) { colorToFloat(color, col); pdf_set_annot_color(ctx_, a, 3, col); }
			pdf_dict_puts_drop(ctx_, pdf_annot_obj(ctx_, a), kStrikeKey, pdf_new_real(ctx_, lw));
			pdf_dict_puts_drop(ctx_, pdf_annot_obj(ctx_, a), kStrikeShapeKey, pdf_new_int(ctx_, curShape));
			fz_rect r = pdf_bound_annot(ctx_, a);
			writeStrikeAppearance(ctx_, pdf, a, r.x1 - r.x0, r.y1 - r.y0, lw, curShape, col);
			pdf_set_annot_resynthesised(ctx_, a);
			ok = true;
		}
	}
	fz_always(ctx_) { if (pg) fz_drop_page(ctx_, reinterpret_cast<fz_page*>(pg)); }
	fz_catch(ctx_) { err = fz_caught_message(ctx_); ok = false; }
	if (ok) dirty_ = true;
	return ok;
}

std::vector<AnnotInfo> PdfDocument::pageAnnots(int page)
{
	std::vector<AnnotInfo> out;
	pdf_document* pdf = ctx_ && doc_ ? pdf_document_from_fz_document(ctx_, doc_) : nullptr;
	if (!pdf) return out;
	std::lock_guard<std::recursive_mutex> lock(mutex_);
	pdf_page* pg = nullptr;
	fz_try(ctx_) {
		pg = pdf_load_page(ctx_, pdf, page);
		int idx = 0;
		for (pdf_annot* a = pdf_first_annot(ctx_, pg); a; a = pdf_next_annot(ctx_, a), ++idx) {
			AnnotInfo info = describeAnnot(ctx_, a, idx);
			if (info.kind != AnnotKind::Other) out.push_back(info);
		}
	}
	fz_always(ctx_) { if (pg) fz_drop_page(ctx_, reinterpret_cast<fz_page*>(pg)); }
	fz_catch(ctx_) { out.clear(); }
	return out;
}

AnnotInfo PdfDocument::annotAt(int page, PagePointF pt)
{
	AnnotInfo info;
	pdf_document* pdf = ctx_ && doc_ ? pdf_document_from_fz_document(ctx_, doc_) : nullptr;
	if (!pdf) return info;
	std::lock_guard<std::recursive_mutex> lock(mutex_);
	pdf_page* pg = nullptr;
	fz_try(ctx_) {
		pg = pdf_load_page(ctx_, pdf, page);
		int idx = 0;
		// Last match wins: annotations are enumerated bottom-to-top, so the
		// last one containing the point is the one actually drawn on top.
		for (pdf_annot* a = pdf_first_annot(ctx_, pg); a; a = pdf_next_annot(ctx_, a), ++idx) {
			fz_rect r = pdf_bound_annot(ctx_, a);
			if (pt.x < r.x0 || pt.x > r.x1 || pt.y < r.y0 || pt.y > r.y1) continue;
			AnnotInfo cand = describeAnnot(ctx_, a, idx);
			if (cand.strike && !strikeLineHit(cand, pt.x, pt.y)) continue; // in the box, but not on a line
			if (cand.kind != AnnotKind::Other) info = cand;
		}
	}
	fz_always(ctx_) { if (pg) fz_drop_page(ctx_, reinterpret_cast<fz_page*>(pg)); }
	fz_catch(ctx_) { info = AnnotInfo{}; }
	return info;
}

bool PdfDocument::setFreeTextAnnot(int page, int annotIndex, const std::string& utf8,
	float fontSize, unsigned long color, PageRectPt rect, std::string& err)
{
	pdf_document* pdf = ctx_ && doc_ ? pdf_document_from_fz_document(ctx_, doc_) : nullptr;
	if (!pdf) { err = "not a PDF"; return false; }
	std::lock_guard<std::recursive_mutex> lock(mutex_);
	const std::string contents = normalizeNewlines(utf8);
	pdf_page* pg = nullptr;
	bool ok = false;
	fz_try(ctx_) {
		pg = pdf_load_page(ctx_, pdf, page);
		pdf_annot* a = annotByIndex(ctx_, pg, annotIndex);
		if (a && pdf_annot_type(ctx_, a) == PDF_ANNOT_FREE_TEXT) {
			float col[3]; colorToFloat(color, col);
			// The caller sized `rect` to the text itself, but MuPDF lays a
			// free text annotation out inside a 2*border-width padding on
			// each side (borders are 0 on the ones this app creates, but not
			// necessarily on one authored elsewhere that's being re-edited).
			// Grow the box by that padding rather than dropping the border,
			// so the text still fits without re-wrapping.
			float pad = 2.0f * pdf_annot_border_width(ctx_, a);
			fz_rect r = normRect(rect);
			r.x1 += pad * 2; r.y1 += pad * 2;
			pdf_set_annot_rect(ctx_, a, r);
			pdf_set_annot_default_appearance(ctx_, a, "Helv", fontSize, 3, col);
			pdf_set_annot_contents(ctx_, a, contents.c_str());
			pdf_update_annot(ctx_, a);
			ok = true;
		}
	}
	fz_always(ctx_) { if (pg) fz_drop_page(ctx_, reinterpret_cast<fz_page*>(pg)); }
	fz_catch(ctx_) { err = fz_caught_message(ctx_); ok = false; }
	if (ok) dirty_ = true;
	return ok;
}

bool PdfDocument::deleteAnnot(int page, int annotIndex, std::string& err)
{
	pdf_document* pdf = ctx_ && doc_ ? pdf_document_from_fz_document(ctx_, doc_) : nullptr;
	if (!pdf) { err = "not a PDF"; return false; }
	std::lock_guard<std::recursive_mutex> lock(mutex_);
	pdf_page* pg = nullptr;
	bool ok = false;
	fz_try(ctx_) {
		pg = pdf_load_page(ctx_, pdf, page);
		pdf_annot* a = annotByIndex(ctx_, pg, annotIndex);
		if (a) { pdf_delete_annot(ctx_, pg, a); ok = true; }
	}
	fz_always(ctx_) { if (pg) fz_drop_page(ctx_, reinterpret_cast<fz_page*>(pg)); }
	fz_catch(ctx_) { err = fz_caught_message(ctx_); ok = false; }
	if (ok) dirty_ = true;
	return ok;
}

bool PdfDocument::setAnnotRect(int page, int annotIndex, PageRectPt rect, std::string& err)
{
	pdf_document* pdf = ctx_ && doc_ ? pdf_document_from_fz_document(ctx_, doc_) : nullptr;
	if (!pdf) { err = "not a PDF"; return false; }
	fz_rect r = normRect(rect);
	if (r.x1 - r.x0 < 1.0f || r.y1 - r.y0 < 1.0f) { err = "target area too small"; return false; }
	std::lock_guard<std::recursive_mutex> lock(mutex_);
	pdf_page* pg = nullptr;
	bool ok = false;
	fz_try(ctx_) {
		pg = pdf_load_page(ctx_, pdf, page);
		pdf_annot* a = annotByIndex(ctx_, pg, annotIndex);
		if (a) {
			pdf_set_annot_rect(ctx_, a, r);
			// Strike-out lines: redraw at the new size so the line width
			// doesn't stretch with the box (see writeStrikeAppearance).
			if (pdf_obj* sk = pdf_dict_gets(ctx_, pdf_annot_obj(ctx_, a), kStrikeKey)) {
				float col[4] = { 0, 0, 0, 0 }; int n = 0;
				pdf_annot_color(ctx_, a, &n, col);
				if (n != 3) col[0] = col[1] = col[2] = 0;
				writeStrikeAppearance(ctx_, pdf, a, r.x1 - r.x0, r.y1 - r.y0, pdf_to_real(ctx_, sk), strikeShapeOf(ctx_, a), col);
			}
			// The annotation's /AP /N form stretches its own /BBox onto /Rect,
			// so moving/resizing the rect rescales the existing appearance for
			// free -- no need to regenerate anything. But pdf_set_annot_rect
			// DIRTIES the annotation, and MuPDF's own generator does handle
			// Stamp (pdf_write_stamp_appearance): letting it resynthesise would
			// throw away our signature image and draw a generic rubber stamp in
			// its place. Declaring it already-resynthesised keeps ours.
			pdf_set_annot_resynthesised(ctx_, a);
			ok = true;
		} else {
			err = "annotation not found";
		}
	}
	fz_always(ctx_) { if (pg) fz_drop_page(ctx_, reinterpret_cast<fz_page*>(pg)); }
	fz_catch(ctx_) { err = fz_caught_message(ctx_); ok = false; }
	if (ok) dirty_ = true;
	return ok;
}

bool PdfDocument::duplicateAnnot(int srcPage, int srcAnnotIndex, int dstPage,
	PageRectPt dstRect, std::string& err)
{
	pdf_document* pdf = ctx_ && doc_ ? pdf_document_from_fz_document(ctx_, doc_) : nullptr;
	if (!pdf) { err = "not a PDF"; return false; }
	fz_rect r = normRect(dstRect);
	if (r.x1 - r.x0 < 1.0f || r.y1 - r.y0 < 1.0f) { err = "target area too small"; return false; }

	std::lock_guard<std::recursive_mutex> lock(mutex_);
	pdf_page* sp = nullptr;
	pdf_page* dp = nullptr;
	pdf_annot* copy = nullptr;
	bool ok = false;
	fz_try(ctx_) {
		sp = pdf_load_page(ctx_, pdf, srcPage);
		pdf_annot* src = annotByIndex(ctx_, sp, srcAnnotIndex);
		if (!src) { err = "annotation not found"; }
		else {
			pdf_obj* ap = pdf_annot_ap(ctx_, src);
			if (!ap) { err = "annotation has no appearance to copy"; }
			else {
				enum pdf_annot_type type = pdf_annot_type(ctx_, src);
				// Same page or another one -- reload only when it differs, so
				// a same-page paste doesn't hold two handles to one page.
				dp = (dstPage == srcPage) ? nullptr : pdf_load_page(ctx_, pdf, dstPage);
				pdf_page* target = dp ? dp : sp;
				copy = pdf_create_annot(ctx_, target, type);
				pdf_set_annot_rect(ctx_, copy, r);
				pdf_set_annot_flags(ctx_, copy, PDF_ANNOT_IS_PRINT);
				// Point the copy at the SAME appearance object. It's shared,
				// which is exactly right: both draw identical artwork, and the
				// form's own /BBox is stretched onto each one's /Rect
				// independently, so they can be different sizes.
				pdf_obj* apDict = pdf_dict_put_dict(ctx_, pdf_annot_obj(ctx_, copy), PDF_NAME(AP), 1);
				pdf_dict_put(ctx_, apDict, PDF_NAME(N), ap);
				// Ours now, so MuPDF must not regenerate it (it has its own
				// Stamp appearance generator -- see setAnnotRect).
				pdf_set_annot_resynthesised(ctx_, copy);
				// A copy of strike-out lines stays one: it must keep its
				// width/colour so a later resize can redraw it.
				if (pdf_obj* sk = pdf_dict_gets(ctx_, pdf_annot_obj(ctx_, src), kStrikeKey)) {
					pdf_dict_puts(ctx_, pdf_annot_obj(ctx_, copy), kStrikeKey, sk);
					pdf_dict_puts_drop(ctx_, pdf_annot_obj(ctx_, copy), kStrikeShapeKey, pdf_new_int(ctx_, strikeShapeOf(ctx_, src)));
					float col[4] = { 0, 0, 0, 0 }; int n = 0;
					pdf_annot_color(ctx_, src, &n, col);
					if (n == 3) pdf_set_annot_color(ctx_, copy, 3, col);
				}
				ok = true;
			}
		}
	}
	fz_always(ctx_) {
		if (copy) pdf_drop_annot(ctx_, copy);
		if (dp) fz_drop_page(ctx_, reinterpret_cast<fz_page*>(dp));
		if (sp) fz_drop_page(ctx_, reinterpret_cast<fz_page*>(sp));
	}
	fz_catch(ctx_) { err = fz_caught_message(ctx_); ok = false; }
	if (ok) dirty_ = true;
	return ok;
}

PageBitmap PdfDocument::renderPageWithoutAnnot(int index, float scale, int annotIndex)
{
	pdf_document* pdf = ctx_ && doc_ ? pdf_document_from_fz_document(ctx_, doc_) : nullptr;
	if (!pdf || annotIndex < 0) return renderPage(index, scale);

	std::lock_guard<std::recursive_mutex> lock(mutex_);
	int savedFlags = 0;
	bool hidAnnot = false;
	fz_try(ctx_) {
		pdf_page* pg = pdf_load_page(ctx_, pdf, index);
		fz_try(ctx_) {
			pdf_annot* a = annotByIndex(ctx_, pg, annotIndex);
			if (a) {
				savedFlags = pdf_annot_flags(ctx_, a);
				pdf_set_annot_flags(ctx_, a, savedFlags | PDF_ANNOT_IS_HIDDEN);
				hidAnnot = true;
			}
		}
		fz_always(ctx_) { fz_drop_page(ctx_, reinterpret_cast<fz_page*>(pg)); }
		fz_catch(ctx_) { fz_rethrow(ctx_); }
	}
	fz_catch(ctx_) { hidAnnot = false; }

	// A fresh (uncached at the PdfDocument level) render with the annotation
	// being edited hidden, so an inline "transparent" edit box doesn't show
	// that annotation's own old text doubled up behind the live typing.
	PageBitmap result = renderPage(index, scale);

	if (hidAnnot) {
		fz_try(ctx_) {
			pdf_page* pg = pdf_load_page(ctx_, pdf, index);
			fz_try(ctx_) {
				pdf_annot* a = annotByIndex(ctx_, pg, annotIndex);
				if (a) pdf_set_annot_flags(ctx_, a, savedFlags);
			}
			fz_always(ctx_) { fz_drop_page(ctx_, reinterpret_cast<fz_page*>(pg)); }
			fz_catch(ctx_) { fz_rethrow(ctx_); }
		}
		fz_catch(ctx_) { /* best effort restore */ }
	}
	return result;
}

// --- Page assembly (merge/split/organize) -----------------------------------

int PdfDocument::openExternalFile(const wchar_t* path, std::string& err)
{
	if (!ctx_) { err = "no context"; return -1; }
	std::lock_guard<std::recursive_mutex> lock(mutex_);
	std::string upath = toUtf8(longPath(path).c_str());
	fz_document* d = nullptr;
	fz_try(ctx_) {
		d = fz_open_document(ctx_, upath.c_str());
	}
	fz_catch(ctx_) {
		err = fz_caught_message(ctx_);
		return -1;
	}
	if (fz_needs_password(ctx_, d)) {
		err = "password-protected files are not supported here";
		fz_drop_document(ctx_, d);
		return -1;
	}
	if (!pdf_document_from_fz_document(ctx_, d)) {
		err = "not a PDF";
		fz_drop_document(ctx_, d);
		return -1;
	}
	ExternalFile f;
	f.doc = d;
	f.path = path;
	externalFiles_.push_back(std::move(f));
	return static_cast<int>(externalFiles_.size()) - 1;
}

int PdfDocument::externalPageCount(int fileIndex) const
{
	if (fileIndex < 0 || fileIndex >= static_cast<int>(externalFiles_.size())) return 0;
	int n = 0;
	fz_try(ctx_) { n = fz_count_pages(ctx_, externalFiles_[fileIndex].doc); }
	fz_catch(ctx_) { n = 0; }
	return n;
}

PageSizePt PdfDocument::externalPageSize(int fileIndex, int pageIndex) const
{
	PageSizePt out;
	if (fileIndex < 0 || fileIndex >= static_cast<int>(externalFiles_.size())) return out;
	fz_document* d = externalFiles_[fileIndex].doc;
	fz_try(ctx_) {
		fz_page* page = fz_load_page(ctx_, d, pageIndex);
		fz_rect r = fz_bound_page(ctx_, page);
		fz_drop_page(ctx_, page);
		out = { r.x1 - r.x0, r.y1 - r.y0 };
	}
	fz_catch(ctx_) {
		out = {};
	}
	return out;
}

PageBitmap PdfDocument::renderExternalPage(int fileIndex, int pageIndex, float scale)
{
	PageBitmap result;
	if (fileIndex < 0 || fileIndex >= static_cast<int>(externalFiles_.size())) return result;
	if (scale <= 0.0f) return result;
	std::lock_guard<std::recursive_mutex> lock(mutex_);
	fz_document* d = externalFiles_[fileIndex].doc;
	fz_page* page = nullptr;
	fz_pixmap* pix = nullptr;
	fz_try(ctx_) {
		page = fz_load_page(ctx_, d, pageIndex);
		fz_matrix ctm = fz_scale(scale, scale);
		pix = fz_new_pixmap_from_page(ctx_, page, ctm, fz_device_rgb(ctx_), 0);
		int w = 0, h = 0;
		HBITMAP hbmp = pixmapToDIB(ctx_, pix, w, h);
		if (hbmp) { result.hbmp = hbmp; result.width = w; result.height = h; }
	}
	fz_always(ctx_) {
		if (pix) fz_drop_pixmap(ctx_, pix);
		if (page) fz_drop_page(ctx_, page);
	}
	fz_catch(ctx_) {
		// return empty on failure
	}
	return result;
}

void PdfDocument::closeExternalFiles()
{
	std::lock_guard<std::recursive_mutex> lock(mutex_);
	for (auto& f : externalFiles_) if (f.doc) fz_drop_document(ctx_, f.doc);
	externalFiles_.clear();
}

namespace {

// Like MuPDF's own pdf_graft_mapped_page (third_party/mupdf/source/pdf/
// pdf-graft.c), but also copies /Annots -- the library version deliberately
// omits it ("do not include items that reference other pages"), which would
// silently drop every highlight/ink/free-text/redaction on merge/split/
// reorder. Known limitation: the document-level /AcroForm field tree isn't
// reconstructed, so form widgets keep their appearance/value but may lose
// live fillability.
void graftPageWithAnnots(fz_context* ctx, pdf_graft_map* map, pdf_document* dst,
	int page_to, pdf_document* src, int page_from, int extraRotation)
{
	pdf_obj* page_ref = pdf_lookup_page_obj(ctx, src, page_from);
	pdf_obj* page_dict = nullptr;
	pdf_obj* ref = nullptr;
	fz_try(ctx) {
		page_dict = pdf_new_dict(ctx, dst, 8);
		pdf_dict_put(ctx, page_dict, PDF_NAME(Type), PDF_NAME(Page));

		static pdf_obj* const inheritable[] = {
			PDF_NAME(Resources), PDF_NAME(MediaBox), PDF_NAME(CropBox), PDF_NAME(UserUnit),
		};
		for (pdf_obj* key : inheritable) {
			pdf_obj* obj = pdf_dict_get_inheritable(ctx, page_ref, key);
			if (obj) pdf_dict_put_drop(ctx, page_dict, key, pdf_graft_mapped_object(ctx, map, obj));
		}
		pdf_obj* contents = pdf_dict_get(ctx, page_ref, PDF_NAME(Contents));
		if (contents) pdf_dict_put_drop(ctx, page_dict, PDF_NAME(Contents), pdf_graft_mapped_object(ctx, map, contents));
		pdf_obj* annots = pdf_dict_get(ctx, page_ref, PDF_NAME(Annots));
		if (annots) pdf_dict_put_drop(ctx, page_dict, PDF_NAME(Annots), pdf_graft_mapped_object(ctx, map, annots));

		pdf_obj* rotObj = pdf_dict_get_inheritable(ctx, page_ref, PDF_NAME(Rotate));
		int rotate = rotObj ? pdf_to_int(ctx, rotObj) : 0;
		rotate = ((rotate + extraRotation) % 360 + 360) % 360;
		if (rotate != 0) pdf_dict_put_int(ctx, page_dict, PDF_NAME(Rotate), rotate);

		ref = pdf_add_object(ctx, dst, page_dict);
		pdf_insert_page(ctx, dst, page_to, ref);
	}
	fz_always(ctx) {
		pdf_drop_obj(ctx, page_dict);
		pdf_drop_obj(ctx, ref);
	}
	fz_catch(ctx) {
		fz_rethrow(ctx);
	}
}

// Builds a brand-new pdf_document from an ordered page plan, grafting each
// entry (with annotations) from `selfPdf` or `externalDocs[externalFileIndex]`
// as appropriate. One pdf_graft_map per distinct source document (a map is
// tied to a single source -- see pdf_new_graft_map's contract). Caller owns
// the returned document.
pdf_document* buildFromPlan(fz_context* ctx, pdf_document* selfPdf,
	const std::vector<fz_document*>& externalDocs,
	const std::vector<PdfDocument::PagePlanEntry>& entries)
{
	pdf_document* newDoc = pdf_create_document(ctx);
	fz_try(ctx) {
		std::unordered_map<pdf_document*, pdf_graft_map*> maps;
		for (const auto& e : entries) {
			pdf_document* src = selfPdf;
			if (e.externalFileIndex >= 0) {
				if (e.externalFileIndex >= static_cast<int>(externalDocs.size())) continue;
				src = pdf_document_from_fz_document(ctx, externalDocs[e.externalFileIndex]);
				if (!src) continue;
			}
			pdf_graft_map*& m = maps[src];
			if (!m) m = pdf_new_graft_map(ctx, newDoc);
			graftPageWithAnnots(ctx, m, newDoc, -1, src, e.pageIndex, e.extraRotation);
		}
		for (auto& kv : maps) pdf_drop_graft_map(ctx, kv.second);
	}
	fz_catch(ctx) {
		pdf_drop_document(ctx, newDoc);
		fz_rethrow(ctx);
	}
	return newDoc;
}

} // namespace

bool PdfDocument::rebuildFromPages(const std::vector<PagePlanEntry>& entries, std::string& err)
{
	if (!ctx_) { err = "no context"; return false; }
	std::lock_guard<std::recursive_mutex> lock(mutex_);
	bakeOcrLayer(); // pages are about to be reordered: the text must travel with them

	// selfPdf may legitimately be null here: Merge into a blank tab never
	// opens a base document, so doc_ is null and every plan entry references
	// an external file instead. Only reject if an entry actually needs this
	// document's own pages (externalFileIndex < 0) but there are none.
	pdf_document* selfPdf = doc_ ? pdf_document_from_fz_document(ctx_, doc_) : nullptr;
	if (entries.empty()) { err = "no pages"; return false; }
	for (const auto& e : entries) {
		if (e.externalFileIndex < 0 && !selfPdf) { err = "not a PDF"; return false; }
	}

	std::vector<fz_document*> externalDocs;
	externalDocs.reserve(externalFiles_.size());
	for (auto& f : externalFiles_) externalDocs.push_back(f.doc);

	pdf_document* newDoc = nullptr;
	fz_try(ctx_) {
		newDoc = buildFromPlan(ctx_, selfPdf, externalDocs, entries);
	}
	fz_catch(ctx_) {
		err = fz_caught_message(ctx_);
		return false;
	}

	// Adopt the freshly built document as this one's live handle -- pdf_document's
	// first member is literally `fz_document super` (mupdf/pdf/document.h), so
	// taking its address is the standard, well-defined way to get back the
	// generic fz_document* handle this class stores.
	if (doc_) fz_drop_document(ctx_, doc_);
	doc_ = &newDoc->super;
	// A freshly built document is always readable -- set authed_ so isOpen()
	// reports true (it stays false on a blank Merge tab that was never
	// open()'d, which would otherwise keep the canvas from ever rendering).
	authed_ = true;
	closeExternalFiles();
	loadInfo();
	dirty_ = true;
	return true;
}

namespace {

// Opens `utf8path` in a brand-new, independent fz_context (not sharing any
// cache/state with the live document) and confirms it actually parses and
// renders. Used to verify a just-written PDF before it's allowed to replace
// the user's original file. `password`, if non-null, authenticates the
// freshly-opened document first -- needed when the write just encrypted the
// output (fz_count_pages/fz_load_page on an unauthenticated encrypted PDF
// otherwise fail, which would misreport a perfectly good encrypted write as
// a broken one).
bool verifyPdfFile(const std::string& utf8path, int expectedPageCount, const char* password = nullptr)
{
	fz_context* vctx = fz_new_context(nullptr, nullptr, FZ_STORE_DEFAULT);
	if (!vctx) return false;
	installSystemFontHook(vctx);
	bool ok = false;
	fz_try(vctx) {
		fz_register_document_handlers(vctx);
		fz_document* vdoc = fz_open_document(vctx, utf8path.c_str());
		fz_try(vctx) {
			if (password && fz_needs_password(vctx, vdoc))
				fz_authenticate_password(vctx, vdoc, password);
			int n = fz_count_pages(vctx, vdoc);
			if (n == expectedPageCount && n > 0) {
				fz_page* page = fz_load_page(vctx, vdoc, 0);
				fz_try(vctx) {
					fz_pixmap* pix = fz_new_pixmap_from_page(vctx, page, fz_scale(1, 1), fz_device_rgb(vctx), 0);
					fz_drop_pixmap(vctx, pix);
					ok = true;
				}
				fz_always(vctx) { fz_drop_page(vctx, page); }
				fz_catch(vctx) { ok = false; }
			}
		}
		fz_always(vctx) { fz_drop_document(vctx, vdoc); }
		fz_catch(vctx) { ok = false; }
	}
	fz_catch(vctx) {
		ok = false;
	}
	fz_drop_context(vctx);
	return ok;
}

// Some third-party PDF generators write an xref whose subsections leave a
// hole for one or more object numbers -- the number is never declared
// in-use OR free, in any generation of an incremental chain. A plain
// open/render never needs to resolve that number, so the file "opens fine",
// but MuPDF's full/garbage-collecting write path (do_garbage=1, used for
// every normal Save in this app -- see writeAndReplace()) walks every
// declared object number while marking/renumbering and hard-throws "cannot
// find object in xref (N 0 R)" on the hole. That renumbering mutates the
// document's xref table in place as it goes, so if this were probed against
// the LIVE, already-edited doc_/ctx_, a failed attempt could leave it
// half-renumbered and break a subsequent save attempt too (confirmed
// empirically). This runs the same probe against a disposable, freshly
// re-read copy of the file in its own throwaway fz_context instead --
// whatever happens to it can't affect the live document -- purely to answer
// "would a full rewrite of this file's structure choke on a missing
// object," independent of anything this session has edited.
bool fullRewriteChokesOnMissingObject(const std::wstring& wpath)
{
	std::string upath = toUtf8(wpath.c_str());
	std::wstring wprobe = wpath + L".pdfviewer_probe_tmp";
	std::string uprobe = toUtf8(wprobe.c_str());

	fz_context* pctx = fz_new_context(nullptr, nullptr, FZ_STORE_DEFAULT);
	if (!pctx) return false;
	installSystemFontHook(pctx);
	bool chokes = false;
	fz_try(pctx) {
		fz_register_document_handlers(pctx);
		fz_document* pdoc = fz_open_document(pctx, upath.c_str());
		fz_try(pctx) {
			if (!fz_needs_password(pctx, pdoc)) {
				pdf_document* ppdf = pdf_document_from_fz_document(pctx, pdoc);
				if (ppdf) {
					fz_try(pctx) {
						pdf_write_options opts = pdf_default_write_options;
						opts.do_garbage = 1;
						opts.do_compress = 1;
						opts.do_compress_images = 1;
						opts.do_compress_fonts = 1;
						opts.do_use_objstms = 1;
						opts.compression_effort = 100;
						pdf_save_document(pctx, ppdf, uprobe.c_str(), &opts);
					}
					fz_catch(pctx) {
						const char* msg = fz_caught_message(pctx);
						chokes = msg && std::strstr(msg, "cannot find object in xref") != nullptr;
					}
				}
			}
		}
		fz_always(pctx) { fz_drop_document(pctx, pdoc); }
		fz_catch(pctx) { /* open/needs-password failure -- not this bug, leave chokes=false */ }
	}
	fz_catch(pctx) {
		/* leave chokes=false */
	}
	fz_drop_context(pctx);
	DeleteFileW(wprobe.c_str());
	return chokes;
}

// Marks every object number the xref never mentions (the "hole" some PDF
// generators leave) as a free entry. MuPDF loads a free entry as null, but
// throws "cannot find object in xref" for an unset one -- which is what a
// full, garbage-collecting rewrite trips over. Purely in-memory and harmless:
// a free object is exactly what a hole already behaves like everywhere else.
void markXrefHolesFree(fz_context* ctx, pdf_document* pdf)
{
	int len = pdf_xref_len(ctx, pdf);
	pdf_ensure_solid_xref(ctx, pdf, len);
	for (int i = 1; i < len; ++i) {
		pdf_xref_entry* x = pdf_get_xref_entry_no_change(ctx, pdf, i);
		if (x && x->type == 0) {
			x->type = 'f';
			x->ofs = 0;
			x->gen = 0;
		}
	}
}

} // namespace

bool PdfDocument::probeFullRewriteRisky()
{
	if (!fullRewriteProbed_) {
		fullRewriteRisky_ = !openedPath_.empty() && fullRewriteChokesOnMissingObject(openedPath_);
		fullRewriteProbed_ = true;
	}
	return fullRewriteRisky_;
}

bool PdfDocument::save(const wchar_t* path, bool incremental, std::string& err)
{
	return writeAndReplace(path, incremental, /*stripEncryption=*/false, err);
}

bool PdfDocument::removeProtection(const wchar_t* path, std::string& err)
{
	if (!ctx_ || !doc_) { err = "no document"; return false; }
	bool ok = writeAndReplace(path, /*incremental=*/false, /*stripEncryption=*/true, err);
	if (ok) neededPassword_ = false;
	return ok;
}

bool PdfDocument::setPassword(const wchar_t* path, const char* password, std::string& err)
{
	if (!ctx_ || !doc_) { err = "no document"; return false; }
	if (!password || !password[0]) { err = "password is empty"; return false; }
	// writeAndReplace() passes `password` through to its internal
	// reopenCurrentPath() so the live document gets authenticated as part of
	// the reopen -- see reopenCurrentPath()'s comment for why that has to
	// happen before loadInfo() runs, not after.
	bool ok = writeAndReplace(path, /*incremental=*/false, /*stripEncryption=*/false, err, password);
	if (ok) neededPassword_ = true; // reopening this file will now require a password
	return ok;
}

bool PdfDocument::writeAndReplace(const wchar_t* path, bool incremental, bool stripEncryption, std::string& err,
	const char* newPassword)
{
	pdf_document* pdf = ctx_ && doc_ ? pdf_document_from_fz_document(ctx_, doc_) : nullptr;
	if (!pdf) { err = "not a PDF"; return false; }

	std::lock_guard<std::recursive_mutex> lock(mutex_);
	bakeOcrLayer(); // scanned pages get their recognized text as an invisible layer

	// Never write directly over the target: write to a sibling temp file,
	// verify the result actually opens and renders, and only then replace
	// the original. This makes a bad/interrupted write unable to destroy
	// the user's file, regardless of what causes it.
	std::wstring wtarget = longPath(path);
	std::wstring wtemp = wtarget + L".pdfviewer_tmp";
	std::string utemp = toUtf8(wtemp.c_str());

	// Some third-party PDF generators write an xref whose subsections leave
	// a hole for one or more object numbers -- never declared in-use OR
	// free, in any generation of the incremental chain. A plain render never
	// needs to resolve that number, but a full/garbage-collecting rewrite
	// (do_garbage=1, this app's normal Save) walks every declared object
	// number while marking/renumbering and hard-throws "cannot find object
	// in xref (N 0 R)" on it. That renumbering mutates the xref table in
	// place as it walks, so if the full write is even ATTEMPTED against the
	// live doc_ and then fails partway through, doc_ is left half-renumbered
	// and a subsequent save attempt (even a plain incremental one) fails too
	// -- confirmed empirically, so the full path must never be attempted
	// live once it's known to be broken for this file. probeFullRewriteRisky()
	// answers that question safely on a disposable copy first. When it's
	// risky, skip straight to an INCREMENTAL write seeded with a copy of the
	// original bytes (do_garbage/compress require do_incremental=0, so this
	// sidesteps the hole entirely: no mark/sweep pass, only the objects
	// actually touched this session get serialized) -- this preserves every
	// pending edit, unlike pdf_repair_xref() (which would also clear the
	// hole, but calls pdf_forget_xref() internally and unconditionally
	// discards the in-memory incremental section, i.e. every unsaved edit).
	// Only applies to the plain edit-save case -- changing encryption always
	// requires a full rewrite by construction (see the checks inside
	// pdf_save_document itself), so this fallback doesn't apply there.
	bool useIncremental = incremental;
	if (!useIncremental && !stripEncryption && !newPassword && probeFullRewriteRisky()) {
		useIncremental = true;
	}

	// Changing the encryption rewrites the trailer's /Encrypt entry IN THE LIVE
	// DOCUMENT before anything is written (removed for "no protection", replaced
	// for a new password). If the write then fails, doc_ is left claiming a
	// protection state that doesn't match its still-encrypted objects, and any
	// later Save writes encrypted data under a trailer with no /Encrypt -- every
	// page reads back as garbage (a blank page with the field boxes showing).
	// So remember the entry and put it back on any failure.
	const bool changesEncryption = stripEncryption || newPassword;
	pdf_obj* savedEncrypt = nullptr;
	if (changesEncryption) {
		pdf_obj* e = pdf_dict_get(ctx_, pdf_trailer(ctx_, pdf), PDF_NAME(Encrypt));
		if (e) savedEncrypt = pdf_keep_obj(ctx_, e);
		// A full rewrite can't go through a hole in the xref; patch it first.
		if (probeFullRewriteRisky()) {
			fz_try(ctx_) { markXrefHolesFree(ctx_, pdf); }
			fz_catch(ctx_) {}
		}
	}
	auto restoreEncryption = [&] {
		if (!changesEncryption || !doc_) return;
		fz_try(ctx_) {
			pdf_obj* trailer = pdf_trailer(ctx_, pdf);
			if (savedEncrypt) pdf_dict_put(ctx_, trailer, PDF_NAME(Encrypt), savedEncrypt);
			else pdf_dict_del(ctx_, trailer, PDF_NAME(Encrypt));
		}
		fz_catch(ctx_) {}
	};

	bool wrote = false;
	if (useIncremental && !incremental) {
		// Forced into incremental by the probe above (the caller asked for a
		// normal full save): seed the temp file with the CURRENTLY OPEN
		// file's bytes first, since an incremental write only appends a new
		// xref generation after whatever's already at the output path --
		// and that must be openedPath_ (what doc_ actually is), not
		// `wtarget`. They're the same file for a plain in-place Save, but
		// differ for Save As, where wtarget is a brand-new path that has no
		// bytes yet.
		if (openedPath_.empty() || !CopyFileW(openedPath_.c_str(), wtemp.c_str(), FALSE)) {
			err = "could not prepare incremental fallback save";
			DeleteFileW(wtemp.c_str());
			return false;
		}
	}
	fz_try(ctx_) {
		pdf_write_options opts = pdf_default_write_options;
		if (useIncremental) {
			opts.do_incremental = 1;
		} else {
			opts.do_garbage = 1;
			opts.do_compress = 1;
			opts.do_compress_images = 1;
			opts.do_compress_fonts = 1;
			opts.do_use_objstms = 1;
			opts.compression_effort = 100;
		}
		if (stripEncryption) opts.do_encrypt = PDF_ENCRYPT_NONE;
		if (newPassword) {
			opts.do_encrypt = PDF_ENCRYPT_AES_256;
			opts.permissions = ~0; // full access once opened with this password
			strncpy_s(opts.opwd_utf8, sizeof(opts.opwd_utf8), newPassword, _TRUNCATE);
			strncpy_s(opts.upwd_utf8, sizeof(opts.upwd_utf8), newPassword, _TRUNCATE);
		}
		pdf_save_document(ctx_, pdf, utemp.c_str(), &opts);
		wrote = true;
	}
	fz_catch(ctx_) {
		err = fz_caught_message(ctx_);
		wrote = false;
	}
	if (!wrote) {
		restoreEncryption();
		if (savedEncrypt) pdf_drop_obj(ctx_, savedEncrypt);
		DeleteFileW(wtemp.c_str());
		return false;
	}

	if (!verifyPdfFile(utemp, pageCount_, newPassword)) {
		restoreEncryption();
		if (savedEncrypt) pdf_drop_obj(ctx_, savedEncrypt);
		err = "save produced an invalid file; the original was left untouched";
		DeleteFileW(wtemp.c_str());
		return false;
	}

	// Release our own read handle before replacing -- Windows won't let us
	// replace a file this same process still has open for reading.
	// (The saved /Encrypt entry belongs to this document: let go of it first.)
	if (savedEncrypt) { pdf_drop_obj(ctx_, savedEncrypt); savedEncrypt = nullptr; }
	if (doc_) { fz_drop_document(ctx_, doc_); doc_ = nullptr; }

	if (!MoveFileExW(wtemp.c_str(), wtarget.c_str(), MOVEFILE_REPLACE_EXISTING)) {
		err = "could not replace the original file (it may be open elsewhere)";
		DeleteFileW(wtemp.c_str());
		std::string reopenErr;
		reopenCurrentPath(reopenErr); // restore state from the untouched original
		return false;
	}

	openedPath_ = wtarget;
	std::string reopenErr;
	if (!reopenCurrentPath(reopenErr, newPassword)) {
		err = "saved, but failed to reopen the result: " + reopenErr;
		return false; // the file on disk is fine; in-memory state is broken
	}

	dirty_ = false;
	return true;
}

bool PdfDocument::exportPages(const std::vector<int>& pageIndices, const wchar_t* path, std::string& err)
{
	pdf_document* selfPdf = ctx_ && doc_ ? pdf_document_from_fz_document(ctx_, doc_) : nullptr;
	if (!selfPdf) { err = "not a PDF"; return false; }
	if (pageIndices.empty()) { err = "no pages selected"; return false; }

	std::lock_guard<std::recursive_mutex> lock(mutex_);
	bakeOcrLayer();
	std::vector<PagePlanEntry> entries;
	entries.reserve(pageIndices.size());
	for (int p : pageIndices) entries.push_back({ -1, p, 0 });

	pdf_document* newDoc = nullptr;
	fz_try(ctx_) {
		newDoc = buildFromPlan(ctx_, selfPdf, {}, entries);
	}
	fz_catch(ctx_) {
		err = fz_caught_message(ctx_);
		return false;
	}

	// Same never-overwrite-directly discipline as writeAndReplace(), but this
	// document's own live handle/openedPath_ are untouched -- exportPages()
	// produces a standalone file, not a save of *this* document.
	std::wstring wtarget = longPath(path);
	std::wstring wtemp = wtarget + L".pdfviewer_tmp";
	std::string utemp = toUtf8(wtemp.c_str());
	bool wrote = false;
	fz_try(ctx_) {
		pdf_write_options opts = pdf_default_write_options;
		opts.do_garbage = 1;
		opts.do_compress = 1;
		opts.do_compress_images = 1;
		opts.do_compress_fonts = 1;
		pdf_save_document(ctx_, newDoc, utemp.c_str(), &opts);
		wrote = true;
	}
	fz_catch(ctx_) {
		err = fz_caught_message(ctx_);
	}
	pdf_drop_document(ctx_, newDoc);
	if (!wrote) {
		DeleteFileW(wtemp.c_str());
		return false;
	}
	if (!verifyPdfFile(utemp, static_cast<int>(pageIndices.size()))) {
		err = "export produced an invalid file";
		DeleteFileW(wtemp.c_str());
		return false;
	}
	if (!MoveFileExW(wtemp.c_str(), wtarget.c_str(), MOVEFILE_REPLACE_EXISTING)) {
		err = "could not write the output file (it may be open elsewhere)";
		DeleteFileW(wtemp.c_str());
		return false;
	}
	return true;
}

// --- Convert-to-PDF (images / text / markdown) ------------------------------
namespace {

enum class ConvertKind { Image, Text, Markdown, Docx, Pdf, Unsupported };

ConvertKind classifyForConvert(const std::wstring& path)
{
	size_t dot = path.find_last_of(L'.');
	if (dot == std::wstring::npos) return ConvertKind::Unsupported;
	std::wstring ext = path.substr(dot + 1);
	for (auto& c : ext) if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
	static const wchar_t* kImageExts[] = { L"jpg", L"jpeg", L"png", L"bmp", L"gif", L"tif", L"tiff" };
	for (auto* e : kImageExts) if (ext == e) return ConvertKind::Image;
	if (ext == L"txt") return ConvertKind::Text;
	if (ext == L"md" || ext == L"markdown") return ConvertKind::Markdown;
	// Everything Word itself opens and can save as PDF -- legacy .doc, macro/
	// template variants, RTF and OpenDocument -- goes through the same path.
	for (const wchar_t* e : { L"docx", L"doc", L"docm", L"dotx", L"dot", L"rtf", L"odt" })
		if (ext == e) return ConvertKind::Docx;
	if (ext == L"pdf") return ConvertKind::Pdf; // lets a plain PDF's pages be folded into the combined output too
	return ConvertKind::Unsupported;
}

// Grafts every page of `src` (a plain PDF, or the one Word just produced
// from a .docx) onto the end of `dst`, same graftPageWithAnnots() used by
// Merge/Organize. `src` is opened and dropped here -- caller doesn't keep it.
bool graftAllPagesFrom(fz_context* ctx, pdf_document* dst, const char* srcUtf8Path)
{
	fz_document* srcDoc = nullptr;
	bool ok = false;
	fz_try(ctx) {
		srcDoc = fz_open_document(ctx, srcUtf8Path);
		if (fz_needs_password(ctx, srcDoc)) fz_throw(ctx, FZ_ERROR_GENERIC, "password-protected");
		pdf_document* srcPdf = pdf_document_from_fz_document(ctx, srcDoc);
		if (!srcPdf) fz_throw(ctx, FZ_ERROR_GENERIC, "not a PDF");
		int n = fz_count_pages(ctx, srcDoc);
		pdf_graft_map* map = pdf_new_graft_map(ctx, dst);
		fz_try(ctx) {
			for (int i = 0; i < n; ++i) graftPageWithAnnots(ctx, map, dst, -1, srcPdf, i, 0);
		}
		fz_always(ctx) { pdf_drop_graft_map(ctx, map); }
		fz_catch(ctx) { fz_rethrow(ctx); }
		ok = true;
	}
	fz_always(ctx) { if (srcDoc) fz_drop_document(ctx, srcDoc); }
	fz_catch(ctx) { ok = false; }
	return ok;
}

// Reads a text file into UTF-16, handling the common Windows text encodings:
// UTF-16LE (Notepad's default, BOM FF FE), UTF-8 with or without a BOM, and
// legacy ANSI (system codepage) as a last-resort fallback for older files.
std::wstring readTextFileWide(const wchar_t* path)
{
	HANDLE h = CreateFileW(longPath(path).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
	if (h == INVALID_HANDLE_VALUE) return {};
	LARGE_INTEGER sz{};
	GetFileSizeEx(h, &sz);
	std::vector<char> buf(static_cast<size_t>(sz.QuadPart));
	DWORD readN = 0;
	if (!buf.empty()) ReadFile(h, buf.data(), static_cast<DWORD>(buf.size()), &readN, nullptr);
	CloseHandle(h);
	buf.resize(readN);

	if (buf.size() >= 2 && static_cast<unsigned char>(buf[0]) == 0xFF && static_cast<unsigned char>(buf[1]) == 0xFE) {
		size_t n = (buf.size() - 2) / 2;
		std::wstring w(n, L'\0');
		std::memcpy(w.data(), buf.data() + 2, n * 2);
		return w;
	}
	size_t bomOffset = (buf.size() >= 3 && static_cast<unsigned char>(buf[0]) == 0xEF &&
		static_cast<unsigned char>(buf[1]) == 0xBB && static_cast<unsigned char>(buf[2]) == 0xBF) ? 3 : 0;
	const char* textStart = buf.data() + bomOffset;
	int textLen = static_cast<int>(buf.size() - bomOffset);
	int wn = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, textStart, textLen, nullptr, 0);
	if (wn > 0) {
		std::wstring w(static_cast<size_t>(wn), L'\0');
		MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, textStart, textLen, w.data(), wn);
		return w;
	}
	wn = MultiByteToWideChar(CP_ACP, 0, textStart, textLen, nullptr, 0); // not valid UTF-8 -- assume legacy ANSI
	if (wn <= 0) return {};
	std::wstring w(static_cast<size_t>(wn), L'\0');
	MultiByteToWideChar(CP_ACP, 0, textStart, textLen, w.data(), wn);
	return w;
}

// Splits on '\n' (CRLF-safe: a trailing '\r' is dropped), tabs expanded to 4
// spaces since the raw content stream below has no tab-stop math.
std::vector<std::wstring> splitLinesExpandTabs(const std::wstring& text)
{
	std::vector<std::wstring> lines;
	std::wstring cur;
	for (wchar_t c : text) {
		if (c == L'\n') { lines.push_back(cur); cur.clear(); }
		else if (c == L'\r') { /* CRLF: the '\n' above already ends the line */ }
		else if (c == L'\t') cur += L"    ";
		else cur += c;
	}
	lines.push_back(cur);
	return lines;
}

// Converts a wide line to Windows-1252 bytes for a PDF simple-font content
// stream and escapes '(' ')' '\' for a PDF literal string. Characters
// outside Windows-1252 become '?' -- see ConvertFilesToPdf's header comment
// for why there's no embedded Unicode font to avoid this.
std::string toPdfLiteralWinAnsi(const std::wstring& line)
{
	std::string bytes;
	if (!line.empty()) {
		int n = WideCharToMultiByte(1252, 0, line.data(), static_cast<int>(line.size()), nullptr, 0, nullptr, nullptr);
		if (n > 0) {
			bytes.resize(static_cast<size_t>(n));
			WideCharToMultiByte(1252, 0, line.data(), static_cast<int>(line.size()), bytes.data(), n, "?", nullptr);
		}
	}
	std::string escaped;
	escaped.reserve(bytes.size() + 8);
	for (char c : bytes) {
		if (c == '(' || c == ')' || c == '\\') escaped += '\\';
		escaped += c;
	}
	return escaped;
}

// Greedy word-wrap for a monospace font -- `maxChars` is exact since every
// glyph has the same advance width, no per-character measurement needed.
std::vector<std::wstring> wrapMonospace(const std::wstring& line, int maxChars)
{
	std::vector<std::wstring> out;
	if (line.empty()) { out.push_back(L""); return out; }
	if (maxChars <= 0) { out.push_back(line); return out; }
	size_t pos = 0;
	while (pos < line.size()) {
		size_t remaining = line.size() - pos;
		if (remaining <= static_cast<size_t>(maxChars)) { out.push_back(line.substr(pos)); break; }
		size_t breakAt = pos + maxChars;
		size_t lastSpace = line.find_last_of(L' ', breakAt);
		if (lastSpace != std::wstring::npos && lastSpace > pos) {
			out.push_back(line.substr(pos, lastSpace - pos));
			pos = lastSpace + 1;
		} else {
			out.push_back(line.substr(pos, static_cast<size_t>(maxChars))); // one long "word" -- hard break
			pos += static_cast<size_t>(maxChars);
		}
	}
	return out;
}

// Accumulates wrapped lines onto A4 pages, paginating automatically. Each
// finished page gets its own /Contents stream (re-issuing BT/Tf per line
// rather than tracking a running text-matrix offset -- simpler and safer to
// get right than cumulative Td math, and the byte overhead is irrelevant at
// the sizes a text/markdown file produces).
struct ConvertPageBuilder {
	fz_context* ctx;
	pdf_document* pdf;
	pdf_obj* fontRegular;
	pdf_obj* fontBold;
	float pageW, pageH, marginX, marginTop, marginBottom;
	float y = 0;
	fz_buffer* content = nullptr;
	bool pageOpen = false;

	void finishPage()
	{
		if (!pageOpen) return;
		pdf_obj* res = pdf_new_dict(ctx, pdf, 1);
		pdf_obj* fontDict = pdf_dict_put_dict(ctx, res, PDF_NAME(Font), 2);
		pdf_dict_puts(ctx, fontDict, "F0", fontRegular);
		pdf_dict_puts(ctx, fontDict, "F1", fontBold);
		pdf_obj* page = pdf_add_page(ctx, pdf, fz_make_rect(0, 0, pageW, pageH), 0, res, content);
		pdf_drop_obj(ctx, res);
		pdf_insert_page(ctx, pdf, -1, page);
		pdf_drop_obj(ctx, page);
		fz_drop_buffer(ctx, content);
		content = nullptr;
		pageOpen = false;
	}

	void newPage()
	{
		finishPage();
		content = fz_new_buffer(ctx, 4096);
		y = pageH - marginTop;
		pageOpen = true;
	}

	void emitLine(const std::wstring& text, bool bold, float size, float extraIndent)
	{
		float lineHeight = size * 1.35f;
		if (!pageOpen || y - lineHeight < marginBottom) newPage();
		std::string lit = toPdfLiteralWinAnsi(text);
		fz_append_printf(ctx, content, "BT /%s %g Tf %g %g Td (%s) Tj ET\n",
			bold ? "F1" : "F0", size, marginX + extraIndent, y - size, lit.c_str());
		y -= lineHeight;
	}
};

} // namespace

bool PdfDocument::ConvertFilesToPdf(const std::vector<std::wstring>& paths, const wchar_t* outPath,
	std::string& err, std::vector<std::wstring>* skipped)
{
	if (paths.empty()) { err = "no files selected"; return false; }

	fz_context* ctx = fz_new_context(nullptr, nullptr, FZ_STORE_DEFAULT);
	if (!ctx) { err = "MuPDF context not initialized"; return false; }
	installSystemFontHook(ctx);
	fz_try(ctx) { fz_register_document_handlers(ctx); }
	fz_catch(ctx) { /* best-effort, mirrors PdfDocument's own constructor */ }

	pdf_document* pdf = nullptr;
	fz_try(ctx) { pdf = pdf_create_document(ctx); }
	fz_catch(ctx) {
		err = fz_caught_message(ctx);
		fz_drop_context(ctx);
		return false;
	}

	constexpr float kPageW = 595.0f, kPageH = 842.0f; // A4, matches resizeToA4()'s own target size
	constexpr float kMargin = 54.0f; // 0.75in
	constexpr float kBodySize = 11.0f;

	fz_font* fRegular = nullptr;
	fz_font* fBold = nullptr;
	pdf_obj* fontRegular = nullptr;
	pdf_obj* fontBold = nullptr;
	fz_try(ctx) {
		fRegular = fz_new_base14_font(ctx, "Courier");
		fontRegular = pdf_add_simple_font(ctx, pdf, fRegular, PDF_SIMPLE_ENCODING_LATIN);
		fBold = fz_new_base14_font(ctx, "Courier-Bold");
		fontBold = pdf_add_simple_font(ctx, pdf, fBold, PDF_SIMPLE_ENCODING_LATIN);
	}
	fz_always(ctx) {
		if (fRegular) fz_drop_font(ctx, fRegular);
		if (fBold) fz_drop_font(ctx, fBold);
	}
	fz_catch(ctx) {
		err = fz_caught_message(ctx);
		pdf_drop_document(ctx, pdf);
		fz_drop_context(ctx);
		return false;
	}

	ConvertPageBuilder pb{ ctx, pdf, fontRegular, fontBold, kPageW, kPageH, kMargin, kMargin, kMargin };
	bool anyOk = false;
	std::string lastWordErr; // surfaced when nothing converted, e.g. "Word is not installed"

	for (const auto& path : paths) {
		ConvertKind kind = classifyForConvert(path);
		std::string upath = toUtf8(longPath(path).c_str());
		if (kind == ConvertKind::Image) {
			fz_image* img = nullptr;
			fz_try(ctx) {
				img = fz_new_image_from_file(ctx, upath.c_str());
				int xres = 0, yres = 0;
				fz_image_resolution(img, &xres, &yres);
				if (xres <= 0) xres = 96;
				if (yres <= 0) yres = 96;
				float w = img->w * 72.0f / static_cast<float>(xres);
				float h = img->h * 72.0f / static_cast<float>(yres);
				pdf_obj* imgRef = pdf_add_image(ctx, pdf, img);
				pdf_obj* res = pdf_new_dict(ctx, pdf, 1);
				pdf_obj* xobj = pdf_dict_put_dict(ctx, res, PDF_NAME(XObject), 1);
				pdf_dict_puts(ctx, xobj, "Im0", imgRef);
				pdf_drop_obj(ctx, imgRef);
				fz_buffer* content = fz_new_buffer(ctx, 128);
				fz_append_printf(ctx, content, "q %g 0 0 %g 0 0 cm /Im0 Do Q", w, h);
				pdf_obj* page = pdf_add_page(ctx, pdf, fz_make_rect(0, 0, w, h), 0, res, content);
				fz_drop_buffer(ctx, content);
				pdf_drop_obj(ctx, res);
				pdf_insert_page(ctx, pdf, -1, page);
				pdf_drop_obj(ctx, page);
				anyOk = true;
			}
			fz_always(ctx) { if (img) fz_drop_image(ctx, img); }
			fz_catch(ctx) { if (skipped) skipped->push_back(path); }
		} else if (kind == ConvertKind::Text || kind == ConvertKind::Markdown) {
			bool markdown = (kind == ConvertKind::Markdown);
			std::wstring text = readTextFileWide(path.c_str());
			fz_try(ctx) {
				pb.newPage();
				for (auto& raw : splitLinesExpandTabs(text)) {
					bool bold = false; float size = kBodySize; float indent = 0; std::wstring line = raw;
					if (markdown) {
						if (line.rfind(L"### ", 0) == 0) { bold = true; size = 13; line = line.substr(4); }
						else if (line.rfind(L"## ", 0) == 0) { bold = true; size = 14; line = line.substr(3); }
						else if (line.rfind(L"# ", 0) == 0) { bold = true; size = 16; line = line.substr(2); }
						else if (line.rfind(L"- ", 0) == 0 || line.rfind(L"* ", 0) == 0) {
							line = L"- " + line.substr(2); // plain hyphen: base-14 Courier's bullet glyph at cp1252 0x95 renders as .notdef
							indent = 12;
						}
					}
					int lineMaxChars = std::max(1, static_cast<int>((kPageW - 2 * kMargin - indent) / (size * 0.6f)));
					for (auto& wrapped : wrapMonospace(line, lineMaxChars))
						pb.emitLine(wrapped, bold, size, indent);
				}
				anyOk = true;
			}
			fz_catch(ctx) { if (skipped) skipped->push_back(path); }
		} else if (kind == ConvertKind::Pdf) {
			pb.finishPage(); // keep page order = file order: close any open text page first
			if (graftAllPagesFrom(ctx, pdf, upath.c_str())) anyOk = true;
			else if (skipped) skipped->push_back(path);
		} else if (kind == ConvertKind::Docx) {
			pb.finishPage();
			wchar_t tempPdf[MAX_PATH];
			wchar_t tempDir[MAX_PATH];
			GetTempPathW(MAX_PATH, tempDir);
			GetTempFileNameW(tempDir, L"pfd", 0, tempPdf); // creates a 0-byte placeholder; Word overwrites it
			std::string wordErr;
			bool converted = ConvertDocxToPdf(path.c_str(), tempPdf, wordErr);
			if (converted) {
				std::string tempUtf8 = toUtf8(tempPdf);
				if (graftAllPagesFrom(ctx, pdf, tempUtf8.c_str())) anyOk = true;
				else if (skipped) skipped->push_back(path);
			} else {
				lastWordErr = wordErr;
				if (skipped) skipped->push_back(path);
			}
			DeleteFileW(tempPdf);
		} else {
			if (skipped) skipped->push_back(path);
		}
	}
	pb.finishPage();

	if (!anyOk) {
		err = lastWordErr.empty() ? "no files could be converted" : lastWordErr;
		pdf_drop_document(ctx, pdf);
		fz_drop_context(ctx);
		return false;
	}

	// Same write-to-temp-verify-move discipline as exportPages() -- this
	// isn't a live document, so no in-memory state to worry about either way.
	std::wstring wtarget = longPath(outPath);
	std::wstring wtemp = wtarget + L".pdfviewer_tmp";
	std::string utemp = toUtf8(wtemp.c_str());
	int pageCount = 0;
	fz_try(ctx) { pageCount = pdf_count_pages(ctx, pdf); }
	fz_catch(ctx) { pageCount = 0; }

	bool wrote = false;
	fz_try(ctx) {
		pdf_write_options opts = pdf_default_write_options;
		opts.do_garbage = 1;
		opts.do_compress = 1;
		opts.do_compress_images = 1;
		opts.do_compress_fonts = 1;
		pdf_save_document(ctx, pdf, utemp.c_str(), &opts);
		wrote = true;
	}
	fz_catch(ctx) { err = fz_caught_message(ctx); }
	pdf_drop_document(ctx, pdf);
	if (!wrote) {
		DeleteFileW(wtemp.c_str());
		fz_drop_context(ctx);
		return false;
	}
	if (!verifyPdfFile(utemp, pageCount)) {
		err = "conversion produced an invalid file";
		DeleteFileW(wtemp.c_str());
		fz_drop_context(ctx);
		return false;
	}
	fz_drop_context(ctx);
	if (!MoveFileExW(wtemp.c_str(), wtarget.c_str(), MOVEFILE_REPLACE_EXISTING)) {
		err = "could not write the output file (it may be open elsewhere)";
		DeleteFileW(wtemp.c_str());
		return false;
	}
	return true;
}

bool PdfDocument::ZipFiles(const std::vector<std::wstring>& paths, const wchar_t* outPath,
	std::string& err, std::vector<std::wstring>* skipped)
{
	if (paths.empty()) { err = "no files selected"; return false; }

	fz_context* ctx = fz_new_context(nullptr, nullptr, FZ_STORE_DEFAULT);
	if (!ctx) { err = "MuPDF context not initialized"; return false; }

	// Same write-to-temp-then-rename discipline as ConvertFilesToPdf() --
	// a half-written zip never becomes the visible output file.
	std::wstring wtarget = longPath(outPath);
	std::wstring wtemp = wtarget + L".pdfviewer_tmp";
	std::string utemp = toUtf8(wtemp.c_str());

	fz_zip_writer* zip = nullptr;
	fz_try(ctx) { zip = fz_new_zip_writer(ctx, utemp.c_str()); }
	fz_catch(ctx) {
		err = fz_caught_message(ctx);
		fz_drop_context(ctx);
		return false;
	}

	// Zip entry names are just the source files' own base names, deduped
	// with a " (2)", " (3)", ... suffix on a collision (case-insensitive,
	// matching Windows' own filename semantics) -- e.g. two tabs open from
	// different folders that happen to share a file name.
	std::unordered_map<std::wstring, int> nameCounts;
	auto entryNameFor = [&](const std::wstring& path) {
		size_t slash = path.find_last_of(L"/\\");
		std::wstring base = slash == std::wstring::npos ? path : path.substr(slash + 1);
		std::wstring key = base;
		std::transform(key.begin(), key.end(), key.begin(), [](wchar_t c) { return std::towlower(c); });
		int n = ++nameCounts[key];
		if (n == 1) return base;
		size_t dot = base.find_last_of(L'.');
		std::wstring stem = dot == std::wstring::npos ? base : base.substr(0, dot);
		std::wstring ext = dot == std::wstring::npos ? std::wstring() : base.substr(dot);
		wchar_t suffix[16];
		swprintf(suffix, 16, L" (%d)", n);
		return stem + suffix + ext;
	};

	bool anyOk = false;
	for (const auto& path : paths) {
		std::string upath = toUtf8(longPath(path).c_str());
		std::string entryName = toUtf8(entryNameFor(path).c_str());
		fz_buffer* buf = nullptr;
		fz_try(ctx) {
			buf = fz_read_file(ctx, upath.c_str());
			fz_write_zip_entry(ctx, zip, entryName.c_str(), buf, /*compress=*/1);
			anyOk = true;
		}
		fz_always(ctx) { if (buf) fz_drop_buffer(ctx, buf); }
		fz_catch(ctx) { if (skipped) skipped->push_back(path); }
	}

	if (!anyOk) {
		err = "no files could be added";
		fz_drop_zip_writer(ctx, zip);
		fz_drop_context(ctx);
		DeleteFileW(wtemp.c_str());
		return false;
	}

	bool wrote = false;
	fz_try(ctx) { fz_close_zip_writer(ctx, zip); wrote = true; }
	fz_always(ctx) { fz_drop_zip_writer(ctx, zip); }
	fz_catch(ctx) { err = fz_caught_message(ctx); }
	fz_drop_context(ctx);
	if (!wrote) {
		DeleteFileW(wtemp.c_str());
		return false;
	}

	if (!MoveFileExW(wtemp.c_str(), wtarget.c_str(), MOVEFILE_REPLACE_EXISTING)) {
		err = "could not write the output file (it may be open elsewhere)";
		DeleteFileW(wtemp.c_str());
		return false;
	}
	return true;
}

// --- Document-wide transforms (resize/flatten/compress/redact) -------------
namespace {

// Concatenates a page's /Contents (a single stream, or an array of streams
// -- both are legal PDF) into one buffer. Caller owns the result.
fz_buffer* loadPageContentBytes(fz_context* ctx, pdf_obj* page_ref)
{
	pdf_obj* contents = pdf_dict_get(ctx, page_ref, PDF_NAME(Contents));
	fz_buffer* buf = fz_new_buffer(ctx, 1024);
	fz_try(ctx) {
		if (pdf_is_array(ctx, contents)) {
			int n = pdf_array_len(ctx, contents);
			for (int i = 0; i < n; ++i) {
				fz_buffer* part = pdf_load_stream(ctx, pdf_array_get(ctx, contents, i));
				fz_try(ctx) {
					fz_append_buffer(ctx, buf, part);
					fz_append_byte(ctx, buf, '\n');
				}
				fz_always(ctx) { fz_drop_buffer(ctx, part); }
				fz_catch(ctx) { fz_rethrow(ctx); }
			}
		} else if (contents) {
			fz_buffer* part = pdf_load_stream(ctx, contents);
			fz_try(ctx) { fz_append_buffer(ctx, buf, part); }
			fz_always(ctx) { fz_drop_buffer(ctx, part); }
			fz_catch(ctx) { fz_rethrow(ctx); }
		}
	}
	fz_catch(ctx) {
		fz_drop_buffer(ctx, buf);
		fz_rethrow(ctx);
	}
	return buf;
}

// Transforms every annotation on a page by `m`, directly in the page's own
// (unrotated, y-up) PDF space -- the same space the page content is moved in --
// by rewriting /Rect and /QuadPoints. Their appearance streams map their /BBox
// onto /Rect, so they follow for free. Going through MuPDF's page-space
// accessors instead would mix the display (rotated, y-down) space with the
// PDF one and misplace annotations on rotated pages.
void transformPageAnnotations(fz_context* ctx, pdf_obj* page_ref, fz_matrix m)
{
	pdf_obj* annots = pdf_dict_get(ctx, page_ref, PDF_NAME(Annots));
	int n = pdf_is_array(ctx, annots) ? pdf_array_len(ctx, annots) : 0;
	for (int i = 0; i < n; ++i) {
		fz_try(ctx) {
			pdf_obj* a = pdf_array_get(ctx, annots, i);
			if (pdf_is_dict(ctx, a)) {
				if (pdf_obj* rect = pdf_dict_get(ctx, a, PDF_NAME(Rect)); pdf_is_array(ctx, rect))
					pdf_dict_put_rect(ctx, a, PDF_NAME(Rect), fz_transform_rect(pdf_to_rect(ctx, rect), m));
				pdf_obj* qp = pdf_dict_get(ctx, a, PDF_NAME(QuadPoints));
				int qn = pdf_is_array(ctx, qp) ? pdf_array_len(ctx, qp) : 0;
				for (int k = 0; k + 1 < qn; k += 2) {
					fz_point p = fz_transform_point(fz_make_point(pdf_array_get_real(ctx, qp, k), pdf_array_get_real(ctx, qp, k + 1)), m);
					pdf_array_put_drop(ctx, qp, k, pdf_new_real(ctx, p.x));
					pdf_array_put_drop(ctx, qp, k + 1, pdf_new_real(ctx, p.y));
				}
			}
		}
		fz_catch(ctx) {
			// best-effort: leave this annotation as-is and continue with others
		}
	}
}

} // namespace

bool PdfDocument::resizeToA4(std::string& err)
{
	pdf_document* pdf = ctx_ && doc_ ? pdf_document_from_fz_document(ctx_, doc_) : nullptr;
	if (!pdf) { err = "not a PDF"; return false; }
	std::lock_guard<std::recursive_mutex> lock(mutex_);
	bakeOcrLayer(); // so the text layer is scaled along with the page

	constexpr float kA4W = 595.28f, kA4H = 841.89f; // ISO A4, points (1/72")
	fz_try(ctx_) {
		int n = fz_count_pages(ctx_, doc_);
		for (int i = 0; i < n; ++i) {
			pdf_page* pg = pdf_load_page(ctx_, pdf, i);
			fz_try(ctx_) {
				// Work in the page's own UNROTATED user space (what /MediaBox and
				// the content stream are written in), not the rotated shape the
				// viewer shows. A page turned with /Rotate 90 or 270 is displayed
				// with width and height swapped; measuring that and then writing
				// it into /MediaBox while /Rotate stays put turns the result
				// sideways again (a portrait page came out landscape).
				pdf_obj* page_ref = pdf_lookup_page_obj(ctx_, pdf, i);
				fz_rect bound; fz_matrix pageCtm;
				pdf_page_transform(ctx_, pg, &bound, &pageCtm); // bound = unrotated box, PDF space
				pdf_obj* rotObj = pdf_dict_get_inheritable(ctx_, page_ref, PDF_NAME(Rotate));
				int rot = rotObj ? ((pdf_to_int(ctx_, rotObj) % 360) + 360) % 360 : 0;
				const bool sideways = rot == 90 || rot == 270;
				float srcW = bound.x1 - bound.x0, srcH = bound.y1 - bound.y0;
				if (srcW > 0 && srcH > 0) {
					// Landscape A4 for pages DISPLAYED wider than tall, so we're
					// not forcing a landscape document into a portrait box with
					// huge margins.
					const float dispW = sideways ? srcH : srcW, dispH = sideways ? srcW : srcH;
					bool landscape = dispW > dispH;
					float shownW = landscape ? kA4H : kA4W;  // A4 as displayed
					float shownH = landscape ? kA4W : kA4H;
					// ...and the same A4 sheet expressed in unrotated space.
					float targetW = sideways ? shownH : shownW;
					float targetH = sideways ? shownW : shownH;
					float scale = std::min(targetW / srcW, targetH / srcH);
					float tx = (targetW - srcW * scale) / 2.0f;
					float ty = (targetH - srcH * scale) / 2.0f;
					fz_matrix m = fz_concat(fz_translate(-bound.x0, -bound.y0), fz_scale(scale, scale));
					m = fz_concat(m, fz_translate(tx, ty));

					pdf_obj* origRes = pdf_dict_get_inheritable(ctx_, page_ref, PDF_NAME(Resources));
					fz_buffer* content = loadPageContentBytes(ctx_, page_ref);

					// Wrap the existing content as a self-contained Form XObject
					// rather than literally concatenating a "q ... cm" prefix into
					// the raw stream -- a `Do` invocation is atomic to the outer
					// stream, so this can't be broken by a mismatched q/Q balance
					// in the original content (a real-world risk with the naive
					// text-splice approach).
					pdf_obj* xobj = pdf_new_dict(ctx_, pdf, 4);
					pdf_dict_put(ctx_, xobj, PDF_NAME(Type), PDF_NAME(XObject));
					pdf_dict_put(ctx_, xobj, PDF_NAME(Subtype), PDF_NAME(Form));
					pdf_dict_put_rect(ctx_, xobj, PDF_NAME(BBox), bound);
					if (origRes) pdf_dict_put(ctx_, xobj, PDF_NAME(Resources), origRes);
					pdf_obj* xobjRef = pdf_add_stream(ctx_, pdf, content, xobj, 0);
					pdf_drop_obj(ctx_, xobj);
					fz_drop_buffer(ctx_, content);

					pdf_obj* newRes = pdf_new_dict(ctx_, pdf, 1);
					pdf_obj* xobjResDict = pdf_dict_put_dict(ctx_, newRes, PDF_NAME(XObject), 1);
					pdf_dict_puts(ctx_, xobjResDict, "Fx0", xobjRef);
					pdf_dict_put_drop(ctx_, page_ref, PDF_NAME(Resources), newRes);
					pdf_drop_obj(ctx_, xobjRef);

					fz_buffer* newContent = fz_new_buffer(ctx_, 128);
					fz_append_printf(ctx_, newContent, "q %g %g %g %g %g %g cm /Fx0 Do Q",
						m.a, m.b, m.c, m.d, m.e, m.f);
					pdf_obj* contentsRef = pdf_add_stream(ctx_, pdf, newContent, nullptr, 0);
					fz_drop_buffer(ctx_, newContent);
					pdf_dict_put_drop(ctx_, page_ref, PDF_NAME(Contents), contentsRef);
					pdf_dict_put_rect(ctx_, page_ref, PDF_NAME(MediaBox), fz_make_rect(0, 0, targetW, targetH));
					pdf_dict_del(ctx_, page_ref, PDF_NAME(CropBox));
					pdf_dict_del(ctx_, page_ref, PDF_NAME(BleedBox));
					pdf_dict_del(ctx_, page_ref, PDF_NAME(TrimBox));
					pdf_dict_del(ctx_, page_ref, PDF_NAME(ArtBox));

					transformPageAnnotations(ctx_, page_ref, m);
				}
			}
			fz_always(ctx_) { fz_drop_page(ctx_, reinterpret_cast<fz_page*>(pg)); }
			fz_catch(ctx_) { fz_rethrow(ctx_); }
		}
	}
	fz_catch(ctx_) {
		err = fz_caught_message(ctx_);
		return false;
	}
	loadInfo();
	dirty_ = true;
	return true;
}

bool PdfDocument::flattenToImages(std::string& err)
{
	pdf_document* pdf = ctx_ && doc_ ? pdf_document_from_fz_document(ctx_, doc_) : nullptr;
	if (!pdf) { err = "not a PDF"; return false; }
	std::lock_guard<std::recursive_mutex> lock(mutex_);
	discardOcr(); // flatten-to-image deliberately removes all text

	constexpr float kDpi = 200.0f;
	constexpr float kScale = kDpi / 72.0f;
	fz_try(ctx_) {
		int n = fz_count_pages(ctx_, doc_);
		for (int i = 0; i < n; ++i) {
			fz_page* page = fz_load_page(ctx_, doc_, i);
			fz_pixmap* pix = nullptr;
			fz_try(ctx_) {
				fz_rect bound = fz_bound_page(ctx_, page);
				float w = bound.x1 - bound.x0, h = bound.y1 - bound.y0;
				// Same ctm shape as renderPage(): fz_new_pixmap_from_page derives
				// the pixmap's own origin/extent from the page bbox under this
				// matrix, so no manual translate-to-origin is needed here.
				fz_matrix ctm = fz_scale(kScale, kScale);
				pix = fz_new_pixmap_from_page(ctx_, page, ctm, fz_device_rgb(ctx_), 0);

				fz_image* img = fz_new_image_from_pixmap(ctx_, pix, nullptr);
				pdf_obj* imgRef = nullptr;
				fz_try(ctx_) {
					imgRef = pdf_add_image(ctx_, pdf, img);
				}
				fz_always(ctx_) { fz_drop_image(ctx_, img); }
				fz_catch(ctx_) { fz_rethrow(ctx_); }

				pdf_obj* page_ref = pdf_lookup_page_obj(ctx_, pdf, i);
				pdf_obj* newRes = pdf_new_dict(ctx_, pdf, 1);
				pdf_obj* xobjResDict = pdf_dict_put_dict(ctx_, newRes, PDF_NAME(XObject), 1);
				pdf_dict_puts(ctx_, xobjResDict, "Im0", imgRef);
				pdf_dict_put_drop(ctx_, page_ref, PDF_NAME(Resources), newRes);
				pdf_drop_obj(ctx_, imgRef);

				// Image XObjects always map to the unit square -- scale it up to
				// the page's own width/height (in points) and place it at the
				// page's origin to cover the visible area exactly.
				fz_buffer* content = fz_new_buffer(ctx_, 128);
				fz_append_printf(ctx_, content, "q %g 0 0 %g %g %g cm /Im0 Do Q", w, h, bound.x0, bound.y0);
				pdf_obj* contentsRef = pdf_add_stream(ctx_, pdf, content, nullptr, 0);
				fz_drop_buffer(ctx_, content);
				pdf_dict_put_drop(ctx_, page_ref, PDF_NAME(Contents), contentsRef);
				pdf_dict_del(ctx_, page_ref, PDF_NAME(Annots));
			}
			fz_always(ctx_) {
				if (pix) fz_drop_pixmap(ctx_, pix);
				fz_drop_page(ctx_, page);
			}
			fz_catch(ctx_) { fz_rethrow(ctx_); }
		}
		pdf_obj* root = pdf_dict_get(ctx_, pdf_trailer(ctx_, pdf), PDF_NAME(Root));
		if (root) pdf_dict_del(ctx_, root, PDF_NAME(AcroForm));
	}
	fz_catch(ctx_) {
		err = fz_caught_message(ctx_);
		return false;
	}
	loadInfo();
	dirty_ = true;
	return true;
}

namespace {

// Marks a page whose original content has already been sealed into a form
// XObject by isolatePageContents(), so repeated flattens don't nest wrappers.
const char* kFlatBaseMark = "PDFastFlatBase";

// Seals a page's existing content stream(s) inside a Form XObject and replaces
// /Contents with a single "q /PDFastBase Do Q".
//
// WHY: flattenAnnotationsToContent APPENDS the baked annotations to the page's
// content, and PDF concatenates a /Contents array into ONE stream. So the baked
// content inherits whatever graphics state the original left behind -- and
// real-world PDFs (forms exported by Word and friends especially) very often
// leave a dangling `q` or a top-level `cm`. When that happens the baked
// annotations render translated, scaled, and -- with a negative y factor --
// UPSIDE DOWN; flatten again and they're transformed a second time and vanish
// off the page entirely. It looks fine before flattening because MuPDF's own
// renderer draws annotations from a clean state, which is exactly the state
// this restores.
//
// A form XObject invocation is atomic to the enclosing stream (the `Do`
// operator saves and restores the graphics state around it, per the spec), so
// nothing inside can leak out -- the same reasoning resizeToA4() already uses
// for the same hazard. Counting `q`/`Q` to emit balancing `Q`s would NOT be
// enough: a bare top-level `cm` with no `q` at all is perfectly balanced and
// still corrupts everything appended after it.
void isolatePageContents(fz_context* ctx, pdf_document* pdf, pdf_obj* page_ref)
{
	if (pdf_dict_gets(ctx, page_ref, kFlatBaseMark)) return; // already sealed
	pdf_obj* contents = pdf_dict_get(ctx, page_ref, PDF_NAME(Contents));
	if (!contents) return; // nothing to isolate

	fz_buffer* all = nullptr;
	pdf_obj* form = nullptr;
	fz_var(all);
	fz_var(form);
	fz_try(ctx) {
		// Concatenate exactly what the viewer would concatenate, newline-joined
		// (an array's parts are separate lexical units -- joining without one
		// can fuse the last operator of a part to the first of the next).
		all = fz_new_buffer(ctx, 1024);
		if (pdf_is_array(ctx, contents)) {
			int n = pdf_array_len(ctx, contents);
			for (int i = 0; i < n; ++i) {
				fz_buffer* part = pdf_load_stream(ctx, pdf_array_get(ctx, contents, i));
				fz_try(ctx) {
					unsigned char* data = nullptr;
					size_t len = fz_buffer_storage(ctx, part, &data);
					fz_append_data(ctx, all, data, len);
					fz_append_byte(ctx, all, '\n');
				}
				fz_always(ctx) { fz_drop_buffer(ctx, part); }
				fz_catch(ctx) { fz_rethrow(ctx); }
			}
		} else {
			fz_buffer* part = pdf_load_stream(ctx, contents);
			fz_try(ctx) {
				unsigned char* data = nullptr;
				size_t len = fz_buffer_storage(ctx, part, &data);
				fz_append_data(ctx, all, data, len);
				fz_append_byte(ctx, all, '\n');
			}
			fz_always(ctx) { fz_drop_buffer(ctx, part); }
			fz_catch(ctx) { fz_rethrow(ctx); }
		}

		// The form keeps the page's ORIGINAL resources (inheritable -- a page
		// may take them from the Pages tree rather than hold its own).
		pdf_obj* origRes = pdf_dict_get_inheritable(ctx, page_ref, PDF_NAME(Resources));
		// BBox must cover the whole page or content gets clipped away. Use the
		// MediaBox, likewise inheritable.
		fz_rect box = pdf_dict_get_rect(ctx, page_ref, PDF_NAME(MediaBox));
		if (fz_is_empty_rect(box)) {
			pdf_obj* mb = pdf_dict_get_inheritable(ctx, page_ref, PDF_NAME(MediaBox));
			box = mb ? pdf_to_rect(ctx, mb) : fz_make_rect(0, 0, 612, 792);
		}
		form = pdf_new_xobject(ctx, pdf, box, fz_identity, origRes, all);

		// Give the page a FRESH resources dict holding just the wrapper, rather
		// than adding the form into origRes -- the form's own /Resources is
		// origRes, so that would make it reference itself.
		pdf_obj* newRes = pdf_new_dict(ctx, pdf, 1);
		pdf_obj* xo = pdf_dict_put_dict(ctx, newRes, PDF_NAME(XObject), 1);
		pdf_dict_puts(ctx, xo, "PDFastBase", form);
		pdf_dict_put_drop(ctx, page_ref, PDF_NAME(Resources), newRes);

		fz_buffer* invoke = fz_new_buffer(ctx, 32);
		fz_try(ctx) {
			fz_append_string(ctx, invoke, "q /PDFastBase Do Q\n");
			pdf_obj* ref = pdf_add_stream(ctx, pdf, invoke, nullptr, 0);
			pdf_dict_put_drop(ctx, page_ref, PDF_NAME(Contents), ref);
		}
		fz_always(ctx) { fz_drop_buffer(ctx, invoke); }
		fz_catch(ctx) { fz_rethrow(ctx); }

		pdf_dict_puts(ctx, page_ref, kFlatBaseMark, PDF_TRUE);
	}
	fz_always(ctx) {
		pdf_drop_obj(ctx, form);
		fz_drop_buffer(ctx, all);
	}
	fz_catch(ctx) { fz_rethrow(ctx); }
}

} // namespace

bool PdfDocument::flattenAnnotationsToContent(std::string& err)
{
	pdf_document* pdf = ctx_ && doc_ ? pdf_document_from_fz_document(ctx_, doc_) : nullptr;
	if (!pdf) { err = "not a PDF"; return false; }
	std::lock_guard<std::recursive_mutex> lock(mutex_);
	bakeOcrLayer();

	fz_try(ctx_) {
		int n = fz_count_pages(ctx_, doc_);
		for (int i = 0; i < n; ++i) {
			pdf_page* pg = pdf_load_page(ctx_, pdf, i);
			fz_try(ctx_) {
				pdf_obj* page_ref = pdf_lookup_page_obj(ctx_, pdf, i);
				fz_buffer* extra = fz_new_buffer(ctx_, 256);
				fz_try(ctx_) {
					pdf_obj* xobjDict = nullptr;
					int counter = 0;
					// pdf_annot_transform() is the exact placement matrix MuPDF's
					// own renderer uses to draw an annotation's appearance stream
					// (see pdf_process_annot in pdf-interpret.c: "q <matrix> cm
					// /AP Do Q") -- reusing it here means a baked annotation lands
					// pixel-for-pixel where it used to render live.
					auto bake = [&](pdf_annot* a) {
						enum pdf_annot_type type = pdf_annot_type(ctx_, a);
						if (type == PDF_ANNOT_LINK || type == PDF_ANNOT_POPUP) return;
						pdf_obj* ap = pdf_annot_ap(ctx_, a);
						if (!ap) return; // no visible appearance (e.g. a pending redaction mark, or an unfilled field) -- nothing to bake
						if (!xobjDict) {
							// First thing we bake on this page: seal the page's
							// own content into a form XObject so what follows
							// starts from a clean graphics state instead of
							// inheriting a dangling `q`/`cm` from it. Must
							// happen BEFORE the resources below are fetched --
							// it gives the page a fresh /Resources, and reading
							// them first would add the baked XObjects to a dict
							// that is about to be replaced.
							isolatePageContents(ctx_, pdf, page_ref);
							pdf_obj* res = pdf_dict_get(ctx_, page_ref, PDF_NAME(Resources));
							if (!res) res = pdf_dict_put_dict(ctx_, page_ref, PDF_NAME(Resources), 2);
							xobjDict = pdf_dict_get(ctx_, res, PDF_NAME(XObject));
							if (!xobjDict) xobjDict = pdf_dict_put_dict(ctx_, res, PDF_NAME(XObject), 4);
						}
						fz_matrix m = pdf_annot_transform(ctx_, a);
						char name[32];
						// Skip past any name a PREVIOUS flatten already left in
						// this page's resources. Blindly restarting at
						// "FlatAnnot0" would rebind that earlier name to THIS
						// annotation, so the earlier flatten's own `Do` -- still
						// sitting in the content stream -- would draw this one
						// instead, and whatever it had baked would vanish. That
						// is exactly the "flatten, add more text, flatten again
						// and the first text is gone" report.
						do {
							snprintf(name, sizeof(name), "FlatAnnot%d", counter++);
						} while (pdf_dict_gets(ctx_, xobjDict, name) != nullptr);
						pdf_dict_puts(ctx_, xobjDict, name, ap);
						fz_append_printf(ctx_, extra, "q %g %g %g %g %g %g cm /%s Do Q\n",
							m.a, m.b, m.c, m.d, m.e, m.f, name);
					};
					// page->annots (markup: FreeText/Highlight/Ink/...) and
					// page->widgets (AcroForm fields: text/checkbox/radio/...)
					// are two SEPARATE linked lists in MuPDF -- pdf_first_annot
					// only walks the former, so form fields need their own walk
					// via pdf_first_widget or their filled-in values silently
					// never get baked in (confirmed bug: text box annotations
					// flattened fine, but fillable form field text didn't).
					for (pdf_annot* a = pdf_first_annot(ctx_, pg); a; a = pdf_next_annot(ctx_, a)) bake(a);
					for (pdf_annot* w = pdf_first_widget(ctx_, pg); w; w = pdf_next_widget(ctx_, w)) bake(w);
					if (counter > 0) {
						// Append a new content stream rather than replacing the
						// existing one(s) -- the page's original text/vector
						// content is untouched and stays selectable/searchable.
						pdf_obj* contentsRef = pdf_add_stream(ctx_, pdf, extra, nullptr, 0);
						pdf_obj* oldContents = pdf_dict_get(ctx_, page_ref, PDF_NAME(Contents));
						pdf_obj* newContents;
						if (pdf_is_array(ctx_, oldContents)) {
							newContents = pdf_copy_array(ctx_, oldContents);
							pdf_array_push(ctx_, newContents, contentsRef);
						} else {
							newContents = pdf_new_array(ctx_, pdf, 2);
							if (oldContents) pdf_array_push(ctx_, newContents, oldContents);
							pdf_array_push(ctx_, newContents, contentsRef);
						}
						pdf_drop_obj(ctx_, contentsRef);
						pdf_dict_put_drop(ctx_, page_ref, PDF_NAME(Contents), newContents);
					}
					// Now that every appearance is baked into page content, the
					// live annotation objects themselves are just dead weight --
					// delete them. Restart the walk after each delete rather than
					// trying to safely advance past a just-freed node (same
					// pattern as clearPendingRedactions); per-page annotation
					// counts are always small so the O(n^2) worst case is fine.
					// Markup annots only get removed if they actually had a
					// visible appearance that was baked above -- one with no AP
					// (e.g. a pending redaction mark) is left alone. Widgets are
					// unconditionally removed instead: an unchecked checkbox has
					// no appearance for its "Off" state (nothing to bake) but is
					// still a live, interactive form field, and flattening must
					// strip that interactivity regardless of whether anything was
					// drawn for it.
					auto shouldDeleteMarkup = [&](pdf_annot* a) {
						enum pdf_annot_type type = pdf_annot_type(ctx_, a);
						if (type == PDF_ANNOT_LINK || type == PDF_ANNOT_POPUP) return false;
						return pdf_annot_ap(ctx_, a) != nullptr;
					};
					bool foundOne = true;
					while (foundOne) {
						foundOne = false;
						for (pdf_annot* a = pdf_first_annot(ctx_, pg); a; a = pdf_next_annot(ctx_, a)) {
							if (!shouldDeleteMarkup(a)) continue;
							pdf_delete_annot(ctx_, pg, a);
							foundOne = true;
							break;
						}
					}
					foundOne = true;
					while (foundOne) {
						foundOne = false;
						for (pdf_annot* w = pdf_first_widget(ctx_, pg); w; w = pdf_next_widget(ctx_, w)) {
							pdf_delete_annot(ctx_, pg, w);
							foundOne = true;
							break;
						}
					}
				}
				fz_always(ctx_) { fz_drop_buffer(ctx_, extra); }
				fz_catch(ctx_) { fz_rethrow(ctx_); }
			}
			fz_always(ctx_) { fz_drop_page(ctx_, reinterpret_cast<fz_page*>(pg)); }
			fz_catch(ctx_) { fz_rethrow(ctx_); }
		}
		pdf_obj* root = pdf_dict_get(ctx_, pdf_trailer(ctx_, pdf), PDF_NAME(Root));
		if (root) pdf_dict_del(ctx_, root, PDF_NAME(AcroForm));
	}
	fz_catch(ctx_) {
		err = fz_caught_message(ctx_);
		return false;
	}
	loadInfo();
	dirty_ = true;
	return true;
}

bool PdfDocument::convertToGrayscale(std::string& err)
{
	pdf_document* pdf = ctx_ && doc_ ? pdf_document_from_fz_document(ctx_, doc_) : nullptr;
	if (!pdf) { err = "not a PDF"; return false; }
	std::lock_guard<std::recursive_mutex> lock(mutex_);
	bakeOcrLayer();

	fz_try(ctx_) {
		// MuPDF's recolour filter rewrites every colour operator, image and
		// shading in a page's content streams AND its annotations' appearance
		// streams to DeviceGray. Text stays text, so it is still selectable.
		pdf_recolor_options opts = {};
		opts.num_comp = 1;
		int n = fz_count_pages(ctx_, doc_);
		for (int i = 0; i < n; ++i) pdf_recolor_page(ctx_, pdf, i, &opts);
		pdf_remove_output_intents(ctx_, pdf); // a colour intent would contradict the grey pages
	}
	fz_catch(ctx_) {
		err = fz_caught_message(ctx_);
		return false;
	}
	loadInfo();
	dirty_ = true;
	return true;
}

namespace {

// Records, for each image we are tracking, the lowest resolution (pixels per
// inch) it is ever drawn at -- measured from the full transform the page
// interpreter hands a device, so an image placed inside a form XObject that is
// itself scaled on the page (very common for phone scans and "image + text
// layer" PDFs) is measured at what the reader actually sees, not at the size
// it has inside the form.
struct ImageDpiProbe {
	fz_device super;
	const std::unordered_map<fz_image*, int>* tracked;
	std::unordered_map<fz_image*, float>* dpi;
};

void imageDpiFill(fz_context*, fz_device* dev, fz_image* img, fz_matrix ctm, float, fz_color_params)
{
	auto* p = reinterpret_cast<ImageDpiProbe*>(dev);
	if (!p->tracked->count(img)) return;
	float ex = std::sqrt(ctm.a * ctm.a + ctm.b * ctm.b), ey = std::sqrt(ctm.c * ctm.c + ctm.d * ctm.d);
	if (ex <= 0.0f || ey <= 0.0f) return;
	float d = std::min(img->w * 72.0f / ex, img->h * 72.0f / ey);
	auto it = p->dpi->find(img);
	if (it == p->dpi->end()) p->dpi->emplace(img, d);
	else if (d < it->second) it->second = d; // keep enough resolution for its largest use
}

// Downsamples image object `num` so its largest use lands at `targetDpi`, and
// re-encodes it as JPEG -- but only when that really is smaller. Photos and
// scans only: anything with a mask, a Decode array, an index palette or a
// colour key is left exactly as it is. Returns true if the object changed.
bool shrinkImageObject(fz_context* ctx, pdf_document* pdf, int num, fz_image* img, float dpi, int targetDpi, int quality)
{
	bool changed = false;
	fz_pixmap* pix = nullptr;
	fz_pixmap* tmp = nullptr;
	fz_buffer* jpg = nullptr;
	pdf_obj* ref = nullptr;
	fz_var(pix); fz_var(tmp); fz_var(jpg); fz_var(ref); fz_var(changed);
	fz_try(ctx) {
		int nw = std::max(1, static_cast<int>(std::lround(img->w * static_cast<double>(targetDpi) / dpi)));
		int nh = std::max(1, static_cast<int>(std::lround(img->h * static_cast<double>(targetDpi) / dpi)));
		// A JPEG at the target size costs very roughly 0.12 bytes per pixel or more.
		// An image already stored smaller than that (a lossless scan of a mostly
		// white text page, say) can't be beaten, so don't spend seconds decoding and
		// encoding it just to throw the result away.
		int64_t storedLen = pdf_to_int64(ctx, pdf_dict_get(ctx, pdf_load_object(ctx, pdf, num), PDF_NAME(Length)));
		bool worthTrying = storedLen <= 0 || static_cast<double>(storedLen) > 0.12 * nw * nh;
		if (worthTrying && nw < img->w && nh < img->h) {
			int w = nw, h = nh;
			// Decodes at a power-of-two reduction where the format allows it (JPEG
			// scales while decoding), so a 24-megapixel photo is cheap to read.
			pix = fz_get_pixmap_from_image(ctx, img, nullptr, nullptr, &w, &h);
			bool usable = pix && !pix->alpha && pix->w > 0 && pix->h > 0;
			bool toRgb = false;
			if (usable) {
				fz_colorspace* cs = pix->colorspace;
				if (!(cs && (fz_colorspace_is_gray(ctx, cs) || fz_colorspace_is_rgb(ctx, cs)))) {
					tmp = fz_convert_pixmap(ctx, pix, fz_device_rgb(ctx), nullptr, nullptr, fz_default_color_params, 0);
					fz_drop_pixmap(ctx, pix); pix = tmp; tmp = nullptr;
					toRgb = true;
				}
				if (pix->w != nw || pix->h != nh) {
					tmp = fz_scale_pixmap(ctx, pix, 0, 0, static_cast<float>(nw), static_cast<float>(nh), nullptr);
					fz_drop_pixmap(ctx, pix); pix = tmp; tmp = nullptr;
				}
				jpg = fz_new_buffer_from_pixmap_as_jpeg(ctx, pix, fz_default_color_params, quality, 0);
				pdf_obj* o = pdf_load_object(ctx, pdf, num);
				int64_t oldLen = pdf_to_int64(ctx, pdf_dict_get(ctx, o, PDF_NAME(Length)));
				if (oldLen <= 0 || static_cast<int64_t>(fz_buffer_storage(ctx, jpg, nullptr)) < oldLen) {
					ref = pdf_new_indirect(ctx, pdf, num, 0);
					pdf_dict_put_int(ctx, o, PDF_NAME(Width), nw);
					pdf_dict_put_int(ctx, o, PDF_NAME(Height), nh);
					pdf_dict_put_int(ctx, o, PDF_NAME(BitsPerComponent), 8);
					pdf_dict_put(ctx, o, PDF_NAME(Filter), PDF_NAME(DCTDecode));
					pdf_dict_del(ctx, o, PDF_NAME(DecodeParms));
					if (toRgb) pdf_dict_put(ctx, o, PDF_NAME(ColorSpace), PDF_NAME(DeviceRGB));
					pdf_update_stream(ctx, pdf, ref, jpg, 1); // already DCT-encoded
					changed = true;
				}
			}
		}
	}
	fz_always(ctx) {
		if (pix) fz_drop_pixmap(ctx, pix);
		if (tmp) fz_drop_pixmap(ctx, tmp);
		if (jpg) fz_drop_buffer(ctx, jpg);
		if (ref) pdf_drop_obj(ctx, ref);
	}
	fz_catch(ctx) { changed = false; }
	return changed;
}

// The pass MuPDF's own image rewriter cannot do: it measures each image's
// resolution inside a form XObject on its own, without the transform the page
// puts on that form, so a camera photo drawn through a form looks like a
// 72-dpi picture and is never touched. Here every photo is measured at its
// real on-page size first. Returns the number of images shrunk.
int shrinkOversizedImages(fz_context* ctx, pdf_document* pdf, int pageCount)
{
	constexpr int kTarget = 150, kTrigger = 165, kQuality = 75;
	std::unordered_map<fz_image*, int> tracked; // pinned image -> its object number
	std::unordered_map<fz_image*, float> dpi;
	int shrunk = 0;
	fz_device* dev = nullptr;
	fz_var(dev); fz_var(shrunk);
	fz_try(ctx) {
		int len = pdf_xref_len(ctx, pdf);
		for (int i = 1; i < len; ++i) {
			fz_try(ctx) {
				pdf_obj* o = pdf_load_object(ctx, pdf, i);
				if (pdf_is_dict(ctx, o) && pdf_dict_get(ctx, o, PDF_NAME(Subtype)) == PDF_NAME(Image) &&
					pdf_dict_get(ctx, o, PDF_NAME(Mask)) == nullptr && pdf_dict_get(ctx, o, PDF_NAME(Decode)) == nullptr &&
					!pdf_to_bool(ctx, pdf_dict_get(ctx, o, PDF_NAME(ImageMask))) &&
					pdf_dict_get(ctx, o, PDF_NAME(SMaskInData)) == nullptr) {
					pdf_obj* ref = pdf_new_indirect(ctx, pdf, i, 0);
					fz_image* im = nullptr;
					fz_try(ctx) { im = pdf_load_image(ctx, pdf, ref); }
					fz_always(ctx) { pdf_drop_obj(ctx, ref); }
					fz_catch(ctx) { im = nullptr; }
					if (im) {
						bool keep = !im->imagemask && !im->use_colorkey && !im->scalable &&
							!(im->colorspace && (fz_colorspace_is_indexed(ctx, im->colorspace) || fz_colorspace_is_device_n(ctx, im->colorspace) ||
								fz_colorspace_is_lab(ctx, im->colorspace)));
						if (keep) tracked[im] = i;
						else fz_drop_image(ctx, im);
					}
				}
			}
			fz_catch(ctx) { /* one unreadable object doesn't stop the rest */ }
		}
		if (!tracked.empty()) {
			dev = fz_new_device_of_size(ctx, sizeof(ImageDpiProbe));
			auto* probe = reinterpret_cast<ImageDpiProbe*>(dev);
			probe->tracked = &tracked;
			probe->dpi = &dpi;
			dev->fill_image = imageDpiFill;
			for (int p = 0; p < pageCount; ++p) {
				fz_page* pg = nullptr;
				fz_try(ctx) {
					pg = fz_load_page(ctx, reinterpret_cast<fz_document*>(pdf), p);
					fz_run_page_contents(ctx, pg, dev, fz_identity, nullptr);
				}
				fz_always(ctx) { if (pg) fz_drop_page(ctx, pg); }
				fz_catch(ctx) { /* an unreadable page is just not measured */ }
			}
			fz_close_device(ctx, dev);
			for (const auto& kv : dpi) {
				if (kv.second > kTrigger && shrinkImageObject(ctx, pdf, tracked[kv.first], kv.first, kv.second, kTarget, kQuality))
					++shrunk;
			}
		}
	}
	fz_always(ctx) {
		if (dev) fz_drop_device(ctx, dev);
		for (const auto& kv : tracked) fz_drop_image(ctx, kv.first);
	}
	fz_catch(ctx) {}
	return shrunk;
}

} // namespace

bool PdfDocument::compress(std::string& err)
{
	pdf_document* pdf = ctx_ && doc_ ? pdf_document_from_fz_document(ctx_, doc_) : nullptr;
	if (!pdf) { err = "not a PDF"; return false; }
	std::lock_guard<std::recursive_mutex> lock(mutex_);

	// First the photos MuPDF's rewriter can't size correctly (see
	// shrinkOversizedImages); once they are small, its pass below runs fast over
	// them instead of decoding every full-size photo just to leave it alone.
	shrinkOversizedImages(ctx_, pdf, pageCount_);

	// Use MuPDF's own image rewriter (the exact engine behind `mutool clean
	// --image-subsample-dpi ... --image-recompress-method jpeg`) rather than
	// a hand-rolled per-XObject loop. It computes each image's TRUE display
	// DPI from its placement matrix in the content streams (a bare
	// pixels-vs-page-width guess badly under/over-estimates for images not
	// spanning the full page), classifies color/gray/bitonal separately
	// (1-bit scanned pages must NOT become JPEG -- that bloats them; they
	// stay CCITT-fax), and only keeps a re-encoded image when it's actually
	// smaller (WHEN_SMALLER) so this can never grow a file. This is what
	// makes a 30MB image-heavy scan drop by an order of magnitude, which the
	// old loop (which skipped anything under 300 DPI outright) could not.
	//
	// Tunables: color/gray images above 150 DPI are downsampled to 150 DPI
	// and (re)compressed as quality-75 JPEG; that's the standard "good
	// balance" preset (comparable to the online compressors' default
	// "recommended" level) -- visibly clean for scanned documents while
	// giving large reductions. 150 DPI is the threshold most tools settle on
	// for screen-and-normal-print quality.
	char quality[] = "75";
	pdf_image_rewriter_options opt = {};
	opt.color_lossy_image_subsample_method = FZ_SUBSAMPLE_BICUBIC;
	opt.color_lossless_image_subsample_method = FZ_SUBSAMPLE_BICUBIC;
	opt.gray_lossy_image_subsample_method = FZ_SUBSAMPLE_BICUBIC;
	opt.gray_lossless_image_subsample_method = FZ_SUBSAMPLE_BICUBIC;
	opt.bitonal_image_subsample_method = FZ_SUBSAMPLE_AVERAGE;

	constexpr int kColorThreshold = 150, kColorTarget = 150;
	opt.color_lossy_image_subsample_threshold = kColorThreshold;
	opt.color_lossy_image_subsample_to = kColorTarget;
	opt.color_lossless_image_subsample_threshold = kColorThreshold;
	opt.color_lossless_image_subsample_to = kColorTarget;
	opt.gray_lossy_image_subsample_threshold = kColorThreshold;
	opt.gray_lossy_image_subsample_to = kColorTarget;
	opt.gray_lossless_image_subsample_threshold = kColorThreshold;
	opt.gray_lossless_image_subsample_to = kColorTarget;
	// Bitonal (1-bit) images are already compact via fax coding; only touch
	// genuinely oversized ones, and never turn them lossy.
	opt.bitonal_image_subsample_threshold = 400;
	opt.bitonal_image_subsample_to = 300;

	opt.color_lossy_image_recompress_method = FZ_RECOMPRESS_JPEG;
	opt.color_lossless_image_recompress_method = FZ_RECOMPRESS_JPEG;
	opt.gray_lossy_image_recompress_method = FZ_RECOMPRESS_JPEG;
	opt.gray_lossless_image_recompress_method = FZ_RECOMPRESS_JPEG;
	opt.bitonal_image_recompress_method = FZ_RECOMPRESS_FAX;
	opt.color_lossy_image_recompress_quality = quality;
	opt.color_lossless_image_recompress_quality = quality;
	opt.gray_lossy_image_recompress_quality = quality;
	opt.gray_lossless_image_recompress_quality = quality;
	opt.bitonal_image_recompress_quality = quality; // ignored by fax, harmless
	opt.recompress_when = FZ_RECOMPRESS_WHEN_SMALLER;

	fz_try(ctx_) {
		pdf_rewrite_images(ctx_, pdf, &opt);
	}
	fz_catch(ctx_) {
		err = fz_caught_message(ctx_);
		return false;
	}
	dirty_ = true;
	return true;
}

int PdfDocument::pendingRedactionCount()
{
	pdf_document* pdf = ctx_ && doc_ ? pdf_document_from_fz_document(ctx_, doc_) : nullptr;
	if (!pdf) return 0;
	std::lock_guard<std::recursive_mutex> lock(mutex_);
	int total = 0;
	fz_try(ctx_) {
		int n = fz_count_pages(ctx_, doc_);
		for (int i = 0; i < n; ++i) {
			pdf_page* pg = pdf_load_page(ctx_, pdf, i);
			fz_try(ctx_) {
				for (pdf_annot* a = pdf_first_annot(ctx_, pg); a; a = pdf_next_annot(ctx_, a))
					if (pdf_annot_type(ctx_, a) == PDF_ANNOT_REDACT) ++total;
			}
			fz_always(ctx_) { fz_drop_page(ctx_, reinterpret_cast<fz_page*>(pg)); }
			fz_catch(ctx_) { fz_rethrow(ctx_); }
		}
	}
	fz_catch(ctx_) {
		// return whatever was counted before the failure
	}
	return total;
}

bool PdfDocument::applyRedactions(bool whiteBox, std::string& err)
{
	pdf_document* pdf = ctx_ && doc_ ? pdf_document_from_fz_document(ctx_, doc_) : nullptr;
	if (!pdf) { err = "not a PDF"; return false; }
	std::lock_guard<std::recursive_mutex> lock(mutex_);
	// Recognized text must go into the page first, or redacting a scan would
	// black out the picture and still leave the hidden words behind to be
	// saved and copied out.
	bakeOcrLayer();
	fz_try(ctx_) {
		pdf_redact_options opts = {};
		// MuPDF's own black_boxes fill is hardcoded to black (pdf_redact_end_page
		// in pdf-clean.c always emits "0 g" before drawing each mark's rect), so
		// for white we turn that off and draw the box ourselves below, using the
		// same rect-as-content-stream-coordinates trick MuPDF's own path uses.
		opts.black_boxes = whiteBox ? 0 : 1;
		opts.image_method = PDF_REDACT_IMAGE_PIXELS;
		opts.line_art = PDF_REDACT_LINE_ART_REMOVE_IF_TOUCHED;
		opts.text = PDF_REDACT_TEXT_REMOVE;
		int n = fz_count_pages(ctx_, doc_);
		for (int i = 0; i < n; ++i) {
			pdf_page* pg = pdf_load_page(ctx_, pdf, i);
			fz_try(ctx_) {
				std::vector<fz_rect> whiteRects;
				if (whiteBox) {
					// Must capture the marks' rects before pdf_redact_page runs --
					// it deletes every Redact annotation as part of applying.
					// The raw /Rect, in PDF's bottom-up content space (exactly
					// what MuPDF's own black-box path reads). NOT pdf_annot_rect:
					// that returns MuPDF's top-down page space, which drew the box
					// mirrored top-to-bottom -- a white bar over unrelated text.
					for (pdf_annot* a = pdf_first_annot(ctx_, pg); a; a = pdf_next_annot(ctx_, a)) {
						if (pdf_annot_type(ctx_, a) == PDF_ANNOT_REDACT)
							whiteRects.push_back(pdf_dict_get_rect(ctx_, pdf_annot_obj(ctx_, a), PDF_NAME(Rect)));
					}
				}
				pdf_redact_page(ctx_, pdf, pg, &opts);
				if (!whiteRects.empty()) {
					pdf_obj* page_ref = pdf_lookup_page_obj(ctx_, pdf, i);
					fz_buffer* extra = fz_new_buffer(ctx_, 256);
					fz_try(ctx_) {
						fz_append_string(ctx_, extra, "1 g\n");
						for (const fz_rect& r : whiteRects) {
							fz_append_printf(ctx_, extra, "%g %g %g %g re f\n",
								r.x0, r.y0, r.x1 - r.x0, r.y1 - r.y0);
						}
						// Appended as a new content stream rather than replacing the
						// existing one(s), same idiom flattenAnnotationsToContent()
						// uses -- order in the /Contents array is draw order, so this
						// paints on top of whatever pdf_redact_page just left behind.
						pdf_obj* contentsRef = pdf_add_stream(ctx_, pdf, extra, nullptr, 0);
						pdf_obj* oldContents = pdf_dict_get(ctx_, page_ref, PDF_NAME(Contents));
						pdf_obj* newContents;
						if (pdf_is_array(ctx_, oldContents)) {
							newContents = pdf_copy_array(ctx_, oldContents);
							pdf_array_push(ctx_, newContents, contentsRef);
						} else {
							newContents = pdf_new_array(ctx_, pdf, 2);
							if (oldContents) pdf_array_push(ctx_, newContents, oldContents);
							pdf_array_push(ctx_, newContents, contentsRef);
						}
						pdf_drop_obj(ctx_, contentsRef);
						pdf_dict_put_drop(ctx_, page_ref, PDF_NAME(Contents), newContents);
					}
					fz_always(ctx_) { fz_drop_buffer(ctx_, extra); }
					fz_catch(ctx_) { fz_rethrow(ctx_); }
				}
			}
			fz_always(ctx_) { fz_drop_page(ctx_, reinterpret_cast<fz_page*>(pg)); }
			fz_catch(ctx_) { fz_rethrow(ctx_); }
		}
	}
	fz_catch(ctx_) {
		err = fz_caught_message(ctx_);
		return false;
	}
	loadInfo();
	dirty_ = true;
	return true;
}

// --- Edit Text -----------------------------------------------------------------
namespace {

// Structured text of the page's own content stream only.
// fz_new_stext_page_from_page would also run annotations and form widgets,
// whose text isn't in the content stream and so can't be edited in place.
fz_stext_page* contentOnlyStext(fz_context* ctx, fz_page* pg)
{
	fz_stext_page* st = fz_new_stext_page(ctx, fz_bound_page(ctx, pg));
	fz_device* dev = nullptr;
	fz_try(ctx) {
		fz_stext_options opts = {};
		dev = fz_new_stext_device(ctx, st, &opts);
		fz_run_page_contents(ctx, pg, dev, fz_identity, nullptr);
		fz_close_device(ctx, dev);
	}
	fz_always(ctx) { fz_drop_device(ctx, dev); }
	fz_catch(ctx) { fz_drop_stext_page(ctx, st); fz_rethrow(ctx); }
	return st;
}

// Where a character's advance ends, as a point on its baseline.
fz_point baselineEnd(fz_context* ctx, const fz_stext_char* ch, fz_point dir)
{
	float t = (ch->quad.lr.x - ch->origin.x) * dir.x + (ch->quad.lr.y - ch->origin.y) * dir.y;
	// A glyph whose font records no width for it (see reverseFontEncoding) has a
	// zero-width quad even though its outline is drawn and the next glyph sits
	// on top of it. Use the glyph's own width so positions derived from "where
	// this character ends" -- the gap test, and where an edit continues from --
	// are right. Marks and other legitimately zero-width characters have a zero
	// font advance too, so they are left alone.
	if (t < 0.02f * ch->size && ch->c > ' ' && ch->font) {
		int gid = fz_encode_character(ctx, ch->font, ch->c);
		if (gid > 0) {
			float adv = fz_advance_glyph(ctx, ch->font, gid, 0) * ch->size;
			if (adv > t) t = adv;
		}
	}
	return fz_make_point(ch->origin.x + dir.x * t, ch->origin.y + dir.y * t);
}

std::string stripSubsetTag(const char* name)
{
	std::string n = name ? name : "";
	if (n.size() > 7 && n[6] == '+') n = n.substr(7);
	return n;
}

// --- Painted style per glyph -------------------------------------------------
// The structured-text device cannot say whether a glyph is stroked: for fill +
// stroke text (render mode 2) the renderer makes a fill call then a stroke call
// on the same text, and it drops the second one unless COLLECT_STYLES is on
// (which also changes how text is extracted). So a small device of our own
// sees both calls and records, per glyph origin, whether it was filled and/or
// stroked, and the stroke colour and width.
struct GlyphStyle { float x, y; bool filled, stroked; unsigned long strokeColor; float strokeWidth; };
struct StyleDevice { fz_device base; std::vector<GlyphStyle>* out; };

void styleFillText(fz_context*, fz_device* dev, const fz_text* text, fz_matrix ctm, fz_colorspace*,
	const float*, float, fz_color_params)
{
	auto* sd = reinterpret_cast<StyleDevice*>(dev);
	for (const fz_text_span* sp = text->head; sp; sp = sp->next) {
		for (int i = 0; i < sp->len; ++i) {
			fz_point p = fz_transform_point(fz_make_point(sp->items[i].x, sp->items[i].y), ctm);
			sd->out->push_back({ p.x, p.y, true, false, 0, 0 });
		}
	}
}

void styleStrokeText(fz_context* ctx, fz_device* dev, const fz_text* text, const fz_stroke_state* ss,
	fz_matrix ctm, fz_colorspace* cs, const float* color, float, fz_color_params cp)
{
	auto* sd = reinterpret_cast<StyleDevice*>(dev);
	float rgb[3] = { 0, 0, 0 };
	if (cs && color) fz_convert_color(ctx, cs, color, fz_device_rgb(ctx), rgb, nullptr, cp);
	auto b = [](float v) { return static_cast<int>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f)); };
	unsigned long col = RGB(b(rgb[0]), b(rgb[1]), b(rgb[2]));
	// The stroke width is in the text's user space; the ctm carries it to the
	// page (flip/rotation have |det| 1; a scaling `cm` changes it).
	float scale = std::sqrt(std::fabs(ctm.a * ctm.d - ctm.b * ctm.c));
	float w = ss ? ss->linewidth * scale : 0.0f;
	for (const fz_text_span* sp = text->head; sp; sp = sp->next) {
		for (int i = 0; i < sp->len; ++i) {
			fz_point p = fz_transform_point(fz_make_point(sp->items[i].x, sp->items[i].y), ctm);
			sd->out->push_back({ p.x, p.y, false, true, col, w });
		}
	}
}

std::vector<GlyphStyle> collectGlyphStyles(fz_context* ctx, fz_page* pg)
{
	std::vector<GlyphStyle> out;
	fz_device* dev = nullptr;
	fz_try(ctx) {
		StyleDevice* sd = fz_new_derived_device(ctx, StyleDevice);
		dev = &sd->base;
		sd->out = &out;
		dev->fill_text = styleFillText;
		dev->stroke_text = styleStrokeText;
		fz_run_page_contents(ctx, pg, dev, fz_identity, nullptr);
		fz_close_device(ctx, dev);
	}
	fz_always(ctx) { fz_drop_device(ctx, dev); }
	fz_catch(ctx) { out.clear(); } // best effort: runs just keep stext's plain defaults
	return out;
}

// Sets filled/stroked and the stroke colour/width on every glyph from the
// records above (matched by origin, bucketed so a page of text stays cheap).
void applyGlyphStyles(std::vector<TextRun>& runs, const std::vector<GlyphStyle>& styles)
{
	if (styles.empty()) return;
	auto cell = [](float v) { return static_cast<int>(std::lround(v * 2.0f)); }; // half-point cells
	auto key = [](int cx, int cy) { return (static_cast<uint64_t>(static_cast<uint32_t>(cx)) << 32) | static_cast<uint32_t>(cy); };
	std::unordered_map<uint64_t, std::vector<size_t>> grid;
	for (size_t i = 0; i < styles.size(); ++i) grid[key(cell(styles[i].x), cell(styles[i].y))].push_back(i);
	for (TextRun& r : runs) {
		for (TextGlyph& g : r.glyphs) {
			bool any = false, filled = false, stroked = false;
			for (int dx = -1; dx <= 1; ++dx) {
				for (int dy = -1; dy <= 1; ++dy) {
					auto it = grid.find(key(cell(g.x) + dx, cell(g.y) + dy));
					if (it == grid.end()) continue;
					for (size_t i : it->second) {
						const GlyphStyle& s = styles[i];
						if (std::fabs(s.x - g.x) > 0.3f || std::fabs(s.y - g.y) > 0.3f) continue;
						any = true;
						if (s.filled) filled = true;
						if (s.stroked) {
							stroked = true;
							g.strokeColor = s.strokeColor;
							g.strokeWidth = s.strokeWidth;
						}
					}
				}
			}
			if (!any) continue;
			g.filled = filled;
			g.stroked = stroked;
		}
	}
}

// Splits each stext line into runs of one font/size/colour, also breaking at
// gaps wider than 1.5em: on forms a label and its value often share a
// baseline far apart, and re-emitting both as one run would close that gap.
void buildTextRuns(fz_context* ctx, fz_stext_page* st, std::vector<TextRun>& out)
{
	for (fz_stext_block* b = st->first_block; b; b = b->next) {
		if (b->type != FZ_STEXT_BLOCK_TEXT) continue;
		for (fz_stext_line* ln = b->u.t.first_line; ln; ln = ln->next) {
			TextRun cur;
			fz_font* curFont = nullptr;
			float curSize = 0;
			uint32_t curArgb = 0;
			const fz_stext_char* prevReal = nullptr;
			bool anyVisible = false;
			auto flush = [&] {
				while (!cur.glyphs.empty() && cur.glyphs.back().synthetic) {
					cur.glyphs.pop_back();
					cur.text.pop_back();
				}
				if (!cur.glyphs.empty()) {
					cur.visible = anyVisible;
					out.push_back(std::move(cur));
				}
				cur = TextRun();
				prevReal = nullptr;
				anyVisible = false;
			};
			for (fz_stext_char* ch = ln->first_char; ch; ch = ch->next) {
				bool synth = (ch->flags & FZ_STEXT_SYNTHETIC) != 0;
				if (!synth && !cur.glyphs.empty()) {
					bool styleBreak = ch->font != curFont || std::fabs(ch->size - curSize) > 0.05f || ch->argb != curArgb;
					bool gapBreak = false;
					if (prevReal) {
						fz_point e = baselineEnd(ctx, prevReal, ln->dir);
						float gap = (ch->origin.x - e.x) * ln->dir.x + (ch->origin.y - e.y) * ln->dir.y;
						gapBreak = gap > 1.5f * ch->size;
					}
					if (styleBreak || gapBreak) flush();
				}
				if (cur.glyphs.empty()) {
					if (synth) continue; // never start a run on an inferred space
					curFont = ch->font; curSize = ch->size; curArgb = ch->argb;
					cur.fontName = stripSubsetTag(fz_font_name(ctx, ch->font));
					int bold = fz_font_is_bold(ctx, ch->font), italic = fz_font_is_italic(ctx, ch->font);
					cur.family = cleanFontFamily(cur.fontName.c_str(), bold, italic);
					cur.bold = bold != 0; cur.italic = italic != 0;
					cur.size = ch->size;
					cur.color = RGB((ch->argb >> 16) & 0xFF, (ch->argb >> 8) & 0xFF, ch->argb & 0xFF);
					cur.dir = { ln->dir.x, ln->dir.y };
					fz_rect r = fz_rect_from_quad(ch->quad);
					cur.bbox = { r.x0, r.y0, r.x1, r.y1 };
				}
				TextGlyph g;
				g.unicode = ch->c;
				g.fill = RGB((ch->argb >> 16) & 0xFF, (ch->argb >> 8) & 0xFF, ch->argb & 0xFF);
				g.filled = (ch->flags & FZ_STEXT_FILLED) != 0 || !(ch->flags & FZ_STEXT_STROKED);
				g.stroked = (ch->flags & FZ_STEXT_STROKED) != 0;
				g.x = ch->origin.x; g.y = ch->origin.y;
				fz_point e = baselineEnd(ctx, ch, ln->dir);
				g.endX = e.x; g.endY = e.y;
				g.synthetic = synth;
				cur.glyphs.push_back(g);
				if (ch->c <= 0 || ch->c > 0xFFFF) { cur.editable = false; cur.text.push_back(L'?'); }
				else cur.text.push_back(static_cast<wchar_t>(ch->c));
				fz_rect r = fz_rect_from_quad(ch->quad);
				cur.bbox.x0 = std::min(cur.bbox.x0, r.x0); cur.bbox.y0 = std::min(cur.bbox.y0, r.y0);
				cur.bbox.x1 = std::max(cur.bbox.x1, r.x1); cur.bbox.y1 = std::max(cur.bbox.y1, r.y1);
				if (ch->flags & (FZ_STEXT_FILLED | FZ_STEXT_STROKED)) anyVisible = true;
				if (!synth) prevReal = ch;
			}
			flush();
		}
	}
}

// Re-joins pieces of one visual line that the content stream draws apart --
// notably an earlier edit, whose new text is appended at the END of the page
// content, so MuPDF reads it as a separate line. Without this a second edit
// of the same line would only see part of it and draw over the rest.
void mergeAdjacentRuns(std::vector<TextRun>& runs)
{
	for (bool merged = true; merged; ) {
		merged = false;
		for (size_t i = 0; i < runs.size() && !merged; ++i) {
			for (size_t j = 0; j < runs.size() && !merged; ++j) {
				if (i == j) continue;
				TextRun& a = runs[i];
				const TextRun& b = runs[j];
				// Same family + style, not the raw font name: an edit that fell
				// back to the installed font ("ArialMT") must still join the
				// untouched part of its line drawn in the PDF's subset ("Arial").
				if (_wcsicmp(a.family.c_str(), b.family.c_str()) != 0 || a.bold != b.bold || a.italic != b.italic ||
					std::fabs(a.size - b.size) > 0.05f || a.color != b.color || a.visible != b.visible) continue;
				if (std::fabs(a.dir.x - b.dir.x) > 0.01f || std::fabs(a.dir.y - b.dir.y) > 0.01f) continue;
				const TextGlyph& ae = a.glyphs.back();
				const TextGlyph& bs = b.glyphs.front();
				float dx = bs.x - ae.endX, dy = bs.y - ae.endY;
				float along = dx * a.dir.x + dy * a.dir.y;
				float perp = -dx * a.dir.y + dy * a.dir.x;
				if (std::fabs(perp) > 0.1f * a.size || along < -0.3f * a.size || along > 0.6f * a.size) continue;
				if (along > 0.15f * a.size) {
					TextGlyph sp;
					sp.unicode = ' ';
					sp.x = ae.endX; sp.y = ae.endY; sp.endX = bs.x; sp.endY = bs.y;
					sp.synthetic = true;
					a.glyphs.push_back(sp);
					a.text.push_back(L' ');
				}
				a.glyphs.insert(a.glyphs.end(), b.glyphs.begin(), b.glyphs.end());
				a.text += b.text;
				a.bbox.x0 = std::min(a.bbox.x0, b.bbox.x0); a.bbox.y0 = std::min(a.bbox.y0, b.bbox.y0);
				a.bbox.x1 = std::max(a.bbox.x1, b.bbox.x1); a.bbox.y1 = std::max(a.bbox.y1, b.bbox.y1);
				a.editable = a.editable && b.editable;
				runs.erase(runs.begin() + static_cast<std::ptrdiff_t>(j));
				merged = true;
			}
		}
	}
}

// Glyphs to drop from the content stream, by exact origin (PDF space) and
// character. Matching the origin rather than a box is what keeps an edit from
// ever catching text on a neighbouring line or word.
struct RemovalTarget { float x, y, tol; int unicode; };
struct RemovalState { std::vector<RemovalTarget> targets; int removed = 0; };

int removeMatchingGlyph(fz_context*, void* opaque, int* ucsbuf, int ucslen, fz_matrix trm, fz_matrix ctm,
	fz_rect, int, float, float)
{
	auto* st = static_cast<RemovalState*>(opaque);
	fz_matrix m = fz_concat(trm, ctm); // m.e/m.f = this glyph's origin
	for (const RemovalTarget& t : st->targets) {
		if (std::fabs(m.e - t.x) > t.tol || std::fabs(m.f - t.y) > t.tol) continue;
		for (int i = 0; i < ucslen; ++i)
			if (ucsbuf[i] == t.unicode) { ++st->removed; return 1; }
	}
	return 0;
}

// Finds the page resource whose loaded font IS `want` (the fz_font the text
// was drawn with), searching form XObjects too.
void findFontResource(fz_context* ctx, pdf_document* pdf, pdf_obj* res, pdf_resource_stack* parent,
	fz_font* want, pdf_obj*& hitObj, pdf_font_desc*& hitDesc, int depth, std::vector<int>& seen)
{
	if (!res || hitDesc || depth > 4) return;
	pdf_resource_stack stack{ parent, res };
	pdf_obj* fonts = pdf_dict_get(ctx, res, PDF_NAME(Font));
	for (int i = 0, n = pdf_dict_len(ctx, fonts); i < n && !hitDesc; ++i) {
		pdf_obj* f = pdf_dict_get_val(ctx, fonts, i);
		pdf_font_desc* d = nullptr;
		fz_try(ctx) { d = pdf_load_font(ctx, pdf, &stack, f); }
		fz_catch(ctx) { d = nullptr; }
		if (d && d->font == want) { hitObj = f; hitDesc = d; }
		else if (d) pdf_drop_font(ctx, d);
	}
	pdf_obj* xobjs = pdf_dict_get(ctx, res, PDF_NAME(XObject));
	for (int i = 0, n = pdf_dict_len(ctx, xobjs); i < n && !hitDesc; ++i) {
		pdf_obj* x = pdf_dict_get_val(ctx, xobjs, i);
		if (!pdf_name_eq(ctx, pdf_dict_get(ctx, x, PDF_NAME(Subtype)), PDF_NAME(Form))) continue;
		int num = pdf_to_num(ctx, x);
		if (num && std::find(seen.begin(), seen.end(), num) != seen.end()) continue;
		seen.push_back(num);
		findFontResource(ctx, pdf, pdf_dict_get(ctx, x, PDF_NAME(Resources)), &stack, want, hitObj, hitDesc, depth + 1, seen);
	}
}

int cmapCodeBytes(pdf_cmap* cm)
{
	for (; cm; cm = cm->usecmap) {
		if (cm->codespace_len <= 0) continue;
		int n = cm->codespace[0].n;
		for (int i = 1; i < cm->codespace_len; ++i)
			if (cm->codespace[i].n != n) return 0;
		return n;
	}
	return 0;
}

// A new Type0 font object copied from `tmpl` (one made by pdf_add_cid_font)
// but with its own embedded font program `fontFile`. The CIDFont dictionary,
// descriptor and font file are fresh objects; /W and /ToUnicode, identical
// for every copy, stay shared.
pdf_obj* cidFontWithFile(fz_context* ctx, pdf_document* pdf, pdf_obj* tmpl, fz_buffer* fontFile)
{
	pdf_obj* ffDict = nullptr;
	pdf_obj* ff = nullptr;
	pdf_obj* fd = nullptr;
	pdf_obj* cid = nullptr;
	pdf_obj* arr = nullptr;
	pdf_obj* type0 = nullptr;
	pdf_obj* out = nullptr;
	fz_try(ctx) {
		pdf_obj* tCid = pdf_array_get(ctx, pdf_dict_get(ctx, tmpl, PDF_NAME(DescendantFonts)), 0);
		pdf_obj* tFd = pdf_dict_get(ctx, tCid, PDF_NAME(FontDescriptor));
		ffDict = pdf_new_dict(ctx, pdf, 1);
		pdf_dict_put_int(ctx, ffDict, PDF_NAME(Length1), static_cast<int64_t>(fz_buffer_storage(ctx, fontFile, nullptr)));
		ff = pdf_add_stream(ctx, pdf, fontFile, ffDict, 0);
		fd = pdf_copy_dict(ctx, tFd);
		pdf_dict_put(ctx, fd, PDF_NAME(FontFile2), ff);
		cid = pdf_copy_dict(ctx, tCid);
		pdf_dict_put_drop(ctx, cid, PDF_NAME(FontDescriptor), pdf_add_object(ctx, pdf, fd));
		arr = pdf_new_array(ctx, pdf, 1);
		pdf_array_push_drop(ctx, arr, pdf_add_object(ctx, pdf, cid));
		type0 = pdf_copy_dict(ctx, tmpl);
		pdf_dict_put(ctx, type0, PDF_NAME(DescendantFonts), arr);
		out = pdf_add_object(ctx, pdf, type0);
	}
	fz_always(ctx) {
		pdf_drop_obj(ctx, ffDict);
		pdf_drop_obj(ctx, ff);
		pdf_drop_obj(ctx, fd);
		pdf_drop_obj(ctx, cid);
		pdf_drop_obj(ctx, arr);
		pdf_drop_obj(ctx, type0);
	}
	fz_catch(ctx) { fz_rethrow(ctx); }
	return out;
}

// Whether `gid` actually draws something. Not fz_is_empty_rect on
// fz_bound_glyph: MuPDF caches an outline-less glyph's box as 0..1e-7 (so it
// isn't re-measured), which is NOT "empty" -- every glyph a subset had emptied
// out passed that test, and an edit reusing such a font drew blanks.
bool glyphHasInk(fz_context* ctx, fz_font* font, int gid)
{
	fz_rect b = fz_bound_glyph(ctx, font, gid, fz_identity); // em units
	return (b.x1 - b.x0) > 1e-3f || (b.y1 - b.y0) > 1e-3f;
}

// unicode -> character code for every glyph this font can actually draw. An
// embedded font is usually a SUBSET, so a code with a Unicode mapping can
// still have an empty outline -- those are left out (space excepted).
std::unordered_map<int, unsigned> reverseFontEncoding(fz_context* ctx, pdf_font_desc* d, int& bytes)
{
	std::unordered_map<int, unsigned> out;
	bytes = d->wmode == 0 ? cmapCodeBytes(d->encoding) : 0;
	if (bytes != 1 && bytes != 2) return out;
	unsigned maxCode = bytes == 1 ? 0xFFu : 0xFFFFu;
	for (unsigned code = 0; code <= maxCode; ++code) {
		int cid = pdf_lookup_cmap(d->encoding, code);
		if (cid < 0) continue;
		int ucs[PDF_MRANGE_CAP];
		int len = d->to_unicode ? pdf_lookup_cmap_full(d->to_unicode, cid, ucs) : 0;
		if (len == 0 && static_cast<size_t>(cid) < d->cid_to_ucs_len) { ucs[0] = d->cid_to_ucs[cid]; len = 1; }
		if (len != 1 || ucs[0] <= 0 || ucs[0] == 0xFFFD || out.count(ucs[0])) continue;
		int gid = pdf_font_cid_to_gid(ctx, d, cid);
		if (gid <= 0) continue;
		if (ucs[0] != ' ') {
			if (!glyphHasInk(ctx, d->font, gid)) continue;
			// The advance the PDF itself records for this code is what every
			// viewer uses to space the NEXT glyph. A font can carry the outline
			// yet list no width for it (a producer only fills /Widths for the
			// characters it actually used: here, no capital W), which makes it
			// advance 0 so the following letter is drawn on top of it. Only
			// reuse a glyph with a sane recorded width.
			float recorded = pdf_lookup_hmtx(ctx, d, cid).w / 1000.0f;
			if (recorded <= 0.0f) continue;
			float program = fz_advance_glyph(ctx, d->font, gid, 0);
			if (program > 0.05f && std::fabs(recorded - program) > 0.3f * program) continue;
		}
		out[ucs[0]] = code;
	}
	return out;
}

} // namespace

std::vector<TextRun> PdfDocument::textRuns(int page)
{
	std::vector<TextRun> out;
	if (!ctx_ || !doc_ || !authed_ || page < 0 || page >= pageCount_) return out;
	std::lock_guard<std::recursive_mutex> lock(mutex_);
	fz_page* pg = nullptr;
	fz_stext_page* st = nullptr;
	fz_try(ctx_) {
		pg = fz_load_page(ctx_, doc_, page);
		st = contentOnlyStext(ctx_, pg);
		buildTextRuns(ctx_, st, out);
		applyGlyphStyles(out, collectGlyphStyles(ctx_, pg));
		mergeAdjacentRuns(out);
	}
	fz_always(ctx_) {
		if (st) fz_drop_stext_page(ctx_, st);
		if (pg) fz_drop_page(ctx_, pg);
	}
	fz_catch(ctx_) { out.clear(); }
	return out;
}

bool PdfDocument::replaceTextRun(int page, const TextRun& run, const std::wstring& newTextIn,
	std::string& err, std::string& note)
{
	note.clear();
	pdf_document* pdf = ctx_ && doc_ ? pdf_document_from_fz_document(ctx_, doc_) : nullptr;
	if (!pdf) { err = "not a PDF"; return false; }
	if (run.glyphs.empty() || run.glyphs.size() != run.text.size()) { err = "nothing to edit"; return false; }
	if (!run.editable) { err = "this text contains characters that can't be edited"; return false; }

	std::wstring newText;
	for (wchar_t c : newTextIn) if (c != L'\r' && c != L'\n') newText.push_back(c);

	// Everything before the first change stays exactly as the PDF had it.
	size_t k = 0;
	while (k < run.text.size() && k < newText.size() && run.text[k] == newText[k]) ++k;
	std::wstring emit = newText.substr(k);
	std::vector<TextGlyph> removeGlyphs;
	for (size_t i = k; i < run.glyphs.size(); ++i)
		if (!run.glyphs[i].synthetic) removeGlyphs.push_back(run.glyphs[i]);
	if (emit.empty() && removeGlyphs.empty()) return true; // unchanged

	std::lock_guard<std::recursive_mutex> lock(mutex_);
	pdf_page* pg = nullptr;
	fz_stext_page* st = nullptr;
	pdf_font_desc* desc = nullptr;
	fz_font* sysFont = nullptr;
	pdf_obj* fontObj = nullptr; // the font the new text is drawn in; held while ownFontObj
	bool ownFontObj = false;
	fz_buffer* cs = nullptr;
	bool ok = false;
	fz_try(ctx_) {
		pg = pdf_load_page(ctx_, pdf, page);
		fz_matrix pageCtm;
		fz_rect mediabox;
		pdf_page_transform(ctx_, pg, &mediabox, &pageCtm);
		fz_matrix toPdf = fz_invert_matrix(pageCtm);

		// The run's live font: what the content stream actually draws it with,
		// read off the first real glyph being replaced (or the last one kept).
		fz_font* liveFont = nullptr;
		size_t pi = std::min(k, run.glyphs.size() - 1);
		while (pi < run.glyphs.size() && run.glyphs[pi].synthetic) ++pi;
		if (pi >= run.glyphs.size()) {
			pi = std::min(k, run.glyphs.size() - 1);
			while (pi > 0 && run.glyphs[pi].synthetic) --pi;
		}
		const TextGlyph& probe = run.glyphs[pi];
		st = contentOnlyStext(ctx_, reinterpret_cast<fz_page*>(pg));
		for (fz_stext_block* b = st->first_block; b && !liveFont; b = b->next) {
			if (b->type != FZ_STEXT_BLOCK_TEXT) continue;
			for (fz_stext_line* ln = b->u.t.first_line; ln && !liveFont; ln = ln->next)
				for (fz_stext_char* ch = ln->first_char; ch; ch = ch->next)
					if (!(ch->flags & FZ_STEXT_SYNTHETIC) &&
						std::fabs(ch->origin.x - probe.x) < 0.5f && std::fabs(ch->origin.y - probe.y) < 0.5f) {
						liveFont = ch->font;
						break;
					}
		}

		// Encode the new text: the PDF's own font if its glyphs cover it all.
		std::vector<unsigned> codes(emit.size(), 0);
		std::vector<bool> asGap(emit.size(), false); // spaces the font can't draw become a TJ gap
		int codeBytes = 0;
		bool reuse = false;
		if (liveFont && !emit.empty()) {
			std::vector<int> seen;
			pdf_obj* pageRes = pdf_dict_get_inheritable(ctx_, pg->obj, PDF_NAME(Resources));
			findFontResource(ctx_, pdf, pageRes, nullptr, liveFont, fontObj, desc, 0, seen);
			// Held, not borrowed: filtering below can replace the resource
			// dictionary this came from.
			if (fontObj) { pdf_keep_obj(ctx_, fontObj); ownFontObj = true; }
			if (desc) {
				auto rev = reverseFontEncoding(ctx_, desc, codeBytes);
				reuse = codeBytes > 0;
				for (size_t i = 0; i < emit.size() && reuse; ++i) {
					auto it = rev.find(emit[i]);
					if (it != rev.end()) codes[i] = it->second;
					else if (emit[i] == L' ') asGap[i] = true;
					else reuse = false;
				}
			}
		}
		if (!emit.empty() && !reuse) {
			if (ownFontObj && fontObj) pdf_drop_obj(ctx_, fontObj);
			fontObj = nullptr;
			ownFontObj = false;
			// Fall back to the installed Windows font of the same name.
			int bold = run.bold, italic = run.italic;
			std::string family = toUtf8(cleanFontFamily(run.fontName.c_str(), bold, italic).c_str());
			sysFont = loadWindowsFontImpl(ctx_, run.fontName.c_str(), bold, italic, false);
			if (sysFont) {
				note = "Some typed characters aren't in this PDF's copy of the font, so the installed \"" +
					family + "\" was used.";
			} else {
				sysFont = loadWindowsFontImpl(ctx_, "Arial", bold, italic, false);
				if (!sysFont) fz_throw(ctx_, FZ_ERROR_GENERIC, "no usable font installed");
				family = "Arial";
				note = "The font \"" + run.fontName + "\" isn't installed on this PC, so Arial was used.";
			}
			for (size_t i = 0; i < emit.size(); ++i) {
				int gid = fz_encode_character(ctx_, sysFont, emit[i]);
				if (gid > 0) codes[i] = static_cast<unsigned>(gid);
				else if (emit[i] == L' ') asGap[i] = true;
				else fz_throw(ctx_, FZ_ERROR_GENERIC, "the font has no glyph for one of the typed characters");
			}
			codeBytes = 2; // pdf_add_cid_font: Identity-H, CID == GID
			std::string key = family + (bold ? "|B" : "") + (italic ? "|I" : "");
			std::set<int>& used = editFontGids_[key];
			bool covered = true;
			for (size_t i = 0; i < emit.size(); ++i)
				if (!asGap[i] && !used.count(static_cast<int>(codes[i]))) covered = false;
			auto it = editFontObjs_.find(key);
			// Reuse this session's embedded font only if it already has every
			// glyph needed. A font object is never changed once it exists:
			// MuPDF caches the font it loaded for it, so glyphs added later
			// would draw blank on screen until the file was reopened. A grown
			// glyph set gets a new object; earlier text keeps its own.
			if (it != editFontObjs_.end() && covered) {
				fontObj = pdf_new_indirect(ctx_, pdf, it->second, 0);
			} else {
				used.insert(0);
				for (size_t i = 0; i < emit.size(); ++i) if (!asGap[i]) used.insert(static_cast<int>(codes[i]));
				// The whole installed font is ~800KB (Calibri); embed only the
				// glyphs edits have used. CID mode keeps every glyph's number,
				// so CID == GID still holds.
				fz_buffer* fontFile = nullptr;
				fz_try(ctx_) {
					std::vector<int> gids(used.begin(), used.end());
					fontFile = fz_subset_ttf_for_gids(ctx_, sysFont->buffer, gids.data(), static_cast<int>(gids.size()), 0, 1);
				}
				fz_catch(ctx_) { fontFile = fz_keep_buffer(ctx_, sysFont->buffer); } // full font: bigger, still correct
				// pdf_add_cid_font builds the widths and ToUnicode from the full
				// font, but hands back the SAME object for the same font file
				// every time -- so treat it as a read-only template and copy it.
				pdf_obj* tmpl = nullptr;
				fz_buffer* none = nullptr;
				fz_try(ctx_) {
					tmpl = pdf_add_cid_font(ctx_, pdf, sysFont);
					fontObj = cidFontWithFile(ctx_, pdf, tmpl, fontFile);
					// Nothing draws with the template, but it still holds the WHOLE
					// installed font -- and a save that falls back to incremental
					// writes even unreferenced objects. Empty its font file.
					pdf_obj* tFf = pdf_dict_get(ctx_, pdf_dict_get(ctx_, pdf_array_get(ctx_,
						pdf_dict_get(ctx_, tmpl, PDF_NAME(DescendantFonts)), 0), PDF_NAME(FontDescriptor)), PDF_NAME(FontFile2));
					if (tFf) {
						none = fz_new_buffer(ctx_, 1);
						pdf_update_stream(ctx_, pdf, tFf, none, 0);
						pdf_dict_put_int(ctx_, tFf, PDF_NAME(Length1), 0);
					}
				}
				fz_always(ctx_) {
					pdf_drop_obj(ctx_, tmpl);
					fz_drop_buffer(ctx_, fontFile);
					fz_drop_buffer(ctx_, none);
				}
				fz_catch(ctx_) { fz_rethrow(ctx_); }
				editFontObjs_[key] = pdf_to_num(ctx_, fontObj);
			}
			ownFontObj = true;
		}

		// Remove the original glyphs from the first change onwards.
		if (!removeGlyphs.empty()) {
			RemovalState rs;
			float tol = std::max(0.5f, run.size * 0.08f);
			for (const TextGlyph& g : removeGlyphs) {
				fz_point p = fz_transform_point(fz_make_point(g.x, g.y), toPdf);
				rs.targets.push_back({ p.x, p.y, tol, g.unicode });
			}
			pdf_sanitize_filter_options sopts = {};
			sopts.opaque = &rs;
			sopts.text_filter = removeMatchingGlyph;
			pdf_filter_factory list[2] = {};
			list[0].filter = pdf_new_sanitize_filter;
			list[0].options = &sopts;
			pdf_filter_options fopts = {};
			fopts.recurse = 0;
			fopts.instance_forms = 1; // text inside a form XObject is edited in a private copy
			fopts.ascii = 1;
			fopts.filters = list;
			pdf_filter_page_contents(ctx_, pdf, pg, &fopts);
			if (rs.removed == 0)
				fz_throw(ctx_, FZ_ERROR_GENERIC, "couldn't find that text in the page content");
		}

		if (!emit.empty()) {
			// Reference the font from the page's own resources (reusing its
			// name if it's already listed), then append the new text as its
			// own content stream. The filter above always leaves the existing
			// content's graphics state balanced, so this starts from the
			// default state rather than inheriting a stray transform.
			pdf_obj* page_ref = pg->obj;
			pdf_obj* res = pdf_dict_get(ctx_, page_ref, PDF_NAME(Resources));
			if (!res) {
				pdf_obj* inh = pdf_dict_get_inheritable(ctx_, page_ref, PDF_NAME(Resources));
				res = inh ? pdf_copy_dict(ctx_, inh) : pdf_new_dict(ctx_, pdf, 2);
				pdf_dict_put_drop(ctx_, page_ref, PDF_NAME(Resources), res);
			}
			pdf_obj* fonts = pdf_dict_get(ctx_, res, PDF_NAME(Font));
			if (!fonts) fonts = pdf_dict_put_dict(ctx_, res, PDF_NAME(Font), 2);
			std::string resName;
			for (int i = 0, n = pdf_dict_len(ctx_, fonts); i < n && resName.empty(); ++i) {
				pdf_obj* v = pdf_dict_get_val(ctx_, fonts, i);
				if (v == fontObj || (pdf_is_indirect(ctx_, v) && pdf_is_indirect(ctx_, fontObj) &&
						pdf_to_num(ctx_, v) == pdf_to_num(ctx_, fontObj)))
					resName = pdf_to_name(ctx_, pdf_dict_get_key(ctx_, fonts, i));
			}
			if (resName.empty()) {
				char name[32];
				int i = 0;
				do { snprintf(name, sizeof(name), "PDFastT%d", i++); } while (pdf_dict_gets(ctx_, fonts, name));
				pdf_dict_puts(ctx_, fonts, name, fontObj);
				resName = name;
			}

			fz_point o = run.glyphs.empty() ? fz_make_point(0, 0)
				: (k < run.glyphs.size() ? fz_make_point(run.glyphs[k].x, run.glyphs[k].y)
					: fz_make_point(run.glyphs.back().endX, run.glyphs.back().endY));
			// New text must not start underneath what is kept before it. When the
			// next glyph's origin lies well before the end of the last kept one
			// (a zero-width glyph in the file, whose neighbours were drawn on top
			// of it), continue from that glyph's real end instead.
			if (k > 0 && k < run.glyphs.size()) {
				size_t pj = k;
				while (pj > 0 && run.glyphs[pj - 1].synthetic) --pj;
				if (pj > 0) {
					const TextGlyph& pg = run.glyphs[pj - 1];
					float along = (o.x - pg.endX) * run.dir.x + (o.y - pg.endY) * run.dir.y;
					if (along < -0.2f * run.size) o = fz_make_point(pg.endX, pg.endY);
				}
			}
			o = fz_transform_point(o, toPdf);
			fz_point d = fz_transform_vector(fz_make_point(run.dir.x, run.dir.y), toPdf);
			float dl = std::sqrt(d.x * d.x + d.y * d.y);
			if (dl < 1e-6f) { d = fz_make_point(1, 0); dl = 1; }
			d.x /= dl; d.y /= dl;
			// Paint like the character just before the edit point (what a word
			// processor does with typed text), or the first one if the edit
			// starts the line -- not the run's first glyph, so a line already
			// mixed by an earlier edit is repaired rather than copied.
			size_t si = 0;
			if (k > 0) { si = std::min(k, run.glyphs.size()) - 1; while (si > 0 && run.glyphs[si].synthetic) --si; }
			const TextGlyph& style = run.glyphs[si];
			unsigned long fillCol = style.fill;
			float r = GetRValue(fillCol) / 255.0f, gr = GetGValue(fillCol) / 255.0f, bl = GetBValue(fillCol) / 255.0f;

			cs = fz_new_buffer(ctx_, 160);
			// Stroke state is a graphics-state setting, so it goes before BT.
			if (style.stroked) {
				fz_append_printf(ctx_, cs, "q %g %g %g rg %g %g %g RG %g w BT /%s %g Tf %d Tr %g %g %g %g %g %g Tm [",
					r, gr, bl,
					GetRValue(style.strokeColor) / 255.0f, GetGValue(style.strokeColor) / 255.0f, GetBValue(style.strokeColor) / 255.0f,
					style.strokeWidth, resName.c_str(), run.size, style.filled ? 2 : 1,
					d.x, d.y, -d.y, d.x, o.x, o.y);
			} else {
				fz_append_printf(ctx_, cs, "q BT /%s %g Tf %g %g %g rg %g %g %g %g %g %g Tm [",
					resName.c_str(), run.size, r, gr, bl, d.x, d.y, -d.y, d.x, o.x, o.y);
			}
			bool inStr = false;
			for (size_t i = 0; i < emit.size(); ++i) {
				if (asGap[i]) {
					if (inStr) { fz_append_string(ctx_, cs, ">"); inStr = false; }
					fz_append_string(ctx_, cs, " -250 "); // a quarter-em, a typical space width
					continue;
				}
				if (!inStr) { fz_append_string(ctx_, cs, "<"); inStr = true; }
				fz_append_printf(ctx_, cs, codeBytes == 1 ? "%02x" : "%04x", codes[i]);
			}
			if (inStr) fz_append_string(ctx_, cs, ">");
			fz_append_string(ctx_, cs, "] TJ ET Q\n");

			pdf_obj* contentsRef = pdf_add_stream(ctx_, pdf, cs, nullptr, 0);
			pdf_obj* oldContents = pdf_dict_get(ctx_, page_ref, PDF_NAME(Contents));
			pdf_obj* newContents;
			if (pdf_is_array(ctx_, oldContents)) {
				newContents = pdf_copy_array(ctx_, oldContents);
				pdf_array_push(ctx_, newContents, contentsRef);
			} else {
				newContents = pdf_new_array(ctx_, pdf, 2);
				if (oldContents) pdf_array_push(ctx_, newContents, oldContents);
				pdf_array_push(ctx_, newContents, contentsRef);
			}
			pdf_drop_obj(ctx_, contentsRef);
			pdf_dict_put_drop(ctx_, page_ref, PDF_NAME(Contents), newContents);
		}
		ok = true;
	}
	fz_always(ctx_) {
		if (cs) fz_drop_buffer(ctx_, cs);
		if (ownFontObj && fontObj) pdf_drop_obj(ctx_, fontObj);
		if (desc) pdf_drop_font(ctx_, desc);
		if (sysFont) fz_drop_font(ctx_, sysFont);
		if (st) fz_drop_stext_page(ctx_, st);
		if (pg) fz_drop_page(ctx_, reinterpret_cast<fz_page*>(pg));
	}
	fz_catch(ctx_) {
		err = fz_caught_message(ctx_);
		ok = false;
	}
	if (ok) dirty_ = true;
	return ok;
}

bool PdfDocument::clearPendingRedactions(std::string& err)
{
	pdf_document* pdf = ctx_ && doc_ ? pdf_document_from_fz_document(ctx_, doc_) : nullptr;
	if (!pdf) { err = "not a PDF"; return false; }
	std::lock_guard<std::recursive_mutex> lock(mutex_);
	bool any = false;
	fz_try(ctx_) {
		int n = fz_count_pages(ctx_, doc_);
		for (int i = 0; i < n; ++i) {
			pdf_page* pg = pdf_load_page(ctx_, pdf, i);
			fz_try(ctx_) {
				// Restart the walk after each delete rather than trying to
				// safely advance past a just-freed node -- redaction counts
				// are always small, so the O(n^2) worst case doesn't matter.
				bool foundOne = true;
				while (foundOne) {
					foundOne = false;
					for (pdf_annot* a = pdf_first_annot(ctx_, pg); a; a = pdf_next_annot(ctx_, a)) {
						if (pdf_annot_type(ctx_, a) == PDF_ANNOT_REDACT) {
							pdf_delete_annot(ctx_, pg, a);
							foundOne = true;
							any = true;
							break;
						}
					}
				}
			}
			fz_always(ctx_) { fz_drop_page(ctx_, reinterpret_cast<fz_page*>(pg)); }
			fz_catch(ctx_) { fz_rethrow(ctx_); }
		}
	}
	fz_catch(ctx_) {
		err = fz_caught_message(ctx_);
		return false;
	}
	if (any) dirty_ = true;
	return true;
}

// ===========================================================================
// OCR for scanned pages
// ===========================================================================
namespace {

constexpr float kOcrDpi = 300.0f;        // render resolution handed to the engine
constexpr float kOcrMaxSide = 4800.0f;   // ... capped for very large sheets
constexpr float kOcrSpaceGap = 0.12f;    // word gap (x line height) that counts as a space

// Is there a space between two neighbouring recognized words? The engine's
// word boxes are tight to the ink, so a gap alone can't tell "fox jumps" from
// "1" + ",284": closing punctuation never takes a space before it.
bool ocrSpaceBetween(const OcrWordPt& a, const OcrWordPt& b, float lineHeight)
{
	if (b.rect.x0 - a.rect.x1 <= kOcrSpaceGap * lineHeight) return false;
	if (!b.text.empty() && wcschr(L",.;:!?)]}%", b.text[0])) return false;
	if (!a.text.empty() && wcschr(L"([{", a.text.back())) return false;
	return true;
}

// The byte WinAnsiEncoding (cp1252) uses for `c`, if it has one.
bool ansiByte(wchar_t c, unsigned char& out)
{
	char b = 0;
	BOOL usedDefault = FALSE;
	int n = WideCharToMultiByte(1252, WC_NO_BEST_FIT_CHARS, &c, 1, &b, 1, nullptr, &usedDefault);
	if (n != 1 || usedDefault) return false;
	unsigned char ub = static_cast<unsigned char>(b);
	if (ub < 0x20) return false;
	out = ub;
	return true;
}

// Adds `overlay` as a new content stream that starts from the page's default
// graphics state: the existing content is bracketed by q ... Q, then the
// overlay follows. A scan whose content leaves a transform behind can't then
// shift or scale the text layer.
void appendOverlayStream(fz_context* ctx, pdf_document* pdf, pdf_obj* pageObj, fz_buffer* overlay)
{
	fz_buffer* head = nullptr;
	fz_buffer* tail = nullptr;
	pdf_obj* headRef = nullptr;
	pdf_obj* tailRef = nullptr;
	pdf_obj* arr = nullptr;
	fz_var(head); fz_var(tail); fz_var(headRef); fz_var(tailRef); fz_var(arr);
	fz_try(ctx) {
		head = fz_new_buffer(ctx, 8);
		fz_append_string(ctx, head, "q\n");
		tail = fz_new_buffer(ctx, 4096);
		fz_append_string(ctx, tail, "\nQ\nq\n");
		fz_append_buffer(ctx, tail, overlay);
		fz_append_string(ctx, tail, "Q\n");
		headRef = pdf_add_stream(ctx, pdf, head, nullptr, 0);
		tailRef = pdf_add_stream(ctx, pdf, tail, nullptr, 0);
		pdf_obj* old = pdf_dict_get(ctx, pageObj, PDF_NAME(Contents));
		arr = pdf_new_array(ctx, pdf, 4);
		pdf_array_push(ctx, arr, headRef);
		if (pdf_is_array(ctx, old)) {
			for (int i = 0, n = pdf_array_len(ctx, old); i < n; ++i)
				pdf_array_push(ctx, arr, pdf_array_get(ctx, old, i));
		} else if (old) {
			pdf_array_push(ctx, arr, old);
		}
		pdf_array_push(ctx, arr, tailRef);
		pdf_dict_put(ctx, pageObj, PDF_NAME(Contents), arr);
	}
	fz_always(ctx) {
		if (head) fz_drop_buffer(ctx, head);
		if (tail) fz_drop_buffer(ctx, tail);
		pdf_drop_obj(ctx, headRef);
		pdf_drop_obj(ctx, tailRef);
		pdf_drop_obj(ctx, arr);
	}
	fz_catch(ctx) { fz_rethrow(ctx); }
}

// Counts small filled shapes: the glyph-sized outlines of text that a "print
// to PDF" step turned into curves, which leaves nothing to select.
struct GlyphShapeProbe {
	fz_device super;
	int shapes = 0;
};

void glyphProbeFillPath(fz_context* ctx, fz_device* dev, const fz_path* path, int, fz_matrix ctm,
	fz_colorspace*, const float*, float, fz_color_params)
{
	fz_rect r = fz_bound_path(ctx, path, nullptr, ctm);
	float w = r.x1 - r.x0, h = r.y1 - r.y0;
	if (w > 0.5f && h > 0.5f && w < 40.0f && h < 40.0f) ++reinterpret_cast<GlyphShapeProbe*>(dev)->shapes;
}

} // namespace

bool PdfDocument::ocrAvailable() { return OcrIsAvailable(); }

bool PdfDocument::pageHasOcr(int page) const
{
	std::lock_guard<std::mutex> ol(ocrMutex_);
	return ocrPages_.find(page) != ocrPages_.end();
}

int PdfDocument::ocrPagesDone() const
{
	std::lock_guard<std::mutex> ol(ocrMutex_);
	int n = 0;
	for (signed char s : ocrState_) if (s == 2) ++n;
	return n;
}

bool PdfDocument::hasOcrToSave() const
{
	std::lock_guard<std::mutex> ol(ocrMutex_);
	return ocrEnabled_ && !ocrPages_.empty();
}

void PdfDocument::discardOcr()
{
	std::lock_guard<std::mutex> ol(ocrMutex_);
	ocrPages_.clear();
	for (auto& s : ocrState_) if (s == 2 || s == 1) s = 3;
}

bool PdfDocument::pageNeedsOcr(int page)
{
	if (!ctx_ || !doc_ || !authed_ || !isPdf_) return false;
	{
		std::lock_guard<std::mutex> ol(ocrMutex_);
		if (page < 0 || page >= static_cast<int>(ocrState_.size())) return false;
		if (ocrState_[page] >= 0) return ocrState_[page] == 1;
	}
	const int gen = docGen_.load();
	bool need = false;
	{
		std::lock_guard<std::recursive_mutex> lock(mutex_);
		fz_page* pg = nullptr;
		fz_stext_page* st = nullptr;
		fz_device* dev = nullptr;
		fz_try(ctx_) {
			pg = fz_load_page(ctx_, doc_, page);
			fz_rect pb = fz_bound_page(ctx_, pg);
			double pageArea = static_cast<double>(pb.x1 - pb.x0) * (pb.y1 - pb.y0);
			st = fz_new_stext_page(ctx_, pb);
			fz_stext_options o = {};
			o.flags = FZ_STEXT_PRESERVE_IMAGES; // keeps the picture's box; nothing is decoded
			dev = fz_new_stext_device(ctx_, st, &o);
			fz_run_page_contents(ctx_, pg, dev, fz_identity, nullptr);
			fz_close_device(ctx_, dev);
			int chars = 0;
			double textArea = 0, imageArea = 0;
			for (fz_stext_block* b = st->first_block; b; b = b->next) {
				if (b->type == FZ_STEXT_BLOCK_IMAGE) {
					fz_rect r = fz_intersect_rect(b->bbox, pb);
					if (!fz_is_empty_rect(r)) imageArea += static_cast<double>(r.x1 - r.x0) * (r.y1 - r.y0);
				} else if (b->type == FZ_STEXT_BLOCK_TEXT) {
					for (fz_stext_line* ln = b->u.t.first_line; ln; ln = ln->next) {
						textArea += static_cast<double>(ln->bbox.x1 - ln->bbox.x0) * (ln->bbox.y1 - ln->bbox.y0);
						for (fz_stext_char* ch = ln->first_char; ch; ch = ch->next)
							if (ch->c > 32) ++chars;
					}
				}
			}
			if (pageArea > 0) {
				double coverage = std::min(1.0, imageArea / pageArea);
				double textFrac = textArea / pageArea;
				// A picture covering the sheet with next to no real text on it,
				// or a full-page picture with only a short stamp / Bates number
				// over it. A page carrying a real amount of text (including an
				// OCR layer from an earlier save) is left alone.
				need = (coverage >= 0.5 && chars < 8) || (coverage >= 0.8 && textFrac < 0.03 && chars < 60);
			}
			if (!need && chars < 300) {
				// No (or little) text and no big picture: is the rest of it text
				// drawn as outlines? Only pages that are mostly unselectable get
				// this extra pass, so a normal digital page never pays for it.
				fz_device* probe = nullptr;
				fz_var(probe);
				fz_try(ctx_) {
					probe = fz_new_device_of_size(ctx_, sizeof(GlyphShapeProbe));
					probe->fill_path = glyphProbeFillPath;
					fz_run_page_contents(ctx_, pg, probe, fz_identity, nullptr);
					fz_close_device(ctx_, probe);
					// A page of text is hundreds of glyph shapes; a plan or a
					// logo has far fewer small ones.
					int shapes = reinterpret_cast<GlyphShapeProbe*>(probe)->shapes;

					// Real text with outlined text beside it (a form printout whose
					// header is live text but whose body is curves): the outlines
					// must clearly outnumber the characters we can already select.
					need = shapes >= 150 && shapes >= 4 * chars;
				}
				fz_always(ctx_) { if (probe) fz_drop_device(ctx_, probe); }
				fz_catch(ctx_) {}
			}
		}
		fz_always(ctx_) {
			if (dev) fz_drop_device(ctx_, dev);
			if (st) fz_drop_stext_page(ctx_, st);
			if (pg) fz_drop_page(ctx_, pg);
		}
		fz_catch(ctx_) { need = false; }
	}
	std::lock_guard<std::mutex> ol(ocrMutex_);
	if (gen == docGen_.load() && page < static_cast<int>(ocrState_.size()) && ocrState_[page] == -1)
		ocrState_[page] = need ? 1 : 0;
	return need;
}

bool PdfDocument::probeNeedsOcr()
{
	if (!isPdf_ || pageCount_ <= 0) return false;
	int probes[3] = { 0, pageCount_ / 2, pageCount_ - 1 };
	int seen = 0, scans = 0, last = -1;
	for (int p : probes) {
		if (p == last) continue;
		last = p;
		++seen;
		if (pageNeedsOcr(p)) ++scans;
	}
	return seen > 0 && scans * 2 >= seen;
}

int PdfDocument::nextOcrPage(int focusPage)
{
	int n = pageCount_;
	if (n <= 0) return -1;
	focusPage = std::max(0, std::min(focusPage, n - 1));
	for (int d = 0; d < n; ++d) {
		for (int sign = 0; sign < 2; ++sign) {
			if (d == 0 && sign == 1) continue;
			int p = sign == 0 ? focusPage + d : focusPage - d;
			if (p < 0 || p >= n) continue;
			signed char s;
			{
				std::lock_guard<std::mutex> ol(ocrMutex_);
				if (p >= static_cast<int>(ocrState_.size())) return -1;
				s = ocrState_[p];
			}
			if (s == 1) return p;
			if (s == -1 && pageNeedsOcr(p)) return p;
		}
	}
	return -1;
}

bool PdfDocument::ocrScanPage(int page, std::string& err)
{
	if (!ctx_ || !doc_ || !authed_) { err = "no document"; return false; }
	if (page < 0 || page >= pageCount_) { err = "bad page"; return false; }
	const int gen = docGen_.load();
	int maxDim = OcrMaxImageDimension();
	if (maxDim <= 0) maxDim = 10000;

	std::vector<unsigned char> gray;
	int pw = 0, ph = 0, ox = 0, oy = 0;
	float scale = 1.0f;
	std::vector<fz_rect> realLines; // text the page already has: OCR must not double it
	bool rendered = false;
	{
		std::lock_guard<std::recursive_mutex> lock(mutex_);
		if (gen != docGen_.load()) { err = "document changed"; return false; }
		fz_page* pg = nullptr;
		fz_pixmap* pix = nullptr;
		fz_device* dev = nullptr;
		fz_stext_page* st = nullptr;
		fz_try(ctx_) {
			pg = fz_load_page(ctx_, doc_, page);
			fz_rect b = fz_bound_page(ctx_, pg);
			float longest = std::max(b.x1 - b.x0, b.y1 - b.y0);
			if (longest <= 0) fz_throw(ctx_, FZ_ERROR_GENERIC, "empty page");
			scale = std::min(kOcrDpi / 72.0f, std::min(kOcrMaxSide, static_cast<float>(maxDim - 8)) / longest);
			fz_matrix ctm = fz_scale(scale, scale);
			fz_irect box = fz_round_rect(fz_transform_rect(b, ctm));
			pix = fz_new_pixmap_with_bbox(ctx_, fz_device_gray(ctx_), box, nullptr, 0);
			fz_clear_pixmap_with_value(ctx_, pix, 0xFF);
			dev = fz_new_draw_device(ctx_, ctm, pix);
			// Page content only: highlights and sticky notes would confuse the engine.
			fz_run_page_contents(ctx_, pg, dev, fz_identity, nullptr);
			fz_close_device(ctx_, dev);
			pw = fz_pixmap_width(ctx_, pix);
			ph = fz_pixmap_height(ctx_, pix);
			ox = pix->x; oy = pix->y;
			int stride = fz_pixmap_stride(ctx_, pix);
			const unsigned char* src = fz_pixmap_samples(ctx_, pix);
			gray.resize(static_cast<size_t>(pw) * ph);
			for (int y = 0; y < ph; ++y)
				memcpy(&gray[static_cast<size_t>(y) * pw], src + static_cast<size_t>(y) * stride, static_cast<size_t>(pw));

			fz_stext_options o = {};
			st = fz_new_stext_page_from_page(ctx_, pg, &o);
			for (fz_stext_block* sb = st->first_block; sb; sb = sb->next) {
				if (sb->type != FZ_STEXT_BLOCK_TEXT) continue;
				for (fz_stext_line* ln = sb->u.t.first_line; ln; ln = ln->next) realLines.push_back(ln->bbox);
			}
			rendered = true;
		}
		fz_always(ctx_) {
			if (st) fz_drop_stext_page(ctx_, st);
			if (dev) fz_drop_device(ctx_, dev);
			if (pix) fz_drop_pixmap(ctx_, pix);
			if (pg) fz_drop_page(ctx_, pg);
		}
		fz_catch(ctx_) { err = fz_caught_message(ctx_); }
	}
	auto markFailed = [&] {
		std::lock_guard<std::mutex> ol(ocrMutex_);
		if (gen == docGen_.load() && page < static_cast<int>(ocrState_.size())) ocrState_[page] = 3;
	};
	if (!rendered) { markFailed(); return false; }

	std::vector<OcrLine> found;
	if (!OcrRecognizeGray8(gray.data(), pw, ph, pw, found, err)) { markFailed(); return false; }
	gray = std::vector<unsigned char>(); // free the page image before the bookkeeping

	std::vector<OcrLinePt> lines;
	for (const OcrLine& l : found) {
		OcrLinePt out;
		bool first = true;
		for (const OcrWord& w : l.words) {
			OcrWordPt wp;
			wp.text = w.text;
			wp.rect = { (w.x + ox) / scale, (w.y + oy) / scale, (w.x + w.w + ox) / scale, (w.y + w.h + oy) / scale };
			if (first) { out.rect = wp.rect; first = false; }
			else {
				out.rect.x0 = std::min(out.rect.x0, wp.rect.x0); out.rect.y0 = std::min(out.rect.y0, wp.rect.y0);
				out.rect.x1 = std::max(out.rect.x1, wp.rect.x1); out.rect.y1 = std::max(out.rect.y1, wp.rect.y1);
			}
			out.words.push_back(std::move(wp));
		}
		if (out.words.empty()) continue;
		// Skip lines that sit on top of text the page already carries.
		double area = static_cast<double>(out.rect.x1 - out.rect.x0) * (out.rect.y1 - out.rect.y0);
		bool dup = false;
		for (const fz_rect& r : realLines) {
			double ix = std::min(out.rect.x1, r.x1) - std::max(out.rect.x0, r.x0);
			double iy = std::min(out.rect.y1, r.y1) - std::max(out.rect.y0, r.y0);
			if (ix > 0 && iy > 0 && area > 0 && ix * iy / area > 0.5) { dup = true; break; }
		}
		if (!dup) lines.push_back(std::move(out));
	}

	std::lock_guard<std::mutex> ol(ocrMutex_);
	if (gen != docGen_.load() || page >= static_cast<int>(ocrState_.size())) { err = "document changed"; return false; }
	if (lines.empty()) { ocrState_[page] = 3; return true; }
	ocrPages_[page] = std::move(lines);
	ocrState_[page] = 2;
	return true;
}

std::vector<PageChar> PdfDocument::ocrChars(int page, std::vector<int>* lineIndex) const
{
	std::vector<PageChar> out;
	std::lock_guard<std::mutex> ol(ocrMutex_);
	auto it = ocrPages_.find(page);
	if (it == ocrPages_.end()) return out;
	const std::vector<OcrLinePt>& lines = it->second;
	for (size_t li = 0; li < lines.size(); ++li) {
		const OcrLinePt& ln = lines[li];
		float lh = ln.rect.y1 - ln.rect.y0;
		size_t before = out.size();
		for (size_t wi = 0; wi < ln.words.size(); ++wi) {
			const OcrWordPt& w = ln.words[wi];
			size_t n = w.text.size();
			if (n == 0) continue;
			float cw = (w.rect.x1 - w.rect.x0) / static_cast<float>(n);
			for (size_t i = 0; i < n; ++i) {
				PageChar pc;
				pc.quad = { w.rect.x0 + cw * i, ln.rect.y0, w.rect.x0 + cw * (i + 1), ln.rect.y1 };
				pc.unicode = w.text[i];
				out.push_back(pc);
				if (lineIndex) lineIndex->push_back(static_cast<int>(li));
			}
			if (wi + 1 < ln.words.size()) {
				const OcrWordPt& nx = ln.words[wi + 1];
				if (ocrSpaceBetween(w, nx, lh)) {
					PageChar sp;
					sp.quad = { w.rect.x1, ln.rect.y0, nx.rect.x0, ln.rect.y1 };
					sp.unicode = L' ';
					out.push_back(sp);
					if (lineIndex) lineIndex->push_back(static_cast<int>(li));
				}
			}
		}
		if (out.size() == before) continue;
		out.back().lineBreakAfter = true;
		bool lastLine = li + 1 == lines.size();
		if (lastLine || lines[li + 1].rect.y0 - ln.rect.y1 > 0.8f * lh) out.back().paragraphBreakAfter = true;
	}
	return out;
}

void PdfDocument::bakeOcrLayer()
{
	// Caller holds mutex_.
	pdf_document* pdf = ctx_ && doc_ ? pdf_document_from_fz_document(ctx_, doc_) : nullptr;
	if (!pdf || !ocrEnabled_) return;
	std::unordered_map<int, std::vector<OcrLinePt>> snapshot;
	{
		std::lock_guard<std::mutex> ol(ocrMutex_);
		if (ocrPages_.empty()) return;
		snapshot = ocrPages_;
	}
	std::vector<int> done;
	for (const auto& kv : snapshot) {
		const int page = kv.first;
		const std::vector<OcrLinePt>& lines = kv.second;
		pdf_page* pg = nullptr;
		fz_buffer* cs = nullptr;
		fz_buffer* cmap = nullptr;
		pdf_obj* font = nullptr;
		pdf_obj* cmapRef = nullptr;
		fz_var(pg); fz_var(cs); fz_var(cmap); fz_var(font); fz_var(cmapRef);
		fz_try(ctx_) {
			if (page < 0 || page >= pageCount_) fz_throw(ctx_, FZ_ERROR_GENERIC, "page gone");
			// Give every character on the page a one-byte code: WinAnsi's own
			// byte when it has one (readable even by tools that ignore the
			// ToUnicode map), otherwise any unused byte, mapped by ToUnicode.
			std::unordered_map<wchar_t, unsigned char> code;
			bool taken[256] = {};
			std::vector<wchar_t> others;
			code[L' '] = 0x20; taken[0x20] = true;
			for (const auto& ln : lines) for (const auto& w : ln.words) for (wchar_t c : w.text) {
				if (code.count(c)) continue;
				unsigned char b;
				if (ansiByte(c, b) && !taken[b]) { code[c] = b; taken[b] = true; }
				else if (std::find(others.begin(), others.end(), c) == others.end()) others.push_back(c);
			}
			for (wchar_t c : others) {
				for (int b = 1; b < 256; ++b) {
					if (!taken[b]) { code[c] = static_cast<unsigned char>(b); taken[b] = true; break; }
				}
			}

			cmap = fz_new_buffer(ctx_, 1024);
			fz_append_string(ctx_, cmap,
				"/CIDInit /ProcSet findresource begin 12 dict begin begincmap\n"
				"/CIDSystemInfo << /Registry (Adobe) /Ordering (UCS) /Supplement 0 >> def\n"
				"/CMapName /Adobe-Identity-UCS def /CMapType 2 def\n"
				"1 begincodespacerange <00> <FF> endcodespacerange\n");
			std::vector<std::pair<unsigned char, wchar_t>> entries;
			for (const auto& kv2 : code) entries.push_back({ kv2.second, kv2.first });
			std::sort(entries.begin(), entries.end());
			for (size_t i = 0; i < entries.size(); i += 100) {
				size_t n = std::min<size_t>(100, entries.size() - i);
				fz_append_printf(ctx_, cmap, "%d beginbfchar\n", static_cast<int>(n));
				for (size_t k = 0; k < n; ++k)
					fz_append_printf(ctx_, cmap, "<%02X> <%04X>\n", entries[i + k].first, static_cast<unsigned>(entries[i + k].second));
				fz_append_string(ctx_, cmap, "endbfchar\n");
			}
			fz_append_string(ctx_, cmap, "endcmap CMapName currentdict /CMap defineresource pop end end\n");
			cmapRef = pdf_add_stream(ctx_, pdf, cmap, nullptr, 0);

			// A non-embedded Helvetica with uniform widths: nothing is ever
			// drawn, so only the advance matters, and every glyph advances
			// 0.5 em (scaled to each word's measured width with Tz below).
			pdf_obj* fontDict = pdf_new_dict(ctx_, pdf, 8);
			fz_try(ctx_) {
				pdf_dict_put(ctx_, fontDict, PDF_NAME(Type), PDF_NAME(Font));
				pdf_dict_put(ctx_, fontDict, PDF_NAME(Subtype), PDF_NAME(Type1));
				pdf_dict_put_drop(ctx_, fontDict, PDF_NAME(BaseFont), pdf_new_name(ctx_, "Helvetica"));
				pdf_dict_put(ctx_, fontDict, PDF_NAME(Encoding), PDF_NAME(WinAnsiEncoding));
				pdf_dict_put_int(ctx_, fontDict, PDF_NAME(FirstChar), 0);
				pdf_dict_put_int(ctx_, fontDict, PDF_NAME(LastChar), 255);
				pdf_obj* widths = pdf_new_array(ctx_, pdf, 256);
				for (int i = 0; i < 256; ++i) pdf_array_push_int(ctx_, widths, 500);
				pdf_dict_put_drop(ctx_, fontDict, PDF_NAME(Widths), widths);
				pdf_dict_put(ctx_, fontDict, PDF_NAME(ToUnicode), cmapRef);
				font = pdf_add_object(ctx_, pdf, fontDict);
			}
			fz_always(ctx_) { pdf_drop_obj(ctx_, fontDict); }
			fz_catch(ctx_) { fz_rethrow(ctx_); }

			pg = pdf_load_page(ctx_, pdf, page);
			fz_matrix pageCtm;
			fz_rect mediabox;
			pdf_page_transform(ctx_, pg, &mediabox, &pageCtm);
			fz_matrix toPdf = fz_invert_matrix(pageCtm);

			cs = fz_new_buffer(ctx_, 4096);
			fz_append_string(ctx_, cs, "BT\n3 Tr\n");
			for (const auto& ln : lines) {
				float lh = ln.rect.y1 - ln.rect.y0;
				if (lh <= 0.5f) continue;
				float size = std::max(1.0f, lh * 0.8f);
				float baseline = ln.rect.y1 - 0.18f * lh;
				fz_append_printf(ctx_, cs, "/PDFastOCR %g Tf\n", size);
				// Words with no real space between them (the engine splits
				// "1,284.50" into three boxes) become one run: text extractors,
				// MuPDF's included, add a space wherever two separately placed
				// strings leave a gap.
				struct Run { std::wstring text; float x0, x1; bool spaceAfter; };
				std::vector<Run> runs;
				for (size_t wi = 0; wi < ln.words.size(); ++wi) {
					const OcrWordPt& w = ln.words[wi];
					if (w.text.empty() || w.rect.x1 - w.rect.x0 <= 0) continue;
					if (!runs.empty() && wi > 0 && !ocrSpaceBetween(ln.words[wi - 1], w, lh)) {
						runs.back().text += w.text;
						runs.back().x1 = w.rect.x1;
					} else {
						if (!runs.empty()) runs.back().spaceAfter = true;
						runs.push_back({ w.text, w.rect.x0, w.rect.x1, false });
					}
				}
				for (const Run& r : runs) {
					size_t n = r.text.size();
					fz_matrix tm = fz_concat(fz_make_matrix(1, 0, 0, -1, r.x0, baseline), toPdf);
					float tz = (r.x1 - r.x0) / (static_cast<float>(n) * 0.5f * size) * 100.0f;
					fz_append_printf(ctx_, cs, "%g %g %g %g %g %g Tm %g Tz <", tm.a, tm.b, tm.c, tm.d, tm.e, tm.f, tz);
					for (wchar_t c : r.text) {
						auto it2 = code.find(c);
						fz_append_printf(ctx_, cs, "%02X", it2 != code.end() ? it2->second : 0x3F);
					}
					if (r.spaceAfter) fz_append_string(ctx_, cs, "20");
					fz_append_string(ctx_, cs, "> Tj\n");
				}
			}
			fz_append_string(ctx_, cs, "ET\n");

			// Per-page resources: the page may share one with others, and each
			// page's text layer has its own code table.
			pdf_obj* pageObj = pg->obj;
			pdf_obj* res0 = pdf_dict_get_inheritable(ctx_, pageObj, PDF_NAME(Resources));
			pdf_obj* res = res0 ? pdf_copy_dict(ctx_, res0) : pdf_new_dict(ctx_, pdf, 2);
			fz_try(ctx_) {
				pdf_obj* fonts0 = pdf_dict_get(ctx_, res, PDF_NAME(Font));
				pdf_obj* fonts = fonts0 ? pdf_copy_dict(ctx_, fonts0) : pdf_new_dict(ctx_, pdf, 2);
				pdf_dict_puts(ctx_, fonts, "PDFastOCR", font);
				pdf_dict_put_drop(ctx_, res, PDF_NAME(Font), fonts);
				pdf_dict_put(ctx_, pageObj, PDF_NAME(Resources), res);
			}
			fz_always(ctx_) { pdf_drop_obj(ctx_, res); }
			fz_catch(ctx_) { fz_rethrow(ctx_); }

			appendOverlayStream(ctx_, pdf, pageObj, cs);
			done.push_back(page);
		}
		fz_always(ctx_) {
			if (pg) fz_drop_page(ctx_, reinterpret_cast<fz_page*>(pg));
			if (cs) fz_drop_buffer(ctx_, cs);
			if (cmap) fz_drop_buffer(ctx_, cmap);
			pdf_drop_obj(ctx_, font);
			pdf_drop_obj(ctx_, cmapRef);
		}
		fz_catch(ctx_) {
			// This page keeps its side-table entry; the save goes ahead without it.
		}
	}
	std::lock_guard<std::mutex> ol(ocrMutex_);
	for (int p : done) {
		ocrPages_.erase(p);
		if (p < static_cast<int>(ocrState_.size())) ocrState_[p] = 0; // it has real text now
	}
}
