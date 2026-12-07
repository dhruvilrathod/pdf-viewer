// RAII wrapper around a MuPDF context + document, plus helpers to render
// a page into a Windows 32-bit top-down BGRA DIB section (ready to BitBlt).
#pragma once

#include <windows.h>
#include <atomic>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

extern "C" {
#include <mupdf/fitz.h>
}

// Forward-declared rather than pulling in mupdf/pdf.h here (keeps this
// header light -- only pdf_document.cpp needs the full PDF-specific API).
extern "C" { typedef struct pdf_annot pdf_annot; }

struct PageSizePt { float w = 0.0f; float h = 0.0f; }; // page size in points (1/72")

// Adds the "\\?\" long-path prefix to an absolute path near/over MAX_PATH so
// Win32/CRT file APIs accept it; shorter paths come back unchanged.
std::wstring LongPathW(const std::wstring& p);

// An axis-aligned rectangle in a page's coordinate space (points).
struct PageRectPt { float x0 = 0, y0 = 0, x1 = 0, y1 = 0; };

// A point in a page's coordinate space (points).
struct PagePointF { float x = 0, y = 0; };

// Interactive form-field kinds we handle.
enum class WidgetKind { None, Text, Checkbox, Radio, Combo, ListBox, Button, Signature };

// Information about a form widget found under a point.
struct WidgetInfo {
	int index = -1;                    // widget index on the page, -1 if none
	WidgetKind kind = WidgetKind::None;
	PageRectPt rect;                   // page-space bounds
	std::string value;                 // current value (UTF-8)
	std::vector<std::string> options;  // choices for combo/list boxes
	bool multiline = false;            // text fields only
};

// One character of a page's extracted text, in reading order.
struct PageChar {
	PageRectPt quad;
	int unicode = 0;
	bool lineBreakAfter = false;  // last char of its line
	bool paragraphBreakAfter = false; // last char of its block
};

// One character of a TextRun: where its glyph sits (baseline origin, page
// space) and where its advance ends along the baseline. `synthetic` marks a
// space MuPDF inferred from a gap -- there's no glyph behind it to remove.
struct TextGlyph {
	int unicode = 0;
	float x = 0, y = 0;       // baseline origin
	float endX = 0, endY = 0; // baseline point at the end of its advance
	bool synthetic = false;
	// How this glyph is painted, so replacement text can match it. Fill +
	// stroke (render mode 2) is how many producers fake a bold face: a heavy
	// white header over a dark band is just white text with a white outline.
	unsigned long fill = 0;        // COLORREF
	bool filled = true;
	bool stroked = false;
	unsigned long strokeColor = 0; // COLORREF; meaningful when stroked
	float strokeWidth = 0;         // page-space points; meaningful when stroked
};

// A stretch of page-content text on one baseline in one font/size/colour --
// the unit the Edit Text tool edits. text[i] corresponds to glyphs[i].
struct TextRun {
	PageRectPt bbox;
	std::wstring text;
	std::vector<TextGlyph> glyphs;
	std::string fontName;     // as the PDF names it (subset tag stripped)
	std::wstring family;      // best-guess Windows family, for the edit box
	bool bold = false, italic = false;
	float size = 0;           // points
	unsigned long color = 0;  // COLORREF
	PagePointF dir{ 1, 0 };   // baseline direction, page space
	bool visible = true;      // false for invisible text (an OCR layer over a scan)
	bool editable = true;     // false if it has characters this tool can't round-trip
};

// One word / line of OCR'd text on a page, in page space (points).
struct OcrWordPt { std::wstring text; PageRectPt rect; };
struct OcrLinePt { std::vector<OcrWordPt> words; PageRectPt rect; };

// Strike-out line designs, all drawn inside the annotation's box (page space,
// y down). The shape is stored in the annotation, so a resize or reopen
// redraws the same design; Horizontal/Vertical add or remove rows/columns as
// the box grows or shrinks.
enum StrikeShape {
	kStrikeInvertedZ = 0,  // top, diagonal top-left -> bottom-right, bottom
	kStrikeZ,              // top, diagonal top-right -> bottom-left, bottom
	kStrikeStraight,       // one horizontal line through the middle
	kStrikeLine,           // single diagonal, top-left -> bottom-right
	kStrikeLineUp,         // single diagonal, bottom-left -> top-right
	kStrikeHorizontal,     // evenly spaced horizontal lines
	kStrikeVertical,       // evenly spaced vertical lines
	kStrikeShapeCount
};
constexpr float kStrikeGapPt = 14.0f;                 // target spacing of Horizontal/Vertical lines
constexpr unsigned long kStrikeKeepColor = 0xFFFFFFFFul; // restyleStrike: leave colour unchanged
struct StrikeSeg { float x0, y0, x1, y1; };           // relative to the box's top-left
// The line segments of `shape` in a w x h box drawn with width lw. Shared by
// the appearance writer, hit-testing and the live preview in the UI.
std::vector<StrikeSeg> StrikeSegments(int shape, float w, float h, float lw);

// An existing markup annotation (free text, highlight, ink, ...) found under
// a point, for click-to-edit / delete support.
// Stamp covers image stamps -- in practice the Sign tool's placed
// signatures (PdfDocument::addImageStamp). Classified rather than lumped
// into Other so a misplaced signature is still findable by annotAt() and can
// therefore be erased/removed like any other markup.
enum class AnnotKind { None, FreeText, Highlight, Ink, Stamp, Other };
struct AnnotInfo {
	int index = -1;    // stable index into this page's pdf_first_annot/next_annot enumeration
	AnnotKind kind = AnnotKind::None;
	PageRectPt rect;
	std::string contents;    // UTF-8, FreeText only
	unsigned long color = 0; // 0xRRGGBB
	float fontSize = 12.0f;  // FreeText only
	std::string font;        // FreeText only, e.g. "Helv"
	bool strike = false;     // Stamp only: strike-out lines -- see addStrikeLines
	int strikeShape = 0;     // StrikeShape, when strike
	float strikeWidth = 0.0f; // pt, when strike
};

// A hyperlink on a page (from the PDF's link annotations): an external URL /
// mailto target, or an internal jump to another page.
struct LinkInfo {
	PageRectPt rect;       // page-space bounds (points), same space as widgets
	std::string uri;       // target URI (UTF-8); external URL/mailto, or internal
	bool external = false; // true = open in browser/mail; false = jump in-document
	int targetPage = -1;   // 0-based destination page for internal links, else -1
};

// A rendered page bitmap. Owns the HBITMAP; deletes it on destruction.
struct PageBitmap {
	HBITMAP hbmp = nullptr;
	int width = 0;   // device pixels
	int height = 0;
	PageBitmap() = default;
	~PageBitmap() { if (hbmp) DeleteObject(hbmp); }
	PageBitmap(const PageBitmap&) = delete;
	PageBitmap& operator=(const PageBitmap&) = delete;
	PageBitmap(PageBitmap&& o) noexcept { *this = std::move(o); }
	PageBitmap& operator=(PageBitmap&& o) noexcept {
		if (this != &o) {
			if (hbmp) DeleteObject(hbmp);
			hbmp = o.hbmp; width = o.width; height = o.height;
			o.hbmp = nullptr; o.width = o.height = 0;
		}
		return *this;
	}
};

class PdfDocument {
public:
	PdfDocument();
	~PdfDocument();

	// Opens the document. Returns false and fills `error` on failure.
	// If the file needs a password, sets needsPassword=true and returns false;
	// call authenticate() then retry loadInfo via reopen (handled by open()).
	bool open(const wchar_t* path, std::string& error, bool& needsPassword);
	// Supply a password for an encrypted document opened but not yet authed.
	bool authenticate(const char* password);
	// True if this document needed a password to open (sticky from open()).
	bool neededPassword() const { return neededPassword_; }
	// True if the PDF currently has any encryption/permission restrictions --
	// requires a password to open, and/or an owner password restricts
	// copy/print/etc even though it opened without one. False for non-PDF docs.
	bool isEncrypted() const;
	// Rewrites the PDF with all encryption removed: no password required
	// afterward and full permissions restored. Same atomic write-verify-
	// replace-reopen safety as save(). There's no way to keep an open-
	// password requirement while only clearing owner restrictions without
	// knowing the original owner password, so this one operation backs both
	// "remove password" and "remove restrictions" in the UI.
	bool removeProtection(const wchar_t* path, std::string& err);
	// Encrypts the PDF with `password`, used as both the user (open) and
	// owner password -- a same-password model, the mirror image of
	// removeProtection() clearing both together (there's no way to keep an
	// open-password requirement while only changing owner restrictions
	// without knowing the original owner password). AES-256, full
	// permissions once opened with this password. Same atomic
	// write-verify-replace-reopen safety as save(). Fails if password is
	// empty.
	bool setPassword(const wchar_t* path, const char* password, std::string& err);
	// Finalize: read page count and sizes. Call after a successful open/auth.
	void loadInfo();
	void close();

	bool isOpen() const { return doc_ != nullptr && authed_; }
	int pageCount() const { return pageCount_; }
	PageSizePt pageSize(int index) const;
	// Page bounding box origin/extent in page space; needed to map search
	// hit coordinates onto rendered pixels the same way renderPage() does.
	PageRectPt pageBound(int index) const;

	// Finds `needle` (UTF-8) on page `index`; returns each match's bounding
	// rectangle in page-space points. Empty needle or no matches => empty.
	std::vector<PageRectPt> searchPage(int index, const char* needle, int maxHits = 500);

	// --- Editing (PDF only) ---------------------------------------------
	bool isPdf() const { return isPdf_; }
	bool dirty() const { return dirty_; }
	void markClean() { dirty_ = false; }

	// Character quads (page space) that fall within `rect` on `page`; used to
	// turn a drag rectangle into text-hugging highlight quads.
	std::vector<PageRectPt> textQuadsInRect(int page, PageRectPt rect);

	// All characters of a page in reading order, for text selection + copy.
	std::vector<PageChar> pageChars(int page);

	// Hyperlinks (link annotations) on a page: external URLs / mailto and
	// internal page jumps, for click-to-open support.
	std::vector<LinkInfo> pageLinks(int page);

	// Existing markup annotations (not form widgets) on a page / under a
	// point, for click-to-edit and delete support.
	std::vector<AnnotInfo> pageAnnots(int page);
	AnnotInfo annotAt(int page, PagePointF pt);
	bool setFreeTextAnnot(int page, int annotIndex, const std::string& utf8,
		float fontSize, unsigned long color, PageRectPt rect, std::string& err);
	bool deleteAnnot(int page, int annotIndex, std::string& err);
	// Moves/resizes an existing annotation to `rect` (page-space points).
	// The annotation's appearance stream stretches its own /BBox onto /Rect,
	// so this rescales what's drawn without regenerating it -- which is what
	// backs dragging a placed signature's resize handles. Safe for any
	// annotation whose Rect is authoritative (Stamp/Square/FreeText/...);
	// pointless for ones whose Rect is derived (Ink/Highlight), where MuPDF
	// recomputes it from the InkList/QuadPoints instead.
	bool setAnnotRect(int page, int annotIndex, PageRectPt rect, std::string& err);
	// Copies an existing annotation to `dstRect` on `dstPage`, reusing its
	// appearance stream rather than re-rendering it -- so a placed signature
	// can be duplicated elsewhere (Ctrl+C / Ctrl+V) with no loss and no need
	// to still have its source bitmap around. Works for any annotation with
	// an /AP; returns false for one without.
	bool duplicateAnnot(int srcPage, int srcAnnotIndex, int dstPage,
		PageRectPt dstRect, std::string& err);

	// Annotation creation. Each returns false + fills `err` on failure and
	// marks the document dirty on success. color is 0xRRGGBB (COLORREF-style).
	bool addHighlight(int page, const std::vector<PageRectPt>& quads,
		unsigned long color, float opacity, std::string& err);
	// Strike-out lines of the given StrikeShape filling rect: a
	// Stamp annotation that can be moved/resized like a signature (setAnnotRect
	// redraws it at the new size, keeping the line width).
	bool addStrikeLines(int page, PageRectPt rect, unsigned long color, float widthPt, int shape, std::string& err);
	// Change design / colour / width of an existing strike-out, in place. shape <0,
	// colour kStrikeKeepColor and width <=0 each mean "leave as is".
	bool restyleStrike(int page, int annotIndex, int shape, unsigned long color, float widthPt, std::string& err);
	bool addInk(int page, const std::vector<std::vector<PagePointF>>& strokes,
		unsigned long color, float widthPt, std::string& err);
	bool addTextBox(int page, PageRectPt rect, const std::string& utf8,
		const std::string& font, float sizePt, unsigned long color, std::string& err);
	// Size (in points) a free-text box must have for MuPDF's appearance
	// generator to lay `utf8` out exactly as typed -- same base-14 metrics,
	// same greedy word-wrap and same 1.2x line height it uses internally.
	// `maxWidthPt` <= 0 means "never wrap" (only explicit newlines break a
	// line). Callers must use this, not GDI text measurement: the on-screen
	// UI font is not Helvetica, so its widths don't predict MuPDF's wrapping.
	PageSizePt measureFreeText(const std::string& utf8, const std::string& font,
		float sizePt, float maxWidthPt) const;
	// Stamps a raster image onto `page`, filling `rect`, as a Stamp annotation
	// whose /AP /N draws the image across its whole bounding box. `bgra` is
	// `w`*`h` premultiplied top-down BGRA (the layout GDI+'s
	// PixelFormat32bppPARGB uses, and what RenderSignature() produces); its
	// alpha channel becomes an /SMask, so a transparent-background signature
	// composites correctly over whatever page content sits underneath.
	// Backs the Sign tool -- this is an ordinary annotation, so a placed
	// signature stays movable/deletable until "Finish & Lock" bakes it in via
	// flattenAnnotationsToContent(). NOT a cryptographic /Sig field: there's
	// no certificate, no signing time, no audit trail, by design.
	bool addImageStamp(int page, PageRectPt rect, const unsigned char* bgra,
		int w, int h, std::string& err);
	// Same kind of movable/resizable image stamp, from an encoded image file's
	// bytes (PNG/JPEG/BMP/GIF/TIFF...), kept in that encoding and turned
	// upright per any EXIF orientation. Backs Insert Image and pasting an
	// image; Flatten Edits Only bakes it into the page like any other stamp.
	bool addEncodedImageStamp(int page, PageRectPt rect, const std::vector<unsigned char>& bytes,
		std::string& err);
	// Upright size of an encoded image in points, at its own DPI (96 if none).
	bool encodedImageSizePt(const std::vector<unsigned char>& bytes, float& wPt, float& hPt,
		std::string& err);

	// Marks a region for redaction (shown as a solid box, black or white --
	// see applyRedactions()). Nothing is actually removed from the page until
	// applyRedactions().
	bool addRedaction(int page, PageRectPt rect, std::string& err);

	// --- OCR for scanned pages (Windows.Media.Ocr) -----------------------
	// A page "needs OCR" when it is essentially one big picture with no real
	// text on it. The answer is cached per page, and checking costs only a
	// text-extraction pass (images are not decoded), so a normal digital PDF
	// is never rasterized or recognized.
	static bool ocrAvailable();
	bool pageNeedsOcr(int page);
	// Samples a few pages: true if most of them are scans. Decides whether
	// the OCR toggle starts out on for a freshly opened document.
	bool probeNeedsOcr();
	// The next page still waiting for OCR, nearest to `focusPage` first; -1
	// when nothing is left. Pages are tested lazily here, so a digital PDF
	// with OCR forced on just walks its pages and finds nothing to do.
	int nextOcrPage(int focusPage);
	// Renders `page`, recognizes it and stores the result. Heavy: meant for a
	// worker thread; holds the document lock only while rendering.
	bool ocrScanPage(int page, std::string& err);
	// The OCR layer is shown (selection / search / copy) and written on save
	// only while enabled. Recognized pages are kept when it is turned off.
	void setOcrLayerEnabled(bool on) { ocrEnabled_ = on; }
	bool ocrLayerEnabled() const { return ocrEnabled_; }
	bool pageHasOcr(int page) const;
	int ocrPagesDone() const;
	bool hasOcrToSave() const;
	// Drops every recognized page without writing it.
	void discardOcr();

	// --- Edit Text (the page's own text, not annotations) ----------------
	// Every run of page-content text on `page` (form fields and annotations
	// excluded -- they aren't part of the content stream).
	std::vector<TextRun> textRuns(int page);
	// Replaces `run`'s text with `newText` in place. Characters up to the
	// first change are left untouched; from there the original glyphs are
	// removed (matched by exact position + character, so nothing else on the
	// page can be caught) and the new text is drawn at the same baseline, size
	// and colour -- in the PDF's own font when its embedded copy has every
	// typed character, else the installed Windows font of the same name (else
	// Arial). `note` explains any such substitution; empty when it matched.
	bool replaceTextRun(int page, const TextRun& run, const std::wstring& newText,
		std::string& err, std::string& note);

	// Forms.
	// All widgets on `page`, for drawing field highlights (like Edge/Acrobat
	// tint fillable fields even before the user interacts with them).
	std::vector<WidgetInfo> pageWidgets(int page);
	WidgetInfo widgetAt(int page, PagePointF pt);
	bool setTextWidget(int page, int widgetIndex, const std::string& utf8, std::string& err);
	bool toggleWidget(int page, int widgetIndex, std::string& err);
	bool setChoiceWidget(int page, int widgetIndex, const std::string& value, std::string& err);

	// --- Page assembly (merge/split/organize) -----------------------------
	// One entry in an ordered page-plan used to rebuild/export a document
	// from pages drawn from this document and/or externally opened files
	// (see openExternalFile()). externalFileIndex == -1 means "a page of
	// this document"; otherwise an index returned by openExternalFile().
	struct PagePlanEntry {
		int externalFileIndex = -1;
		int pageIndex = 0;
		int extraRotation = 0; // 0/90/180/270, added to the source page's own rotation
	};

	// Opens `path` read-only, purely to read its page count/thumbnails and
	// later graft its pages into this document -- used by Merge and
	// Organize's "Insert Pages". Uses THIS document's own fz_context, so its
	// pages can be grafted directly with no cross-context issues. Returns an
	// index to pass as PagePlanEntry::externalFileIndex, or -1 on failure
	// (including password-protected files -- not supported here).
	int openExternalFile(const wchar_t* path, std::string& err);
	int externalPageCount(int fileIndex) const;
	PageSizePt externalPageSize(int fileIndex, int pageIndex) const;
	PageBitmap renderExternalPage(int fileIndex, int pageIndex, float scale);
	// Drops everything opened via openExternalFile(). Safe to call any time;
	// called automatically by rebuildFromPages() and should also be called
	// by the UI when an Organize/Merge session is cancelled.
	void closeExternalFiles();

	// Rebuilds THIS document in place from an ordered page plan (pages may
	// come from this document and/or files opened via openExternalFile()).
	// Marks dirty; does not touch disk. Backs Organize's "Done" and Merge.
	// Known limitation: AcroForm interactive fields lose live fillability
	// (appearance/value survive; the field tree isn't reconstructed).
	bool rebuildFromPages(const std::vector<PagePlanEntry>& entries, std::string& err);

	// Builds a brand-new standalone PDF from a subset of THIS document's
	// pages and writes it directly to `path`; does not affect this
	// document's in-memory state. Backs Split.
	bool exportPages(const std::vector<int>& pageIndices, const wchar_t* path, std::string& err);

	// Builds a brand-new standalone PDF at `outPath` from a list of source
	// files -- images (one page each, embedded at native resolution/quality,
	// no re-encoding), plain text/markdown files (paginated onto A4 pages
	// with a monospace font; markdown gets basic heading/bullet formatting
	// only, no inline emphasis/link parsing), .docx (via ConvertDocxToPdf --
	// see word_convert.h; requires Word installed), and .pdf (its pages are
	// grafted straight in, same as Merge, so an existing PDF can be folded
	// into the combined output too). Each source file starts on a fresh
	// page. Static: doesn't touch any existing PdfDocument's state -- owns
	// its own throwaway fz_context, like verifyPdfFile(). Text content
	// outside the WinAnsi (Latin-1-ish) range renders as '?' -- there's no
	// embedded Unicode font, by design (keeps this a zero-dependency, small,
	// fast path rather than bundling a CJK/Unicode-capable font). Skips
	// individual files that fail (unreadable/corrupt/unsupported image
	// codec/unrecognized extension/Word not installed) and appends them to
	// `skipped` if given, rather than aborting the whole batch -- unless
	// EVERY file fails, in which case it returns false (via `err`) with no
	// output written. .docx conversion runs Word synchronously on the
	// calling thread and can take a while on a large/complex document --
	// there's no progress UI or cancellation, by design (matches this app's
	// other one-shot document operations).
	static bool ConvertFilesToPdf(const std::vector<std::wstring>& paths, const wchar_t* outPath,
		std::string& err, std::vector<std::wstring>* skipped = nullptr);

	// Writes `paths` (arbitrary existing files, not necessarily PDFs) into a
	// new zip archive at `outPath`, one entry per file named after its own
	// filename (deduplicated with " (2)", " (3)", ... on a collision -- e.g.
	// two tabs with the same file name open from different folders).
	// Static, like ConvertFilesToPdf: owns its own throwaway fz_context,
	// doesn't touch any existing PdfDocument's state. Entries are stored
	// uncompressed -- the vendored MuPDF zip writer doesn't implement
	// deflate (see fz_write_zip_entry in third_party/mupdf/source/fitz/zip.c),
	// which is fine here since PDFs are already internally compressed and
	// gain little from a second pass anyway. Skips files that can't be read
	// and appends them to `skipped` if given, unless EVERY file fails, in
	// which case it returns false (via `err`) with no output written.
	static bool ZipFiles(const std::vector<std::wstring>& paths, const wchar_t* outPath,
		std::string& err, std::vector<std::wstring>* skipped = nullptr);

	// Rewraps every page's content in a scale/translate matrix and rewrites
	// its MediaBox to A4 (landscape if the source page is wider than tall),
	// fitting the original content fully inside, centered. Best-effort: also
	// transforms every annotation's rect/quad points by the same matrix so
	// highlights/widgets stay aligned; annotations with unusual custom
	// appearance streams may not re-scale perfectly.
	bool resizeToA4(std::string& err);

	// Renders every page to a raster image (fixed 200 DPI) and replaces its
	// content with just that image, dropping all annotations/form widgets
	// and the document's /AcroForm -- text is no longer selectable/
	// searchable and forms are no longer fillable.
	bool flattenToImages(std::string& err);

	// Bakes every annotation's (and form widget's) appearance stream directly
	// into its page's own content stream -- like flattenToImages, edits become
	// permanent and non-interactive, but the ORIGINAL page content is only
	// appended to, never replaced/rasterized, so pre-existing page text stays
	// selectable/searchable (matches "Microsoft Print to PDF" printing an
	// already-filled form: the fill becomes part of the page, the underlying
	// text doesn't turn into an image). Link and Popup annotations are left
	// alone (no visible appearance / not meant to print). Drops /AcroForm and
	// every baked annotation afterward, same as flattenToImages.
	bool flattenAnnotationsToContent(std::string& err);

	// Converts every page (content, images, shadings and annotation/form
	// appearances) to grayscale. Text stays text, so it remains selectable.
	bool convertToGrayscale(std::string& err);

	// Recompresses images stored at a resolution well beyond their on-page
	// display size (approximated as image-pixel-width vs. host-page-width;
	// a given image is only ever assessed once even if it's used on several
	// pages) down to ~200 DPI as quality-90 JPEG. Text/vector content is
	// never touched. Combined with the stronger write options save() already
	// applies on a full rewrite, this is the "high compression, no visible
	// quality loss" lever from the UI.
	bool compress(std::string& err);

	// Count of pending (not-yet-applied) redaction marks across all pages,
	// for the redact bar's live counter.
	int pendingRedactionCount();
	// Removes every pending redaction mark across all pages without
	// redacting anything. Backs the redact bar's "Clear All".
	bool clearPendingRedactions(std::string& err);
	// Permanently strips text/vector/image content under every pending
	// redaction mark (pdf_redact_page, a solid box drawn in their place) and
	// removes the marks themselves. Irreversible once applied, even before
	// the next save. `whiteBox` draws white instead of the default black --
	// MuPDF's own black_boxes option is hardcoded to black ("0 g" in
	// pdf_redact_end_page), so the white case is done ourselves: black_boxes
	// is left off, and a white-filled rect is appended as a fresh content
	// stream for each mark's rect (captured before pdf_redact_page deletes
	// the marks), mirroring exactly what MuPDF's own black-box path draws.
	bool applyRedactions(bool whiteBox, std::string& err);

	// Saves the document. `incremental` appends changes to the existing file
	// (fast, only valid when saving over the file it was opened from).
	bool save(const wchar_t* path, bool incremental, std::string& err);

	// Render page `index` at `scale` device-pixels-per-point into a BGRA DIB.
	// Thread-safe against other renders on this document (serialized).
	// `rotate` is a view-only quarter turn clockwise (0/90/180/270) baked into
	// the render matrix -- it does NOT touch the document, so page/annotation/
	// text coordinates stay in the page's own upright space and callers that
	// mix rendered pixels with those coordinates must rotate them themselves
	// (see CanvasView::pageRectToView).
	PageBitmap renderPage(int index, float scale, int rotate = 0);
	// Just a rectangle of what renderPage() would produce, in that render's own
	// pixel coordinates (0,0 = its top-left; clamped to its size). Cost follows
	// the rectangle, not the page, so a screenful of a huge page (or of any
	// page at a high zoom) stays cheap. Same rotation / supersampling rules.
	PageBitmap renderRegion(int index, float scale, int rotate, int rx0, int ry0, int rx1, int ry1);
	// Same, but with annotation `annotIndex` temporarily hidden for this one
	// render (flag is restored immediately after) -- used to build the
	// "transparent" background behind an in-progress edit of that annotation
	// without showing its own not-yet-committed old appearance underneath.
	PageBitmap renderPageWithoutAnnot(int index, float scale, int annotIndex);

	fz_context* ctx() const { return ctx_; }
	fz_document* doc() const { return doc_; }

private:
	fz_context* ctx_ = nullptr;
	fz_document* doc_ = nullptr;
	bool authed_ = false;
	bool isPdf_ = false;
	bool dirty_ = false;
	bool neededPassword_ = false;
	// Memoized result of probeFullRewriteRisky() (see its comment in
	// pdf_document.cpp) -- computed at most once per opened file.
	bool fullRewriteProbed_ = false;
	bool fullRewriteRisky_ = false;
	// Each text widget's font size the first time this session touches it
	// (key: page<<32 | widgetIndex) -- see autoFitTextWidgetFontSize().
	std::unordered_map<long long, float> widgetBaseFontSize_;
	// OCR state. ocrState_: -1 unknown, 0 no OCR needed, 1 needed + pending,
	// 2 recognized, 3 attempted and failed/empty (never retried).
	mutable std::mutex ocrMutex_;
	std::vector<signed char> ocrState_;
	std::unordered_map<int, std::vector<OcrLinePt>> ocrPages_;
	std::atomic<bool> ocrEnabled_{ false };
	std::atomic<int> docGen_{ 0 }; // bumped whenever page indices may have changed
	std::vector<PageChar> ocrChars(int page, std::vector<int>* lineIndex = nullptr) const;
	// Writes every recognized page into the PDF as invisible text, then
	// forgets the side table. Caller holds mutex_. No-op if nothing to write.
	void bakeOcrLayer();
	int pageCount_ = 0;
	std::vector<PageSizePt> sizes_;
	std::vector<PageRectPt> bounds_;
	std::wstring openedPath_; // path this document is currently reading from
	// Edit Text's fallback fonts, embedded once per session and reused by
	// object number (family+style -> num). Cleared whenever doc_ is reloaded,
	// since a save renumbers objects.
	std::unordered_map<std::string, int> editFontObjs_;
	std::unordered_map<std::string, std::set<int>> editFontGids_; // glyphs each one must keep

	// Recursive: save() holds this while it calls reopenCurrentPath(), which
	// calls loadInfo(), which also locks -- all on the same (UI) thread.
	mutable std::recursive_mutex mutex_;

	// Extra files opened via openExternalFile() for an in-progress Merge/
	// Organize session; see closeExternalFiles().
	struct ExternalFile {
		fz_document* doc = nullptr;
		std::wstring path;
	};
	std::vector<ExternalFile> externalFiles_;

	// Re-opens openedPath_ into doc_/ctx_, restoring authed_/pageCount_/etc.
	// Used after replacing the on-disk file out from under a live document.
	// authPassword, if non-null, authenticates before loadInfo() runs --
	// required when the just-written file uses compressed object streams
	// (this app's own non-incremental writes always do) AND is newly
	// encrypted: the page tree itself lives inside an encrypted object
	// stream, so counting/loading pages before authenticating throws
	// "corrupt object stream" and silently leaves pageCount_ at 0.
	bool reopenCurrentPath(std::string& err, const char* authPassword = nullptr);
	// Shared atomic write-verify-replace-reopen path behind save(),
	// removeProtection(), and setPassword() (see save()'s comment for why
	// it's never a direct overwrite). stripEncryption forces the output to
	// PDF_ENCRYPT_NONE regardless of what the source was encrypted with.
	// newPassword, if non-null, encrypts the output with that password
	// (AES-256, full permissions) instead; mutually exclusive with
	// stripEncryption in practice (callers only ever pass one).
	bool writeAndReplace(const wchar_t* path, bool incremental, bool stripEncryption, std::string& err,
		const char* newPassword = nullptr);
	// See its definition for why this exists and why it must never run
	// against the live ctx_/doc_.
	bool probeFullRewriteRisky();
	// Shrinks a fixed-size single-line text field's font just enough that
	// `utf8` fits its box, so committed text can never render invisibly
	// clipped -- see the definition for why this doesn't apply to
	// multiline/comb fields or already-auto-size (DA size 0) ones.
	void autoFitTextWidgetFontSize(pdf_annot* w, int page, int widgetIndex, const std::string& utf8);
};
