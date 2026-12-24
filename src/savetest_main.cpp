// Diagnostic tool (not part of the shipped app): exercises PdfDocument's
// exact edit+save code path with no GUI/window involved, to isolate save
// corruption bugs independent of any Win32 input/focus issues.
#include <cstdio>
#include <string>
#include <vector>
#include <map>
#include <cmath>
extern "C" {
#include <mupdf/pdf.h>
}
#include "pdf_document.h"
#include "webview_convert.h"
#include "signature.h"
#include <gdiplus.h>
#include <cmath>

namespace {
std::string ToUtf8(const wchar_t* w)
{
	if (!w) return {};
	int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
	if (n <= 0) return {};
	std::string s(static_cast<size_t>(n - 1), '\0');
	WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
	return s;
}
} // namespace

int wmain(int argc, wchar_t** argv)
{
	if (argc < 3) {
		std::fwprintf(stderr, L"usage: %s input.pdf output.pdf [incremental]\n", argv[0]);
		std::fwprintf(stderr, L"       %s input.pdf output.pdf --pwtest <password>\n", argv[0]);
		std::fwprintf(stderr, L"       %s input.pdf outbase --pagetest\n", argv[0]);
		return 1;
	}
	const wchar_t* input = argv[1];
	const wchar_t* output = argv[2];

	// --pagetest mode: exercises the merge/split/organize/resize/flatten/
	// compress/redact PdfDocument methods headlessly against `input`, using
	// `input` itself as both the primary document and (via openExternalFile)
	// the "other file" for merge/insert testing, so a single sample PDF is
	// enough. `output` is used as a filename prefix for the various outputs
	// this writes (e.g. "<output>_rebuilt.pdf").
	if (argc > 3 && wcscmp(argv[3], L"--pagetest") == 0) {
		auto openFresh = [&](PdfDocument& d) -> bool {
			std::string e; bool npw = false;
			if (!d.open(input, e, npw)) { std::printf("  open failed: %s\n", e.c_str()); return false; }
			return true;
		};
		auto outPath = [&](const wchar_t* suffix) { return std::wstring(output) + suffix; };
		int failures = 0;

		// Samples the rendered pixel at page-space point (pdfX, pdfY) on `page`
		// (scale 1.0, so device pixels == page points) -- used to check the
		// actual color of a baked redaction box rather than just that
		// rendering didn't crash. PageRectPt's y-axis runs top-down (same
		// direction as pageToView()'s in viewer_window.cpp, and as MuPDF's own
		// page-space convention -- it flips the raw bottom-up PDF space
		// internally), so this is a direct 1:1 mapping, no y-flip.
		auto samplePixel = [](PdfDocument& d, int page, float pdfX, float pdfY) -> COLORREF {
			PageBitmap bmp = d.renderPage(page, 1.0f);
			if (!bmp.hbmp) return CLR_INVALID;
			HDC hdc = CreateCompatibleDC(nullptr);
			HGDIOBJ old = SelectObject(hdc, bmp.hbmp);
			COLORREF c = GetPixel(hdc, static_cast<int>(pdfX), static_cast<int>(pdfY));
			SelectObject(hdc, old);
			DeleteDC(hdc);
			return c;
		};

		// --- rebuildFromPages (backs Organize's Done and Merge) -----------
		{
			std::printf("[rebuildFromPages]\n");
			PdfDocument doc;
			if (!openFresh(doc)) return 1;
			int origCount = doc.pageCount();
			std::string e;
			int ext = doc.openExternalFile(input, e);
			std::printf("  openExternalFile -> %d (err='%s')\n", ext, e.c_str());
			if (ext < 0) { std::printf("  FAIL: could not open external file\n"); ++failures; }
			else {
				std::printf("  externalPageCount=%d (expect %d)\n", doc.externalPageCount(ext), origCount);
				PageBitmap eb = doc.renderExternalPage(ext, 0, 1.0f);
				std::printf("  renderExternalPage(0) -> %dx%d\n", eb.width, eb.height);

				std::vector<PdfDocument::PagePlanEntry> plan;
				for (int p = origCount - 1; p >= 0; --p) plan.push_back({ -1, p, 0 }); // this doc, reversed
				for (int p = 0; p < doc.externalPageCount(ext); ++p) plan.push_back({ ext, p, 90 }); // + external, rotated

				if (!doc.rebuildFromPages(plan, e)) {
					std::printf("  FAIL: rebuildFromPages: %s\n", e.c_str());
					++failures;
				} else {
					std::printf("  rebuildFromPages OK: pageCount=%d (expect %d), dirty=%d\n",
						doc.pageCount(), origCount * 2, doc.dirty());
					if (doc.pageCount() != origCount * 2) ++failures;
					bool renderOk = true;
					for (int p = 0; p < doc.pageCount(); ++p) {
						PageBitmap b = doc.renderPage(p, 1.0f);
						if (!b.hbmp) { renderOk = false; std::printf("  RENDER FAILED on rebuilt page %d\n", p); }
					}
					std::printf("  all rebuilt pages rendered: %s\n", renderOk ? "yes" : "NO (bug!)");
					if (!renderOk) ++failures;

					std::wstring rebuiltPath = outPath(L"_rebuilt.pdf");
					if (!doc.save(rebuiltPath.c_str(), false, e)) {
						std::printf("  FAIL: save rebuilt: %s\n", e.c_str());
						++failures;
					} else {
						PdfDocument doc2;
						std::string e2; bool npw2 = false;
						if (!doc2.open(rebuiltPath.c_str(), e2, npw2)) {
							std::printf("  FAIL: reopen rebuilt: %s\n", e2.c_str());
							++failures;
						} else {
							std::printf("  reopened rebuilt OK: pageCount=%d\n", doc2.pageCount());
							for (int p = 0; p < doc2.pageCount(); ++p) {
								PageBitmap b = doc2.renderPage(p, 1.0f);
								if (!b.hbmp) { std::printf("  RENDER FAILED on reopened rebuilt page %d\n", p); ++failures; }
							}
						}
					}
				}
			}
		}

		// --- rebuildFromPages into a BLANK document (backs Merge into an
		// empty tab -- doc_ is null / never open()'d, all pages external) ----
		{
			std::printf("[rebuildFromPages(blank/merge)]\n");
			PdfDocument doc; // deliberately NOT opened -- mimics a fresh Merge tab
			std::string e;
			int ext = doc.openExternalFile(input, e);
			std::printf("  openExternalFile -> %d (err='%s'), isOpen(before)=%d\n", ext, e.c_str(), doc.isOpen());
			if (ext < 0) { std::printf("  FAIL: could not open external file\n"); ++failures; }
			else {
				int extCount = doc.externalPageCount(ext);
				std::vector<PdfDocument::PagePlanEntry> plan;
				for (int p = 0; p < extCount; ++p) plan.push_back({ ext, p, 0 });
				if (!doc.rebuildFromPages(plan, e)) {
					std::printf("  FAIL: rebuildFromPages(blank): %s\n", e.c_str());
					++failures;
				} else {
					std::printf("  rebuildFromPages(blank) OK: isOpen=%d pageCount=%d (expect %d)\n",
						doc.isOpen(), doc.pageCount(), extCount);
					if (!doc.isOpen()) { std::printf("  FAIL: isOpen() false after blank merge\n"); ++failures; }
					if (doc.pageCount() != extCount) ++failures;
					for (int p = 0; p < doc.pageCount(); ++p) {
						PageBitmap b = doc.renderPage(p, 1.0f);
						if (!b.hbmp) { std::printf("  RENDER FAILED on blank-merge page %d\n", p); ++failures; }
					}
					std::wstring mergedPath = outPath(L"_merged.pdf");
					if (!doc.save(mergedPath.c_str(), false, e)) {
						std::printf("  FAIL: save blank-merge: %s\n", e.c_str());
						++failures;
					} else {
						PdfDocument doc2; std::string e2; bool npw2 = false;
						if (!doc2.open(mergedPath.c_str(), e2, npw2))
							{ std::printf("  FAIL: reopen blank-merge: %s\n", e2.c_str()); ++failures; }
						else std::printf("  reopened blank-merge OK: pageCount=%d\n", doc2.pageCount());
					}
				}
			}
		}

		// --- exportPages (backs Split and the print panel's Save as PDF) ----
		{
			std::printf("[exportPages]\n");
			PdfDocument doc;
			if (!openFresh(doc)) return 1;
			// Export a MIDDLE page on its own where possible, not just the
			// first N: that's the "save this one page as its own PDF" case,
			// and it catches a grafting bug that copying from page 0 wouldn't.
			std::vector<int> pages;
			if (doc.pageCount() >= 2) pages.push_back(doc.pageCount() / 2);
			else pages.push_back(0);
			auto charsBefore = doc.pageChars(pages[0]);
			std::wstring splitPath = outPath(L"_split.pdf");
			std::string e;
			if (!doc.exportPages(pages, splitPath.c_str(), e)) {
				std::printf("  FAIL: exportPages: %s\n", e.c_str());
				++failures;
			} else {
				PdfDocument doc2;
				std::string e2; bool npw2 = false;
				if (!doc2.open(splitPath.c_str(), e2, npw2)) {
					std::printf("  FAIL: reopen split output: %s\n", e2.c_str());
					++failures;
				} else {
					std::printf("  exportPages OK: page %d -> pageCount=%d (expect %d)\n",
						pages[0], doc2.pageCount(), static_cast<int>(pages.size()));
					if (doc2.pageCount() != static_cast<int>(pages.size())) ++failures;
					for (int p = 0; p < doc2.pageCount(); ++p) {
						PageBitmap b = doc2.renderPage(p, 1.0f);
						if (!b.hbmp) { std::printf("  RENDER FAILED on split page %d\n", p); ++failures; }
					}
					// The point of exporting instead of printing to a PDF
					// driver: the page arrives as a page, with its text intact
					// rather than rasterized into an image.
					auto charsAfter = doc2.pageChars(0);
					std::printf("  text preserved: %d chars in, %d chars out (expect equal, non-zero)\n",
						static_cast<int>(charsBefore.size()), static_cast<int>(charsAfter.size()));
					if (charsAfter.size() != charsBefore.size() || charsAfter.empty()) ++failures;
				}
			}
		}

		// --- resizeToA4 -----------------------------------------------------
		{
			std::printf("[resizeToA4]\n");
			PdfDocument doc;
			if (!openFresh(doc)) return 1;
			std::string e;
			if (!doc.resizeToA4(e)) {
				std::printf("  FAIL: resizeToA4: %s\n", e.c_str());
				++failures;
			} else {
				PageSizePt sz = doc.pageSize(0);
				std::printf("  resizeToA4 OK: page0 size=%.1fx%.1f (expect ~595x842 or ~842x595)\n", sz.w, sz.h);
				std::wstring a4Path = outPath(L"_a4.pdf");
				if (!doc.save(a4Path.c_str(), false, e)) {
					std::printf("  FAIL: save a4: %s\n", e.c_str());
					++failures;
				} else {
					PdfDocument doc2;
					std::string e2; bool npw2 = false;
					if (!doc2.open(a4Path.c_str(), e2, npw2)) {
						std::printf("  FAIL: reopen a4: %s\n", e2.c_str());
						++failures;
					} else {
						for (int p = 0; p < doc2.pageCount(); ++p) {
							PageBitmap b = doc2.renderPage(p, 1.0f);
							if (!b.hbmp) { std::printf("  RENDER FAILED on a4 page %d\n", p); ++failures; }
						}
						std::printf("  reopened a4 OK: pageCount=%d, page0=%.1fx%.1f\n",
							doc2.pageCount(), doc2.pageSize(0).w, doc2.pageSize(0).h);
					}
				}
			}
		}

		// --- flattenToImages --------------------------------------------------
		{
			std::printf("[flattenToImages]\n");
			PdfDocument doc;
			if (!openFresh(doc)) return 1;
			auto charsBefore = doc.pageChars(0);
			std::string e;
			if (!doc.flattenToImages(e)) {
				std::printf("  FAIL: flattenToImages: %s\n", e.c_str());
				++failures;
			} else {
				auto charsAfter = doc.pageChars(0);
				std::printf("  flattenToImages OK: pageChars(0) %d -> %d (expect 0)\n",
					static_cast<int>(charsBefore.size()), static_cast<int>(charsAfter.size()));
				if (!charsAfter.empty()) ++failures;
				std::wstring flatPath = outPath(L"_flat.pdf");
				if (!doc.save(flatPath.c_str(), false, e)) {
					std::printf("  FAIL: save flat: %s\n", e.c_str());
					++failures;
				} else {
					PdfDocument doc2;
					std::string e2; bool npw2 = false;
					if (!doc2.open(flatPath.c_str(), e2, npw2)) {
						std::printf("  FAIL: reopen flat: %s\n", e2.c_str());
						++failures;
					} else {
						for (int p = 0; p < doc2.pageCount(); ++p) {
							PageBitmap b = doc2.renderPage(p, 1.0f);
							if (!b.hbmp) { std::printf("  RENDER FAILED on flat page %d\n", p); ++failures; }
						}
						std::printf("  reopened flat OK: pageCount=%d\n", doc2.pageCount());
					}
				}
			}
		}

		// --- flattenAnnotationsToContent ---------------------------------------
		{
			std::printf("[flattenAnnotationsToContent]\n");
			PdfDocument doc;
			if (!openFresh(doc)) return 1;
			auto charsBefore = doc.pageChars(0);
			auto annotsBefore = doc.pageAnnots(0);
			int widgetsBefore = 0;
			for (int p = 0; p < doc.pageCount(); ++p) widgetsBefore += static_cast<int>(doc.pageWidgets(p).size());
			std::string e;
			if (!doc.flattenAnnotationsToContent(e)) {
				std::printf("  FAIL: flattenAnnotationsToContent: %s\n", e.c_str());
				++failures;
			} else {
				auto charsAfter = doc.pageChars(0);
				auto annotsAfter = doc.pageAnnots(0);
				int widgetsAfter = 0;
				for (int p = 0; p < doc.pageCount(); ++p) widgetsAfter += static_cast<int>(doc.pageWidgets(p).size());
				// Every widget (form field) must be gone after flatten, even ones
				// with no visible appearance to bake -- e.g. an unchecked checkbox
				// whose "Off" state has no AP stream still must not survive as a
				// live, interactive field.
				std::printf("  widgets %d -> %d (expect 0)\n", widgetsBefore, widgetsAfter);
				if (widgetsAfter != 0) ++failures;
				// pageChars() extracts from the page's own content stream only
				// (fz_run_page_contents, not fz_run_page -- see its comment), so
				// it never included annotation text before flattening even
				// though the annotation was visibly rendered. Baking a FreeText
				// annotation's appearance into page content is expected to make
				// its text newly extractable, so the count can legitimately
				// grow; it must never shrink (that would mean original page
				// text got clobbered instead of appended-to).
				std::printf("  flattenAnnotationsToContent OK: pageChars(0) %d -> %d (expect >=), annots %d -> %d (expect 0)\n",
					static_cast<int>(charsBefore.size()), static_cast<int>(charsAfter.size()),
					static_cast<int>(annotsBefore.size()), static_cast<int>(annotsAfter.size()));
				if (charsAfter.size() < charsBefore.size()) ++failures;
				if (!annotsAfter.empty()) ++failures;
				std::wstring flatPath = outPath(L"_flatannot.pdf");
				if (!doc.save(flatPath.c_str(), false, e)) {
					std::printf("  FAIL: save flatannot: %s\n", e.c_str());
					++failures;
				} else {
					PdfDocument doc2;
					std::string e2; bool npw2 = false;
					if (!doc2.open(flatPath.c_str(), e2, npw2)) {
						std::printf("  FAIL: reopen flatannot: %s\n", e2.c_str());
						++failures;
					} else {
						for (int p = 0; p < doc2.pageCount(); ++p) {
							PageBitmap b = doc2.renderPage(p, 1.0f);
							if (!b.hbmp) { std::printf("  RENDER FAILED on flatannot page %d\n", p); ++failures; }
						}
						std::printf("  reopened flatannot OK: pageCount=%d, pageChars(0)=%d\n",
							doc2.pageCount(), static_cast<int>(doc2.pageChars(0).size()));
					}
				}
			}
		}

		// --- compress -----------------------------------------------------
		{
			std::printf("[compress]\n");
			PdfDocument doc;
			if (!openFresh(doc)) return 1;
			std::string e;
			if (!doc.compress(e)) {
				std::printf("  FAIL: compress: %s\n", e.c_str());
				++failures;
			} else {
				std::wstring cPath = outPath(L"_compressed.pdf");
				if (!doc.save(cPath.c_str(), false, e)) {
					std::printf("  FAIL: save compressed: %s\n", e.c_str());
					++failures;
				} else {
					PdfDocument doc2;
					std::string e2; bool npw2 = false;
					if (!doc2.open(cPath.c_str(), e2, npw2)) {
						std::printf("  FAIL: reopen compressed: %s\n", e2.c_str());
						++failures;
					} else {
						for (int p = 0; p < doc2.pageCount(); ++p) {
							PageBitmap b = doc2.renderPage(p, 1.0f);
							if (!b.hbmp) { std::printf("  RENDER FAILED on compressed page %d\n", p); ++failures; }
						}
						HANDLE h1 = CreateFileW(input, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
						HANDLE h2 = CreateFileW(cPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
						LARGE_INTEGER s1{}, s2{};
						if (h1 != INVALID_HANDLE_VALUE) { GetFileSizeEx(h1, &s1); CloseHandle(h1); }
						if (h2 != INVALID_HANDLE_VALUE) { GetFileSizeEx(h2, &s2); CloseHandle(h2); }
						std::printf("  reopened compressed OK: pageCount=%d, size %lld -> %lld bytes\n",
							doc2.pageCount(), static_cast<long long>(s1.QuadPart), static_cast<long long>(s2.QuadPart));
					}
				}
			}
		}

		// --- addRedaction / pendingRedactionCount / applyRedactions --------
		{
			std::printf("[redact]\n");
			PdfDocument doc;
			if (!openFresh(doc)) return 1;
			PageRectPt bound = doc.pageBound(0);
			PageRectPt mark{ bound.x0 + 10, bound.y0 + 10, bound.x0 + 200, bound.y0 + 60 };
			auto charsBefore = doc.pageChars(0);
			std::string e;
			if (!doc.addRedaction(0, mark, e)) {
				std::printf("  FAIL: addRedaction: %s\n", e.c_str());
				++failures;
			} else {
				int pending = doc.pendingRedactionCount();
				std::printf("  pendingRedactionCount=%d (expect 1)\n", pending);
				if (pending != 1) ++failures;
				if (!doc.applyRedactions(false, e)) {
					std::printf("  FAIL: applyRedactions: %s\n", e.c_str());
					++failures;
				} else {
					int pendingAfter = doc.pendingRedactionCount();
					auto charsAfter = doc.pageChars(0);
					std::printf("  applyRedactions OK: pendingAfter=%d (expect 0), pageChars(0) %d -> %d\n",
						pendingAfter, static_cast<int>(charsBefore.size()), static_cast<int>(charsAfter.size()));
					if (pendingAfter != 0) ++failures;
					std::wstring rPath = outPath(L"_redacted.pdf");
					if (!doc.save(rPath.c_str(), false, e)) {
						std::printf("  FAIL: save redacted: %s\n", e.c_str());
						++failures;
					} else {
						PdfDocument doc2;
						std::string e2; bool npw2 = false;
						if (!doc2.open(rPath.c_str(), e2, npw2)) {
							std::printf("  FAIL: reopen redacted: %s\n", e2.c_str());
							++failures;
						} else {
							for (int p = 0; p < doc2.pageCount(); ++p) {
								PageBitmap b = doc2.renderPage(p, 1.0f);
								if (!b.hbmp) { std::printf("  RENDER FAILED on redacted page %d\n", p); ++failures; }
							}
							std::printf("  reopened redacted OK: pageCount=%d\n", doc2.pageCount());
							COLORREF c = samplePixel(doc2, 0, (mark.x0 + mark.x1) / 2, (mark.y0 + mark.y1) / 2);
							std::printf("  box pixel = RGB(%d,%d,%d) (expect near-black)\n",
								GetRValue(c), GetGValue(c), GetBValue(c));
							if (GetRValue(c) > 20 || GetGValue(c) > 20 || GetBValue(c) > 20) ++failures;
						}
					}
				}
			}
		}

		// --- applyRedactions(whiteBox=true) --------------------------------
		{
			std::printf("[redact-white]\n");
			PdfDocument doc;
			if (!openFresh(doc)) return 1;
			PageRectPt bound = doc.pageBound(0);
			PageRectPt mark{ bound.x0 + 10, bound.y0 + 10, bound.x0 + 200, bound.y0 + 60 };
			// The same box mirrored top-to-bottom: where a white box lands if
			// its rect is read in the wrong (top-down vs PDF bottom-up) space.
			// On this form it covers the footer text, so any white paint there
			// shows up as lost dark pixels.
			PageRectPt mirror{ mark.x0, bound.y1 - mark.y1, mark.x1, bound.y1 - mark.y0 };
			auto countDark = [](PdfDocument& d, const PageRectPt& r) {
				PageBitmap bmp = d.renderPage(0, 1.0f);
				HDC hdc = CreateCompatibleDC(nullptr);
				HGDIOBJ old = SelectObject(hdc, bmp.hbmp);
				int n = 0;
				for (int y = static_cast<int>(r.y0); y < static_cast<int>(r.y1); ++y)
					for (int x = static_cast<int>(r.x0); x < static_cast<int>(r.x1); ++x) {
						COLORREF c = GetPixel(hdc, x, y);
						if (GetRValue(c) < 128 && GetGValue(c) < 128 && GetBValue(c) < 128) ++n;
					}
				SelectObject(hdc, old); DeleteDC(hdc);
				return n;
			};
			int mirrorDarkBefore = countDark(doc, mirror);
			std::string e;
			if (!doc.addRedaction(0, mark, e)) {
				std::printf("  FAIL: addRedaction: %s\n", e.c_str());
				++failures;
			} else if (!doc.applyRedactions(true, e)) {
				std::printf("  FAIL: applyRedactions(white): %s\n", e.c_str());
				++failures;
			} else {
				int pendingAfter = doc.pendingRedactionCount();
				std::printf("  applyRedactions(white) OK: pendingAfter=%d (expect 0)\n", pendingAfter);
				if (pendingAfter != 0) ++failures;
				std::wstring rPath = outPath(L"_redacted_white.pdf");
				if (!doc.save(rPath.c_str(), false, e)) {
					std::printf("  FAIL: save redacted-white: %s\n", e.c_str());
					++failures;
				} else {
					PdfDocument doc2;
					std::string e2; bool npw2 = false;
					if (!doc2.open(rPath.c_str(), e2, npw2)) {
						std::printf("  FAIL: reopen redacted-white: %s\n", e2.c_str());
						++failures;
					} else {
						for (int p = 0; p < doc2.pageCount(); ++p) {
							PageBitmap b = doc2.renderPage(p, 1.0f);
							if (!b.hbmp) { std::printf("  RENDER FAILED on redacted-white page %d\n", p); ++failures; }
						}
						std::printf("  reopened redacted-white OK: pageCount=%d\n", doc2.pageCount());
						COLORREF c = samplePixel(doc2, 0, (mark.x0 + mark.x1) / 2, (mark.y0 + mark.y1) / 2);
						std::printf("  box pixel = RGB(%d,%d,%d) (expect near-white)\n",
							GetRValue(c), GetGValue(c), GetBValue(c));
						if (GetRValue(c) < 235 || GetGValue(c) < 235 || GetBValue(c) < 235) ++failures;
						int markDark = countDark(doc2, mark);
						int mirrorDarkAfter = countDark(doc2, mirror);
						std::printf("  dark pixels inside the mark after: %d (expect 0)\n", markDark);
						std::printf("  dark pixels in the MIRRORED spot: %d -> %d (expect unchanged, and non-zero)\n",
							mirrorDarkBefore, mirrorDarkAfter);
						if (markDark != 0) ++failures;
						if (mirrorDarkBefore == 0 || mirrorDarkAfter != mirrorDarkBefore) ++failures;
					}
				}
			}
		}

		std::printf("=== %s ===\n", failures == 0 ? "ALL PAGETEST CHECKS PASSED" : "PAGETEST FAILURES PRESENT");
		return failures == 0 ? 0 : 1;
	}

	// --textfit mode: exercises the "Add text" auto-fit sizing. For each sample
	// string it sizes a box exactly the way CanvasView::autoFitTextRect does
	// (measureFreeText + slack), adds the free-text annotation, bakes it into
	// page content and reads the result back, so the lines MuPDF actually laid
	// out can be compared with the lines the box was sized for. A mismatch is
	// the "last word jumps to its own line" bug. `input` is ignored; `output`
	// is used as a filename prefix for the scratch files this needs (the text
	// is laid out on a blank page, so the only characters on it are the
	// annotation's own).
	if (argc > 3 && wcscmp(argv[3], L"--textfit") == 0) {
		std::wstring txtPath = std::wstring(output) + L"_blank.txt";
		std::wstring blankPath = std::wstring(output) + L"_blank.pdf";
		if (FILE* f = _wfopen(txtPath.c_str(), L"wb")) { std::fclose(f); } // empty -> blank page
		{
			std::string e;
			std::vector<std::wstring> src{ txtPath };
			if (!PdfDocument::ConvertFilesToPdf(src, blankPath.c_str(), e, nullptr)) {
				std::printf("could not make a blank page: %s\n", e.c_str());
				return 1;
			}
		}
		input = blankPath.c_str();

		struct Sample { const char* text; const char* what; };
		const Sample samples[] = {
			{ "asdf sadf 465798  321 654 654 9879879  asdfasdf asdf 321 654 987", "reported OK case" },
			{ "asdf sadf 465798  asdf asdf987 asdfasdf asdf 321 654 987", "reported wrapping case" },
			{ "David Mark Cornish of 15 TAUNTON Avenue ENFIELD SA 5085", "reported wrapping case 2" },
			{ "VIKTAR15 GROUP PTY. LTD. (ACN: 689 047 087 asdf mustnotinnewline)", "reported wrapping case 3" },
			{ "Line one\nLine two is quite a bit longer than the first\nThird", "explicit newlines" },
			{ "Line one\r\nLine two is quite a bit longer\r\nThird", "CRLF newlines (as an EDIT hands them over)" },
			{ "Line one\rLine two\rThird", "CR newlines" },
			{ "WWWWWWWWWW MMMMMMMMMM", "wide glyphs" },
			{ "iiiiiiiiii llllllllll", "narrow glyphs" },
			{ "Trailing spaces here   ", "trailing spaces" },
			{ "", "empty" },
		};
		const float sizes[] = { 9.0f, 12.0f, 18.0f, 28.0f };
		int failures = 0;
		for (float fontSize : sizes) {
			for (const auto& s : samples) {
				PdfDocument doc;
				std::string e; bool npw = false;
				if (!doc.open(input, e, npw)) { std::printf("open failed: %s\n", e.c_str()); return 1; }
				PageRectPt bound = doc.pageBound(0);

				// --- identical to CanvasView::autoFitTextRect ---
				float maxWPt = (bound.x1 - bound.x0) * 0.9f;
				PageSizePt sz = doc.measureFreeText(s.text, "Helv", fontSize, 0.0f);
				if (maxWPt > 0 && sz.w > maxWPt) sz = doc.measureFreeText(s.text, "Helv", fontSize, maxWPt);
				const float slack = 2.0f;
				float x0 = bound.x0 + 10, y0 = bound.y0 + 10;
				PageRectPt rect{ x0, y0, x0 + (sz.w > 20.0f ? sz.w : 20.0f) + slack,
					y0 + (sz.h > 14.0f ? sz.h : 14.0f) + slack };
				int wantLines = static_cast<int>(sz.h / (1.2f * fontSize) + 0.5f);

				if (!doc.addTextBox(0, rect, s.text, "Helv", fontSize, 0x000000, e)) {
					std::printf("  FAIL addTextBox (%s): %s\n", s.what, e.c_str());
					++failures;
					continue;
				}
				if (!doc.flattenAnnotationsToContent(e)) {
					std::printf("  FAIL flatten (%s): %s\n", s.what, e.c_str());
					++failures;
					continue;
				}
				// Count the laid-out lines, and how far down/right the glyphs
				// reached. A wrapped line ends on the space it broke at, so
				// lines have to be counted over spaces too -- but a trailing
				// space is allowed to sit outside the box, so only visible
				// glyphs count towards the extents.
				int gotLines = 0;
				float lowest = y0, widest = x0;
				bool sawChar = false;
				for (const auto& c : doc.pageChars(0)) {
					if (c.lineBreakAfter) ++gotLines;
					if (c.unicode == ' ') continue;
					sawChar = true;
					if (c.quad.y1 > lowest) lowest = c.quad.y1;
					if (c.quad.x1 > widest) widest = c.quad.x1;
				}

				bool textEmpty = s.text[0] == '\0';
				bool linesOk = textEmpty ? (!sawChar && gotLines == 0) : (gotLines == wantLines);
				bool fitsBox = !sawChar || (lowest <= rect.y1 + 0.5f && widest <= rect.x1 + 0.5f);
				std::printf("  [%s @%.0fpt] box=%.1fx%.1f lines want=%d got=%d bottom=%.1f/%.1f right=%.1f/%.1f %s\n",
					s.what, fontSize, rect.x1 - rect.x0, rect.y1 - rect.y0, wantLines, gotLines,
					lowest, rect.y1, widest, rect.x1,
					(linesOk && fitsBox) ? "OK" : "FAIL");
				if (!linesOk || !fitsBox) ++failures;
			}
		}
		std::printf("=== %s ===\n", failures == 0 ? "ALL TEXTFIT CHECKS PASSED" : "TEXTFIT FAILURES PRESENT");
		return failures == 0 ? 0 : 1;
	}

	// --rotatetest mode: verifies PdfDocument::renderPage()'s view rotation is
	// a real quarter turn CLOCKWISE, which is what CanvasView's coordinate
	// mapping (pageRectToView/viewToPage) assumes. Renders page 0 upright and
	// at each of 90/180/270, checks the pixel dimensions swap where they
	// should, and samples a grid of pixels through the same mapping the canvas
	// uses -- if the render turned the other way (or not at all), the sampled
	// colors won't line up.
	if (argc > 3 && wcscmp(argv[3], L"--rotatetest") == 0) {
		PdfDocument doc;
		std::string e; bool npw = false;
		if (!doc.open(input, e, npw)) { std::printf("open failed: %s\n", e.c_str()); return 1; }

		auto pixels = [](const PageBitmap& b, int x, int y, unsigned char* out) -> bool {
			DIBSECTION ds{};
			if (!GetObjectW(b.hbmp, sizeof(ds), &ds) || !ds.dsBm.bmBits) return false;
			if (x < 0 || y < 0 || x >= b.width || y >= b.height) return false;
			const auto* p = static_cast<const unsigned char*>(ds.dsBm.bmBits)
				+ static_cast<ptrdiff_t>(y) * b.width * 4 + static_cast<ptrdiff_t>(x) * 4;
			out[0] = p[0]; out[1] = p[1]; out[2] = p[2];
			return true;
		};

		const float scale = 2.0f; // above the 1.5 supersampling threshold; see renderPage
		PageBitmap up = doc.renderPage(0, scale, 0);
		if (!up.hbmp) { std::printf("FAIL: upright render failed\n"); return 1; }
		std::printf("upright: %dx%d\n", up.width, up.height);
		int failures = 0;
		for (int rot : { 90, 180, 270 }) {
			PageBitmap r = doc.renderPage(0, scale, rot);
			if (!r.hbmp) { std::printf("  [%d] FAIL: render failed\n", rot); ++failures; continue; }
			int wantW = (rot == 180) ? up.width : up.height;
			int wantH = (rot == 180) ? up.height : up.width;
			bool sizeOk = std::abs(r.width - wantW) <= 1 && std::abs(r.height - wantH) <= 1;

			// Same mapping as CanvasView::pageRectToView, in pixels:
			//   90:  (x,y) -> (H-1-y, x)      180: (x,y) -> (W-1-x, H-1-y)
			//   270: (x,y) -> (y, W-1-x)
			int sampled = 0, matched = 0;
			for (int y = 4; y < up.height - 4; y += std::max(1, up.height / 40)) {
				for (int x = 4; x < up.width - 4; x += std::max(1, up.width / 40)) {
					int rx, ry;
					if (rot == 90) { rx = up.height - 1 - y; ry = x; }
					else if (rot == 180) { rx = up.width - 1 - x; ry = up.height - 1 - y; }
					else { rx = y; ry = up.width - 1 - x; }
					unsigned char a[3], b[3];
					if (!pixels(up, x, y, a) || !pixels(r, rx, ry, b)) continue;
					++sampled;
					// Anti-aliasing is recomputed per orientation, so glyph
					// edges won't be bit-identical -- a loose tolerance still
					// separates "same page turned the right way" from "turned
					// the wrong way", which mismatches wildly.
					if (std::abs(a[0] - b[0]) <= 24 && std::abs(a[1] - b[1]) <= 24 && std::abs(a[2] - b[2]) <= 24)
						++matched;
				}
			}
			double pct = sampled ? (100.0 * matched / sampled) : 0.0;
			bool pixelsOk = sampled > 100 && pct >= 97.0;
			std::printf("  [%d] %dx%d (want %dx%d) pixels matched %.1f%% of %d %s\n",
				rot, r.width, r.height, wantW, wantH, pct, sampled,
				(sizeOk && pixelsOk) ? "OK" : "FAIL");
			if (!sizeOk || !pixelsOk) ++failures;
			if (r.hbmp) DeleteObject(r.hbmp);
		}
		if (up.hbmp) DeleteObject(up.hbmp);
		std::printf("=== %s ===\n", failures == 0 ? "ROTATION IS CLOCKWISE AS EXPECTED" : "ROTATETEST FAILURES PRESENT");
		return failures == 0 ? 0 : 1;
	}

	// --pwtest mode: exercises open(needsPassword)/authenticate()/isEncrypted()/
	// removeProtection() instead of the widget-editing flow below, which
	// assumes an unencrypted, form-bearing PDF.
	if (argc > 3 && wcscmp(argv[3], L"--pwtest") == 0) {
		const wchar_t* pw = argc > 4 ? argv[4] : L"";
		PdfDocument doc;
		std::string err;
		bool needsPw = false;
		bool ok = doc.open(input, err, needsPw);
		std::printf("open: ok=%d needsPw=%d err=%s\n", ok, needsPw, err.c_str());
		if (!ok && needsPw) {
			std::string upw = ToUtf8(pw);
			bool authed = doc.authenticate(upw.c_str());
			std::printf("authenticate(\"%s\"): %d\n", upw.c_str(), authed);
			if (!authed) return 1;
		} else if (!ok) {
			return 1;
		}
		std::printf("isOpen=%d pageCount=%d isEncrypted=%d neededPassword=%d\n",
			doc.isOpen(), doc.pageCount(), doc.isEncrypted(), doc.neededPassword());
		for (int p = 0; p < doc.pageCount(); ++p) {
			PageBitmap b = doc.renderPage(p, 1.0f);
			if (!b.hbmp) { std::printf("RENDER FAILED on page %d\n", p); return 2; }
		}
		std::printf("all pages rendered OK while still encrypted\n");

		if (!doc.removeProtection(output, err)) {
			std::printf("removeProtection FAILED: %s\n", err.c_str());
			return 3;
		}
		std::printf("removeProtection OK -- isOpen=%d isEncrypted=%d neededPassword=%d pageCount=%d\n",
			doc.isOpen(), doc.isEncrypted(), doc.neededPassword(), doc.pageCount());

		// Reopen the written file in a fresh context to confirm it's really
		// unprotected now and needs no password/authenticate() call at all.
		PdfDocument doc2;
		std::string err2; bool needsPw2 = false;
		bool ok2 = doc2.open(output, err2, needsPw2);
		std::printf("reopen output: ok=%d needsPw=%d isEncrypted=%d pageCount=%d\n",
			ok2, needsPw2, doc2.isEncrypted(), doc2.pageCount());
		for (int p = 0; p < doc2.pageCount(); ++p) {
			PageBitmap b = doc2.renderPage(p, 1.0f);
			if (!b.hbmp) { std::printf("RENDER FAILED on reopened page %d\n", p); return 4; }
		}
		std::printf("all pages re-rendered OK from unprotected output\n");
		return (ok2 && !needsPw2 && !doc2.isEncrypted()) ? 0 : 5;
	}

	// --setpwtest mode: exercises setPassword() on an unencrypted input --
	// confirms the output requires the given password to reopen, rejects a
	// wrong password, and accepts the right one.
	if (argc > 3 && wcscmp(argv[3], L"--setpwtest") == 0) {
		const wchar_t* pw = argc > 4 ? argv[4] : L"secret";
		std::string upw = ToUtf8(pw);
		PdfDocument doc;
		std::string err; bool needsPw = false;
		if (!doc.open(input, err, needsPw)) {
			std::printf("open FAILED: %s\n", err.c_str());
			return 1;
		}
		if (!doc.setPassword(output, upw.c_str(), err)) {
			std::printf("setPassword FAILED: %s\n", err.c_str());
			return 2;
		}
		std::printf("setPassword OK -- isEncrypted=%d neededPassword=%d pageCount=%d isOpen=%d\n",
			doc.isEncrypted(), doc.neededPassword(), doc.pageCount(), doc.isOpen());
		if (doc.pageCount() == 0 || !doc.isOpen()) {
			std::printf("LIVE DOCUMENT STATE BROKEN after setPassword (pageCount=0/not open)\n");
			return 7;
		}
		// The live in-memory doc should still render right after setPassword,
		// without needing to close/reopen the tab.
		for (int p = 0; p < doc.pageCount(); ++p) {
			PageBitmap b = doc.renderPage(p, 1.0f);
			if (!b.hbmp) { std::printf("LIVE RENDER FAILED on page %d right after setPassword\n", p); return 8; }
		}
		std::printf("live document still renders OK right after setPassword\n");

		PdfDocument doc2;
		std::string err2; bool needsPw2 = false;
		bool ok2 = doc2.open(output, err2, needsPw2);
		std::printf("reopen output: ok=%d needsPw=%d\n", ok2, needsPw2);
		if (ok2 || !needsPw2) { std::printf("EXPECTED the output to require a password\n"); return 3; }
		if (doc2.authenticate("definitely-wrong-password")) {
			std::printf("WRONG PASSWORD WAS ACCEPTED\n"); return 4;
		}
		if (!doc2.authenticate(upw.c_str())) {
			std::printf("CORRECT PASSWORD WAS REJECTED\n"); return 5;
		}
		std::printf("authenticated OK -- pageCount=%d\n", doc2.pageCount());
		for (int p = 0; p < doc2.pageCount(); ++p) {
			PageBitmap b = doc2.renderPage(p, 1.0f);
			if (!b.hbmp) { std::printf("RENDER FAILED on page %d\n", p); return 6; }
		}
		std::printf("all pages rendered OK after authenticating with the new password\n");
		return 0;
	}

	// --converttest mode: exercises PdfDocument::ConvertFilesToPdf() headlessly.
	// `input` is unused (ConvertFilesToPdf is static -- no PdfDocument needed);
	// `output` is the PDF to build; argv[5..] are the source files to convert
	// (images/.txt/.md). Reopens+renders the result to confirm validity.
	if (argc > 4 && wcscmp(argv[3], L"--converttest") == 0) {
		std::vector<std::wstring> sources;
		for (int i = 4; i < argc; ++i) sources.push_back(argv[i]);
		std::string err;
		std::vector<std::wstring> skipped;
		bool ok = PdfDocument::ConvertFilesToPdf(sources, output, err, &skipped);
		std::printf("ConvertFilesToPdf: ok=%d err=%s skipped=%zu\n", ok, err.c_str(), skipped.size());
		for (auto& s : skipped) std::wprintf(L"  skipped: %s\n", s.c_str());
		if (!ok) return 1;

		PdfDocument doc;
		std::string e2; bool npw = false;
		if (!doc.open(output, e2, npw)) { std::printf("REOPEN FAILED: %s\n", e2.c_str()); return 2; }
		std::printf("reopened: %d pages\n", doc.pageCount());
		for (int p = 0; p < doc.pageCount(); ++p) {
			PageBitmap b = doc.renderPage(p, 1.0f);
			if (!b.hbmp) { std::printf("RENDER FAILED on page %d\n", p); return 3; }
		}
		std::printf("all pages rendered OK\n");
		return 0;
	}

	// --webtest mode: exercises ConvertWebPageToPdf() headlessly. `input` is
	// the URL to convert (unused otherwise); `output` is the PDF to write.
	if (argc > 3 && wcscmp(argv[3], L"--webtest") == 0) {
		std::string err;
		bool ok = ConvertWebPageToPdf(input, output, err);
		std::printf("ConvertWebPageToPdf: ok=%d err=%s\n", ok, err.c_str());
		if (!ok) return 1;

		PdfDocument doc;
		std::string e2; bool npw = false;
		if (!doc.open(output, e2, npw)) { std::printf("REOPEN FAILED: %s\n", e2.c_str()); return 2; }
		std::printf("reopened: %d pages\n", doc.pageCount());
		for (int p = 0; p < doc.pageCount(); ++p) {
			PageBitmap b = doc.renderPage(p, 1.0f);
			if (!b.hbmp) { std::printf("RENDER FAILED on page %d\n", p); return 3; }
		}
		std::printf("all pages rendered OK\n");
		return 0;
	}

	// --compresstest mode: opens `input`, runs compress(), saves to `output`,
	// and prints the before/after byte sizes + ratio. Point it at a real
	// scanned PDF to measure the image-rewriter compression.
	if (argc > 3 && wcscmp(argv[3], L"--compresstest") == 0) {
		PdfDocument doc;
		std::string e; bool npw = false;
		if (!doc.open(input, e, npw)) { std::printf("open failed: %s\n", e.c_str()); return 1; }
		std::printf("opened: %d pages\n", doc.pageCount());
		if (!doc.compress(e)) { std::printf("compress FAILED: %s\n", e.c_str()); return 1; }
		if (!doc.save(output, false, e)) { std::printf("save FAILED: %s\n", e.c_str()); return 1; }
		auto fileSize = [](const wchar_t* p) -> long long {
			HANDLE h = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
			LARGE_INTEGER s{}; if (h != INVALID_HANDLE_VALUE) { GetFileSizeEx(h, &s); CloseHandle(h); }
			return s.QuadPart;
		};
		long long before = fileSize(input), after = fileSize(output);
		std::printf("size: %lld -> %lld bytes (%.1f%% of original)\n",
			before, after, before ? (100.0 * after / before) : 0.0);
		// Confirm the compressed file still opens and every page renders.
		PdfDocument doc2; std::string e2; bool npw2 = false;
		if (!doc2.open(output, e2, npw2)) { std::printf("REOPEN FAILED: %s\n", e2.c_str()); return 2; }
		for (int p = 0; p < doc2.pageCount(); ++p) {
			PageBitmap b = doc2.renderPage(p, 1.0f);
			if (!b.hbmp) { std::printf("RENDER FAILED on page %d\n", p); return 3; }
		}
		std::printf("compressed file reopened + all pages rendered OK\n");
		return 0;
	}

	// --flattentest mode: reproduces the real "add text -> Flatten Edits Only
	// -> save -> reopen -> add MORE text -> flatten -> save" workflow, which
	// is where reported breakage lives. Checks after each round that (a) every
	// piece of text added so far is still extractable, and (b) the earlier
	// text has not MOVED or FLIPPED -- a flattened run that inherits a bad
	// graphics state lands somewhere else, or upside down, while still being
	// present, so presence alone is not enough.
	if (argc > 3 && wcscmp(argv[3], L"--flattentest") == 0) {
		auto pageText = [](PdfDocument& d, int page) {
			std::string s;
			for (const auto& c : d.pageChars(page))
				if (c.unicode > 0 && c.unicode < 128) s += static_cast<char>(c.unicode);
			return s;
		};
		// Bounding box of `needle`'s characters on `page`, so a later round can
		// prove the text stayed where it was put.
		auto findBox = [](PdfDocument& d, int page, const std::string& needle, PageRectPt& box) {
			auto chars = d.pageChars(page);
			std::string all;
			std::vector<size_t> idx;
			for (size_t i = 0; i < chars.size(); ++i) {
				if (chars[i].unicode > 0 && chars[i].unicode < 128) {
					all += static_cast<char>(chars[i].unicode);
					idx.push_back(i);
				}
			}
			size_t at = all.find(needle);
			if (at == std::string::npos) return false;
			box = chars[idx[at]].quad;
			for (size_t k = at; k < at + needle.size() && k < idx.size(); ++k) {
				const PageRectPt& q = chars[idx[k]].quad;
				box.x0 = std::min(box.x0, q.x0); box.y0 = std::min(box.y0, q.y0);
				box.x1 = std::max(box.x1, q.x1); box.y1 = std::max(box.y1, q.y1);
			}
			return true;
		};
		auto dumpPng = [](PdfDocument& d, const std::wstring& path) {
			PageBitmap pb = d.renderPage(0, 1.5f);
			if (!pb.hbmp) return;
			Gdiplus::Bitmap bmp(pb.hbmp, nullptr);
			CLSID png = { 0x557cf406, 0x1a04, 0x11d3,
				{ 0x9a, 0x73, 0x00, 0x00, 0xf8, 0x1e, 0xf3, 0x2e } };
			bmp.Save(path.c_str(), &png, nullptr);
		};
		Gdiplus::GdiplusStartupInput gi; ULONG_PTR gt = 0;
		Gdiplus::GdiplusStartup(&gt, &gi, nullptr);

		const char* kOne = "ROUNDONE";
		const char* kTwo = "ROUNDTWO";
		const char* kP2  = "PAGETWOTEXT";
		std::wstring out1 = std::wstring(output) + L".r1.pdf";
		std::wstring out2 = std::wstring(output) + L".r2.pdf";
		std::string e;
		int failures = 0;
		PageRectPt boxOneAfterR1{}, boxP2AfterR1{};

		// ---- Round 1: add text on page 0 (and page 1 if present), flatten, save.
		{
			PdfDocument d; bool npw = false;
			if (!d.open(input, e, npw)) { std::printf("open failed: %s\n", e.c_str()); return 1; }
			std::string before = pageText(d, 0);
			if (!d.addTextBox(0, { 70.0f, 120.0f, 260.0f, 150.0f }, kOne, "Helv", 14.0f, 0xFF0000, e))
				{ std::printf("addTextBox r1 FAILED: %s\n", e.c_str()); return 2; }
			if (d.pageCount() > 1 &&
				!d.addTextBox(1, { 70.0f, 120.0f, 280.0f, 150.0f }, kP2, "Helv", 14.0f, 0xFF0000, e))
				{ std::printf("addTextBox p2 FAILED: %s\n", e.c_str()); return 2; }
			if (!d.flattenAnnotationsToContent(e)) { std::printf("flatten r1 FAILED: %s\n", e.c_str()); return 3; }
			if (!d.save(out1.c_str(), false, e)) { std::printf("save r1 FAILED: %s\n", e.c_str()); return 4; }
			std::printf("[round 1] page0 text %zu -> %zu chars\n", before.size(), pageText(d, 0).size());
		}
		{
			PdfDocument d; bool npw = false;
			if (!d.open(out1.c_str(), e, npw)) { std::printf("reopen r1 FAILED: %s\n", e.c_str()); return 5; }
			dumpPng(d, std::wstring(output) + L".r1.png");
			bool has = pageText(d, 0).find(kOne) != std::string::npos;
			std::printf("[round 1] \"%s\" present on page 0: %s\n", kOne, has ? "yes" : "NO");
			if (!has) { std::printf("FAIL: round-1 text missing after flatten+save\n"); ++failures; }
			else findBox(d, 0, kOne, boxOneAfterR1);
			if (d.pageCount() > 1) {
				bool h2 = pageText(d, 1).find(kP2) != std::string::npos;
				std::printf("[round 1] \"%s\" present on page 1: %s\n", kP2, h2 ? "yes" : "NO");
				if (!h2) ++failures; else findBox(d, 1, kP2, boxP2AfterR1);
			}
			std::printf("[round 1] \"%s\" box = (%.1f,%.1f)-(%.1f,%.1f)\n", kOne,
				boxOneAfterR1.x0, boxOneAfterR1.y0, boxOneAfterR1.x1, boxOneAfterR1.y1);
		}

		// ---- Round 2: reopen THAT file, add more text, flatten again, save.
		{
			PdfDocument d; bool npw = false;
			if (!d.open(out1.c_str(), e, npw)) { std::printf("open r1 FAILED: %s\n", e.c_str()); return 6; }
			if (!d.addTextBox(0, { 70.0f, 200.0f, 260.0f, 230.0f }, kTwo, "Helv", 14.0f, 0x0000FF, e))
				{ std::printf("addTextBox r2 FAILED: %s\n", e.c_str()); return 7; }
			if (!d.flattenAnnotationsToContent(e)) { std::printf("flatten r2 FAILED: %s\n", e.c_str()); return 8; }
			if (!d.save(out2.c_str(), false, e)) { std::printf("save r2 FAILED: %s\n", e.c_str()); return 9; }
		}
		{
			PdfDocument d; bool npw = false;
			if (!d.open(out2.c_str(), e, npw)) { std::printf("reopen r2 FAILED: %s\n", e.c_str()); return 10; }
			dumpPng(d, std::wstring(output) + L".r2.png");
			std::string t0 = pageText(d, 0);
			bool hasOne = t0.find(kOne) != std::string::npos;
			bool hasTwo = t0.find(kTwo) != std::string::npos;
			std::printf("[round 2] \"%s\" (from round 1) still present: %s\n", kOne, hasOne ? "yes" : "NO  <-- BUG");
			std::printf("[round 2] \"%s\" (new) present            : %s\n", kTwo, hasTwo ? "yes" : "NO  <-- BUG");
			if (!hasOne) ++failures;
			if (!hasTwo) ++failures;
			if (d.pageCount() > 1) {
				bool h2 = pageText(d, 1).find(kP2) != std::string::npos;
				std::printf("[round 2] \"%s\" (page 1, untouched) present: %s\n", kP2, h2 ? "yes" : "NO  <-- BUG");
				if (!h2) ++failures;
			}
			if (hasOne) {
				PageRectPt now{};
				findBox(d, 0, kOne, now);
				std::printf("[round 2] \"%s\" box = (%.1f,%.1f)-(%.1f,%.1f)\n", kOne,
					now.x0, now.y0, now.x1, now.y1);
				float dx = std::fabs(now.x0 - boxOneAfterR1.x0);
				float dy = std::fabs(now.y0 - boxOneAfterR1.y0);
				if (dx > 2.0f || dy > 2.0f) {
					std::printf("FAIL: round-1 text MOVED by (%.1f, %.1f) pts  <-- BUG\n", dx, dy);
					++failures;
				}
				bool flipped = (now.y1 - now.y0) < 0 || (now.x1 - now.x0) < 0;
				if (flipped) { std::printf("FAIL: round-1 text box is INVERTED  <-- BUG\n"); ++failures; }
			}
		}
		Gdiplus::GdiplusShutdown(gt);
		std::printf("\n--flattentest failures: %d\n", failures);
		return failures == 0 ? 0 : 1;
	}

	// --dumpcontent mode: prints page 0's decoded content stream(s) to stdout
	// (argv[4] = "tail:N" prints only the last N bytes).
	if (argc > 3 && wcscmp(argv[3], L"--dumpcontent") == 0) {
		fz_context* ctx = fz_new_context(nullptr, nullptr, FZ_STORE_DEFAULT);
		fz_register_document_handlers(ctx);
		std::string up = ToUtf8(input);
		fz_try(ctx) {
			pdf_document* pdf = pdf_open_document(ctx, up.c_str());
			int pageNo = (argc > 5) ? _wtoi(argv[5]) : 0;
			pdf_obj* page = pdf_lookup_page_obj(ctx, pdf, pageNo);
			pdf_obj* c = pdf_dict_get(ctx, page, PDF_NAME(Contents));
			int n = pdf_is_array(ctx, c) ? pdf_array_len(ctx, c) : 1;
			size_t tail = (argc > 4 && wcsncmp(argv[4], L"tail:", 5) == 0) ? static_cast<size_t>(_wtoi(argv[4] + 5)) : 0;
			for (int i = 0; i < n; ++i) {
				pdf_obj* s = pdf_is_array(ctx, c) ? pdf_array_get(ctx, c, i) : c;
				fz_buffer* b = pdf_load_stream(ctx, s);
				unsigned char* d = nullptr;
				size_t len = fz_buffer_storage(ctx, b, &d);
				std::printf("%%%% stream %d of %d (obj %d), %zu bytes\n", i + 1, n, pdf_to_num(ctx, s), len);
				size_t from = (tail && len > tail) ? len - tail : 0;
				std::fwrite(d + from, 1, len - from, stdout);
				std::printf("\n");
				fz_drop_buffer(ctx, b);
			}
			pdf_drop_document(ctx, pdf);
		}
		fz_catch(ctx) { std::printf("FAILED: %s\n", fz_caught_message(ctx)); }
		fz_drop_context(ctx);
		return 0;
	}

	// --striketest mode: strike-out lines (top, diagonal, bottom) as a movable,
	// resizable stamp: drawn, hit-tested on the lines only, resized with the
	// line width preserved, and surviving save + reopen.
	if (argc > 3 && wcscmp(argv[3], L"--striketest") == 0) {
		PdfDocument doc; std::string e; bool npw = false;
		if (!doc.open(input, e, npw)) { std::printf("open FAILED: %s\n", e.c_str()); return 2; }
		int failures = 0;
		auto check = [&](bool ok, const char* what) { std::printf("  [%s] %s\n", ok ? "ok" : "FAIL", what); if (!ok) ++failures; };
		// Darkness of the 2x render at a page point (3x3 average, 0 = white).
		auto dark = [](PdfDocument& d, float px, float py) {
			PageBitmap pb = d.renderPage(0, 2.0f);
			HDC hdc = CreateCompatibleDC(nullptr);
			HGDIOBJ old = SelectObject(hdc, pb.hbmp);
			int s = 0;
			for (int dy = -1; dy <= 1; ++dy) for (int dx = -1; dx <= 1; ++dx) {
				COLORREF c = GetPixel(hdc, static_cast<int>(px * 2) + dx, static_cast<int>(py * 2) + dy);
				s += 255 - (GetRValue(c) + GetGValue(c) + GetBValue(c)) / 3;
			}
			SelectObject(hdc, old); DeleteDC(hdc);
			return s / 9;
		};
		// Total ink inside a page rect, to compare line weight before/after.
		auto inkIn = [](PdfDocument& d, PageRectPt r) {
			PageBitmap pb = d.renderPage(0, 2.0f);
			HDC hdc = CreateCompatibleDC(nullptr);
			HGDIOBJ old = SelectObject(hdc, pb.hbmp);
			long long s = 0;
			for (int y = static_cast<int>(r.y0 * 2); y < static_cast<int>(r.y1 * 2); ++y)
				for (int x = static_cast<int>(r.x0 * 2); x < static_cast<int>(r.x1 * 2); ++x) {
					COLORREF c = GetPixel(hdc, x, y);
					s += 255 - (GetRValue(c) + GetGValue(c) + GetBValue(c)) / 3;
				}
			SelectObject(hdc, old); DeleteDC(hdc);
			return s;
		};
		const PageRectPt box{ 100, 300, 400, 500 }; // y-down page space
		// A point on empty paper (no text/lines) inside the box, off the lines.
		const float offX = 130, offY = 470;
		long long inkBefore = inkIn(doc, { 90, 290, 410, 510 });
		check(doc.addStrikeLines(0, box, RGB(255, 0, 0), 3.0f, kStrikeInvertedZ, e), "addStrikeLines");
		check(dark(doc, 250, 400) > 40, "diagonal passes through the middle of the box");
		check(dark(doc, 250, 300) > 40 && dark(doc, 250, 500) > 40, "top and bottom lines are drawn");
		check(inkIn(doc, { 90, 290, 410, 510 }) > inkBefore + 2000, "more ink on the page after adding");

		AnnotInfo onLine = doc.annotAt(0, { 250, 400 });
		check(onLine.kind == AnnotKind::Stamp && onLine.strike && std::fabs(onLine.strikeWidth - 3.0f) < 0.01f, "hit on a line selects the strike (width kept)");
		AnnotInfo offLine = doc.annotAt(0, { offX, offY });
		check(!offLine.strike, "a point inside the box but off the lines is NOT the strike (text underneath stays clickable)");

		// Resize to a wide, short box: the line must keep its 3pt thickness.
		const PageRectPt shortBox{ 100, 300, 400, 330 };
		check(doc.setAnnotRect(0, onLine.index, shortBox, e), "setAnnotRect (resize to a short box)");
		AnnotInfo re = doc.annotAt(0, { 250, 315 });
		check(re.strike && std::fabs(re.rect.y1 - re.rect.y0 - 30.0f) < 0.5f, "strike has the new size");
		// Vertical ink across the top line (x=300): 3pt at 2x = 6px thick, stretched would be ~1px or 40px.
		{
			PageBitmap pb = doc.renderPage(0, 2.0f);
			HDC hdc = CreateCompatibleDC(nullptr);
			HGDIOBJ old = SelectObject(hdc, pb.hbmp);
			int thick = 0;
			for (int y = 590; y < 640; ++y) { // around page y=300..320 at 2x, top line at y=300
				COLORREF c = GetPixel(hdc, 200 * 2 + 300, y); // x = 500 (page 250) is off the diagonal near the top
				if (GetRValue(c) > 150 && GetGValue(c) < 100) ++thick;
			}
			SelectObject(hdc, old); DeleteDC(hdc);
			std::printf("  top line is %d px thick at 2x (3pt = 6px expected)\n", thick);
			check(thick >= 5 && thick <= 8, "line width preserved after resize (not stretched)");
		}
		AnnotInfo oldSpot = doc.annotAt(0, { 250, 480 });
		check(!oldSpot.strike, "nothing left at the old location");

		// Save, reopen, and check it all persisted.
		if (!doc.save(output, false, e)) { std::printf("save FAILED: %s\n", e.c_str()); return 4; }
		PdfDocument doc2;
		if (!doc2.open(output, e, npw)) { std::printf("reopen FAILED: %s\n", e.c_str()); return 5; }
		AnnotInfo again = doc2.annotAt(0, { 250, 315 });
		check(again.strike && std::fabs(again.strikeWidth - 3.0f) < 0.01f, "strike survives save + reopen");
		check(dark(doc2, 250, 300) > 40, "still drawn after reopen");
		// Resizing a reopened one still redraws (key + colour persisted).
		check(doc2.setAnnotRect(0, again.index, { 100, 300, 300, 420 }, e), "resize after reopen");
		check(dark(doc2, 200, 360) > 40, "diagonal redrawn through the new middle");
		// A copy stays a strike.
		check(doc2.duplicateAnnot(0, again.index, 0, { 100, 600, 300, 720 }, e), "duplicate");
		AnnotInfo cp = doc2.annotAt(0, { 200, 660 });
		check(cp.strike, "the copy is still a strike-out");
		// ---- Designs: segment generator, per-shape hit-testing, in-place restyle ----
		check(StrikeSegments(kStrikeInvertedZ, 300, 120, 2).size() == 3 && StrikeSegments(kStrikeZ, 300, 120, 2).size() == 3, "Z / inverted Z are three lines");
		check(StrikeSegments(kStrikeStraight, 300, 120, 2).size() == 1 && StrikeSegments(kStrikeLine, 300, 120, 2).size() == 1 &&
			StrikeSegments(kStrikeLineUp, 300, 120, 2).size() == 1, "single line designs are one line");
		check(StrikeSegments(kStrikeHorizontal, 300, 120, 2).size() == 9, "horizontal rows follow the box height (9 in 120pt)");
		check(StrikeSegments(kStrikeHorizontal, 300, 6, 2).size() == 1, "a thin box gets one horizontal line");
		check(StrikeSegments(kStrikeVertical, 300, 120, 2).size() == 22 && StrikeSegments(kStrikeVertical, 150, 120, 2).size() == 12,
			"vertical columns follow the box width");
		{
			const PageRectPt b2{ 100, 100, 400, 220 };
			check(doc2.addStrikeLines(0, b2, RGB(0, 0, 0), 2.0f, kStrikeZ, e), "add Z");
			AnnotInfo z = doc2.annotAt(0, { 325, 130 });
			check(z.strike && z.strikeShape == kStrikeZ, "Z: diagonal runs top-right to bottom-left");
			check(!doc2.annotAt(0, { 175, 130 }).strike, "Z: nothing where the inverted diagonal would be");
			check(doc2.restyleStrike(0, z.index, kStrikeInvertedZ, kStrikeKeepColor, 0.0f, e), "restyle Z -> inverted Z");
			check(doc2.annotAt(0, { 175, 130 }).strike && !doc2.annotAt(0, { 325, 130 }).strike, "inverted Z after restyle");
			check(doc2.restyleStrike(0, z.index, kStrikeHorizontal, kStrikeKeepColor, 0.0f, e), "restyle -> horizontal lines");
			check(doc2.annotAt(0, { 250, 160 }).strike && !doc2.annotAt(0, { 250, 167 }).strike, "horizontal rows are on lines, not between them");
			check(doc2.restyleStrike(0, z.index, kStrikeVertical, kStrikeKeepColor, 0.0f, e), "restyle -> vertical lines");
			check(doc2.annotAt(0, { 101, 150 }).strike && !doc2.annotAt(0, { 108, 150 }).strike, "vertical columns are on lines, not between them");
			check(doc2.restyleStrike(0, z.index, -1, RGB(0, 0, 255), 6.0f, e), "restyle width + colour");
			AnnotInfo w6 = doc2.annotAt(0, { 101, 150 });
			check(w6.strike && std::fabs(w6.strikeWidth - 6.0f) < 0.01f && w6.strikeShape == kStrikeVertical, "width changed, design kept");
			check(doc2.restyleStrike(0, z.index, kStrikeStraight, kStrikeKeepColor, 0.0f, e), "restyle -> single straight line");
			check(doc2.annotAt(0, { 250, 160 }).strike && !doc2.annotAt(0, { 250, 130 }).strike, "straight line runs through the middle only");
			// Resize a horizontal set: row count follows, width stays.
			check(doc2.restyleStrike(0, z.index, kStrikeHorizontal, kStrikeKeepColor, 0.0f, e), "back to horizontal");
			check(doc2.setAnnotRect(0, z.index, { 100, 100, 400, 340 }, e), "resize horizontal set taller");
			check(doc2.annotAt(0, { 250, 100 + 1 + 3 + 0.0f }).strike || doc2.annotAt(0, { 250, 101 }).strike, "top row still on the top edge");
			check(StrikeSegments(kStrikeHorizontal, 300, 240, 6).size() > 9, "more rows in a taller box");
			// The design survives save + reopen and a duplicate.
			check(doc2.duplicateAnnot(0, z.index, 0, { 100, 400, 400, 640 }, e), "duplicate the horizontal set");
			check(doc2.annotAt(0, { 250, 407 }).strike || doc2.annotAt(0, { 250, 401 }).strike, "the copy keeps its horizontal design");
		}
		std::printf("\n--striketest failures: %d\n", failures);
		return failures == 0 ? 0 : 1;
	}

	// --graytest mode: Convert to Black & White turns colour content, images and
	// annotation appearances grey while text stays text.
	if (argc > 3 && wcscmp(argv[3], L"--graytest") == 0) {
		PdfDocument doc; std::string e; bool npw = false;
		if (!doc.open(input, e, npw)) { std::printf("open FAILED: %s\n", e.c_str()); return 2; }
		int failures = 0;
		auto check = [&](bool ok, const char* what) { std::printf("  [%s] %s\n", ok ? "ok" : "FAIL", what); if (!ok) ++failures; };
		auto colourful = [](PdfDocument& d, int page) {
			PageBitmap pb = d.renderPage(page, 1.0f);
			HDC hdc = CreateCompatibleDC(nullptr);
			HGDIOBJ old = SelectObject(hdc, pb.hbmp);
			long n = 0;
			for (int y = 0; y < pb.height; ++y)
				for (int x = 0; x < pb.width; ++x) {
					COLORREF c = GetPixel(hdc, x, y);
					int mx = std::max({ (int)GetRValue(c), (int)GetGValue(c), (int)GetBValue(c) });
					int mn = std::min({ (int)GetRValue(c), (int)GetGValue(c), (int)GetBValue(c) });
					if (mx - mn > 12) ++n;
				}
			SelectObject(hdc, old); DeleteDC(hdc);
			return n;
		};
		check(doc.addStrikeLines(0, { 100, 300, 400, 500 }, RGB(255, 0, 0), 3.0f, kStrikeInvertedZ, e), "add red strike-out (annotation appearance)");
		long before = colourful(doc, 0);
		size_t runsBefore = doc.textRuns(0).size();
		std::printf("  coloured pixels before: %ld, text runs: %zu\n", before, runsBefore);
		check(before > 200, "page has colour to remove");
		check(doc.convertToGrayscale(e), "convertToGrayscale");
		long after = colourful(doc, 0);
		std::printf("  coloured pixels after: %ld\n", after);
		check(after == 0, "no coloured pixels left");
		check(doc.textRuns(0).size() == runsBefore && runsBefore > 0, "text is still text (same runs)");
		check(doc.save(output, false, e), "save");
		PdfDocument d2;
		check(d2.open(output, e, npw), "reopen");
		check(colourful(d2, 0) == 0, "still grey after save + reopen");
		std::printf("\n--graytest failures: %d\n", failures);
		return failures == 0 ? 0 : 1;
	}

	// --a4rotatetest mode: Resize to A4 on pages turned with /Rotate must keep
	// the shape they are DISPLAYED in, and annotations must stay on their text.
	if (argc > 3 && wcscmp(argv[3], L"--a4rotatetest") == 0) {
		int failures = 0;
		auto check = [&](bool ok, const char* what) { std::printf("  [%s] %s\n", ok ? "ok" : "FAIL", what); if (!ok) ++failures; };
		for (int rot : { 0, 90, 180, 270 }) {
			std::printf("rotation %d\n", rot);
			PdfDocument doc; std::string e; bool npw = false;
			if (!doc.open(input, e, npw)) { std::printf("open FAILED: %s\n", e.c_str()); return 2; }
			const int pg = 0;
			// A highlight over one text run, added BEFORE rotating/resizing.
			std::vector<TextRun> runs0 = doc.textRuns(pg);
			size_t pick = runs0.size() / 3;
			while (pick < runs0.size() && runs0[pick].text.size() < 4) ++pick;
			if (pick >= runs0.size()) { std::printf("no text run\n"); return 2; }
			const std::wstring needle = runs0[pick].text;
			check(doc.addHighlight(pg, { runs0[pick].bbox }, RGB(255, 255, 0), 0.5f, e), "add highlight");
			std::vector<PdfDocument::PagePlanEntry> plan;
			for (int p = 0; p < doc.pageCount(); ++p) plan.push_back({ -1, p, p == pg ? rot : 0 });
			check(doc.rebuildFromPages(plan, e), "rotate page 0");
			PageSizePt shown = doc.pageSize(pg);
			bool shownLandscape = shown.w > shown.h;
			std::printf("  displayed before: %.0fx%.0f\n", shown.w, shown.h);
			check(doc.resizeToA4(e), "resizeToA4");
			PageSizePt after = doc.pageSize(pg);
			std::printf("  displayed after: %.1fx%.1f\n", after.w, after.h);
			bool isA4 = (std::fabs(after.w - 595.28f) < 1 && std::fabs(after.h - 841.89f) < 1) ||
				(std::fabs(after.w - 841.89f) < 1 && std::fabs(after.h - 595.28f) < 1);
			check(isA4, "page is A4");
			check((after.w > after.h) == shownLandscape, "keeps the orientation it was displayed in");
			// The highlight must still sit over the same words.
			std::vector<TextRun> runs1 = doc.textRuns(pg);
			const TextRun* run = nullptr;
			for (const TextRun& r : runs1) if (r.text == needle) { run = &r; break; }
			check(run != nullptr, "text run still found");
			if (run) {
				PageBitmap pb = doc.renderPage(pg, 1.0f);
				HDC hdc = CreateCompatibleDC(nullptr);
				HGDIOBJ old = SelectObject(hdc, pb.hbmp);
				// Count highlight-coloured pixels inside the run's box (the page
				// has other yellow elsewhere, so a whole-page measure proves nothing).
				long cnt = 0, total = 0;
				for (int y = std::max(0, (int)run->bbox.y0 - 2); y < std::min(pb.height, (int)run->bbox.y1 + 3); ++y)
					for (int x = std::max(0, (int)run->bbox.x0 - 2); x < std::min(pb.width, (int)run->bbox.x1 + 3); ++x) {
						COLORREF c = GetPixel(hdc, x, y);
						++total;
						if (GetRValue(c) > 200 && GetGValue(c) > 200 && GetBValue(c) < 190) ++cnt;
					}
				SelectObject(hdc, old); DeleteDC(hdc);
				std::printf("  highlight pixels inside the text box: %ld of %ld\n", cnt, total);
				check(total > 0 && cnt * 2 > total, "highlight still over its text");
			}
		}
		std::printf("\n--a4rotatetest failures: %d\n", failures);
		return failures == 0 ? 0 : 1;
	}

	// --renderpng mode: renders page argv[4] (default 0) at 2x to <output>.
	if (argc > 3 && wcscmp(argv[3], L"--renderpng") == 0) {
		Gdiplus::GdiplusStartupInput gdipIn;
		ULONG_PTR gdipToken = 0;
		if (Gdiplus::GdiplusStartup(&gdipToken, &gdipIn, nullptr) != Gdiplus::Ok) return 1;
		PdfDocument doc; std::string e; bool npw = false;
		if (!doc.open(input, e, npw)) { std::printf("open FAILED: %s\n", e.c_str()); return 2; }
		PageBitmap pb = doc.renderPage((argc > 4) ? _wtoi(argv[4]) : 0, 2.0f);
		Gdiplus::Bitmap bmp(pb.hbmp, nullptr);
		CLSID pngClsid = { 0x557cf406, 0x1a04, 0x11d3, { 0x9a, 0x73, 0x00, 0x00, 0xf8, 0x1e, 0xf3, 0x2e } };
		bmp.Save(output, &pngClsid, nullptr);
		std::printf("wrote render\n");
		return 0;
	}

	// --dumpfonts mode: prints the font dictionaries of a page's /Resources
	// (argv[4] = page, default 0), one level deep plus descriptors.
	if (argc > 3 && wcscmp(argv[3], L"--dumpfonts") == 0) {
		fz_context* ctx = fz_new_context(nullptr, nullptr, FZ_STORE_DEFAULT);
		fz_register_document_handlers(ctx);
		std::string up = ToUtf8(input);
		fz_try(ctx) {
			pdf_document* pdf = pdf_open_document(ctx, up.c_str());
			int pageNo = (argc > 4) ? _wtoi(argv[4]) : 0;
			pdf_obj* page = pdf_lookup_page_obj(ctx, pdf, pageNo);
			pdf_obj* res = pdf_dict_get_inheritable(ctx, page, PDF_NAME(Resources));
			pdf_obj* fonts = pdf_dict_get(ctx, res, PDF_NAME(Font));
			for (int i = 0; i < pdf_dict_len(ctx, fonts); ++i) {
				pdf_obj* f = pdf_resolve_indirect(ctx, pdf_dict_get_val(ctx, fonts, i));
				std::printf("=== /%s (obj %d)\n", pdf_to_name(ctx, pdf_dict_get_key(ctx, fonts, i)), pdf_to_num(ctx, f));
				pdf_print_obj(ctx, fz_stdout(ctx), f, 0, 0);
				std::printf("\n");
				pdf_obj* d = pdf_resolve_indirect(ctx, pdf_dict_get(ctx, f, PDF_NAME(FontDescriptor)));
				if (d) { pdf_print_obj(ctx, fz_stdout(ctx), d, 0, 0); std::printf("\n"); }
			}
			pdf_drop_document(ctx, pdf);
		}
		fz_catch(ctx) { std::printf("FAILED: %s\n", fz_caught_message(ctx)); }
		fz_drop_context(ctx);
		return 0;
	}

	// --dumpruns mode: prints every text run on page 0 whose text contains
	// argv[4] (or all of them if it is "*"), glyph by glyph, to show how a line
	// is actually stored (positions, advances, inferred spaces).
	if (argc > 4 && wcscmp(argv[3], L"--dumpruns") == 0) {
		PdfDocument doc; std::string e; bool npw = false;
		if (!doc.open(input, e, npw)) { std::printf("open FAILED: %s\n", e.c_str()); return 2; }
		int dumpPage = (argc > 5) ? _wtoi(argv[5]) : 0;
		for (const TextRun& r : doc.textRuns(dumpPage)) {
			if (wcscmp(argv[4], L"*") != 0 && r.text.find(argv[4]) == std::wstring::npos) continue;
			std::wprintf(L"RUN \"%ls\"  font=%hs size=%.2f bbox=(%.1f,%.1f)-(%.1f,%.1f)\n", r.text.c_str(), r.fontName.c_str(),
				r.size, r.bbox.x0, r.bbox.y0, r.bbox.x1, r.bbox.y1);
			for (size_t i = 0; i < r.glyphs.size(); ++i) {
				const TextGlyph& g = r.glyphs[i];
				std::wprintf(L"   %2zu '%lc' U+%04X  x=%.2f..%.2f y=%.2f%ls\n", i, g.unicode > 32 ? static_cast<wchar_t>(g.unicode) : L'_',
					g.unicode, g.x, g.endX, g.y, g.synthetic ? L"  (inferred space)" : L"");
			}
		}
		return 0;
	}

	// --edittexttest mode: Edit Text, headlessly. argv[4..] are find/replace
	// pairs; each finds the first page-content run containing `find` and
	// rewrites it with `find` -> `replace`. Asserts the new text reads back,
	// that every OTHER run on the page is untouched, and that it survives a
	// save + reopen. Writes <output>, <output>.before.png, <output>.after.png.
	if (argc > 5 && wcscmp(argv[3], L"--edittexttest") == 0) {
		Gdiplus::GdiplusStartupInput gdipIn;
		ULONG_PTR gdipToken = 0;
		if (Gdiplus::GdiplusStartup(&gdipToken, &gdipIn, nullptr) != Gdiplus::Ok) return 1;
		struct GdipShutdown { ULONG_PTR t; ~GdipShutdown() { Gdiplus::GdiplusShutdown(t); } } gdipGuard{ gdipToken };
		PdfDocument doc; std::string e; bool npw = false;
		if (!doc.open(input, e, npw)) { std::printf("open FAILED: %s\n", e.c_str()); return 2; }
		// EDITTEXT_INK=<page>: draw a red ink stroke first, as the app session does.
		if (const wchar_t* inkPage = _wgetenv(L"EDITTEXT_INK")) {
			std::vector<std::vector<PagePointF>> strokes(1);
			for (int i = 0; i < 20; ++i) strokes[0].push_back({ 40.0f + i * 5.0f, 60.0f + (i % 3) * 3.0f });
			std::string ie;
			bool iok = doc.addInk(_wtoi(inkPage), strokes, 0x0000FF, 1.5f, ie);
			std::printf("ink annotation: %s %s\n", iok ? "added" : "FAILED", ie.c_str());
		}
		auto savePng = [&](PdfDocument& d, int page, const wchar_t* suffix) {
			PageBitmap pb = d.renderPage(page, 1.5f);
			Gdiplus::Bitmap bmp(pb.hbmp, nullptr);
			CLSID pngClsid = { 0x557cf406, 0x1a04, 0x11d3, { 0x9a, 0x73, 0x00, 0x00, 0xf8, 0x1e, 0xf3, 0x2e } };
			bmp.Save((std::wstring(output) + suffix).c_str(), &pngClsid, nullptr);
		};
		auto runKey = [](const TextRun& r) { return std::to_string(static_cast<int>(r.glyphs[0].x)) + "," + std::to_string(static_cast<int>(r.glyphs[0].y)); };
		int failures = 0, page = -1;
		std::vector<std::wstring> expected;
		std::vector<std::string> editedKeys;
		std::map<std::string, std::pair<size_t, TextGlyph>> expStyle; // run key -> (first changed index, style to match)
		std::vector<TextRun> before;
		// Total "darkness" inside each run's box at 2x: used to prove that runs we
		// did NOT edit still render exactly as before (a content filter that drops
		// the line width of fill+stroke text makes every such heading bolder).
		auto inkSums = [](PdfDocument& d, int pg, const std::vector<TextRun>& runs) {
			std::map<std::string, long long> m;
			const float sc = 2.0f;
			PageBitmap pb = d.renderPage(pg, sc);
			HDC hdc = CreateCompatibleDC(nullptr);
			HGDIOBJ old = SelectObject(hdc, pb.hbmp);
			for (const TextRun& r : runs) {
				if (r.glyphs.empty()) continue;
				long long sum = 0;
				for (int y = (std::max)(0, static_cast<int>(r.bbox.y0 * sc)); y < static_cast<int>(r.bbox.y1 * sc) + 1 && y < pb.height; ++y)
					for (int x = (std::max)(0, static_cast<int>(r.bbox.x0 * sc)); x < static_cast<int>(r.bbox.x1 * sc) + 1 && x < pb.width; ++x) {
						COLORREF c = GetPixel(hdc, x, y);
						sum += 765 - (GetRValue(c) + GetGValue(c) + GetBValue(c));
					}
				m[std::to_string(static_cast<int>(r.glyphs[0].x)) + "," + std::to_string(static_cast<int>(r.glyphs[0].y))] = sum;
			}
			SelectObject(hdc, old);
			DeleteDC(hdc);
			return m;
		};
		std::map<std::string, long long> baseInk;
		std::vector<TextRun> editedRuns;
		for (int a = 4; a + 1 < argc; a += 2) {
			std::wstring find = argv[a], repl = argv[a + 1];
			if (repl == L"<del>") repl.clear(); // shells drop empty arguments
			bool done = false;
			for (int p = 0; p < doc.pageCount() && !done; ++p) {
				auto runs = doc.textRuns(p);
				for (const TextRun& r : runs) {
					size_t at = r.text.find(find);
					if (at == std::wstring::npos) continue;
					if (page < 0) { page = p; before = runs; savePng(doc, p, L".before.png"); baseInk = inkSums(doc, p, before); }
					std::wstring nt = r.text.substr(0, at) + repl + r.text.substr(at + find.size());
					std::string note;
					bool ok = doc.replaceTextRun(p, r, nt, e, note);
					std::wprintf(L"p%d run \"%ls\" (font %hs %.1fpt%ls%ls)\n   -> \"%ls\": %hs%hs%hs\n", p, r.text.c_str(),
						r.fontName.c_str(), r.size, r.bold ? L" bold" : L"", r.visible ? L"" : L" INVISIBLE",
						nt.c_str(), ok ? "ok" : "FAILED ", ok ? "" : e.c_str(), note.empty() ? "" : ("\n   note: " + note).c_str());
					if (!ok) ++failures;
					std::wstring trimmed = nt, old = r.text;
					while (!trimmed.empty() && trimmed.back() == L' ') trimmed.pop_back();
					while (!old.empty() && old.back() == L' ') old.pop_back();
					// Re-editing a line supersedes what an earlier edit expected of it.
					expected.erase(std::remove(expected.begin(), expected.end(), old), expected.end());
					expected.push_back(trimmed);
					editedKeys.push_back(runKey(r)); editedRuns.push_back(r);
					// The style replacement text must take: that of the character
					// before the first change (the engine's own rule).
					size_t kk = 0;
					while (kk < r.text.size() && kk < nt.size() && r.text[kk] == nt[kk]) ++kk;
					size_t si = 0;
					if (kk > 0) { si = std::min(kk, r.glyphs.size()) - 1; while (si > 0 && r.glyphs[si].synthetic) --si; }
					expStyle[runKey(r)] = { kk, r.glyphs[si] };
					done = true;
					break;
				}
			}
			if (!done) { std::wprintf(L"not found: \"%ls\"\n", find.c_str()); ++failures; }
		}
		if (page < 0) return 3;
		savePng(doc, page, L".after.png");

		auto check = [&](PdfDocument& d, const char* stage) {
			auto after = d.textRuns(page);
			std::wstring all;
			for (const TextRun& r : after) all += r.text + L"\n";
			for (const auto& x : expected) {
				bool found = all.find(x) != std::wstring::npos;
				// A re-emitted run may split at the old/new boundary; also accept
				// the text with that boundary's run break removed.
				if (!found) { std::wstring flat; for (const TextRun& r : after) flat += r.text; found = flat.find(x) != std::wstring::npos; }
				std::wprintf(L"  [%hs] \"%ls\" %ls\n", stage, x.c_str(), found ? L"present" : L"MISSING");
				if (!found) ++failures;
			}
			// The text layer reading back right isn't enough: a glyph can
			// decode to the right character yet draw nothing (a font subset
			// with that outline emptied out). Every non-space character of an
			// edited line must actually put ink on the page.
			{
				const float sc = 2.0f;
				PageBitmap pb = d.renderPage(page, sc);
				HDC hdc = CreateCompatibleDC(nullptr);
				HGDIOBJ old = SelectObject(hdc, pb.hbmp);
				for (const TextRun& r : after) {
					std::wstring t = r.text;
					while (!t.empty() && t.back() == L' ') t.pop_back();
					if (std::find(expected.begin(), expected.end(), t) == expected.end()) continue;
					std::wstring blanks;
					for (size_t i = 0; i < r.glyphs.size(); ++i) {
						const TextGlyph& g = r.glyphs[i];
						if (g.synthetic || g.unicode == ' ') continue;
						int x0 = static_cast<int>(g.x * sc), x1 = static_cast<int>(std::ceil(g.endX * sc));
						int y0 = static_cast<int>((g.y - 0.75f * r.size) * sc), y1 = static_cast<int>((g.y + 0.1f * r.size) * sc);
						int ink = 0;
						for (int y = y0; y < y1 && !ink; ++y)
							for (int x = x0; x < x1 && !ink; ++x) {
								COLORREF c = GetPixel(hdc, x, y);
								if (GetRValue(c) < 200 || GetGValue(c) < 200 || GetBValue(c) < 200) ink = 1;
							}
						if (!ink) blanks.push_back(static_cast<wchar_t>(g.unicode));
					}
					std::wprintf(L"  [%hs] ink check \"%ls\": %ls%ls\n", stage, t.c_str(),
						blanks.empty() ? L"every character drawn" : L"BLANK GLYPHS: ", blanks.c_str());
					if (!blanks.empty()) ++failures;
					// A glyph must not be drawn on top of the one before it. A font
					// that records no width for a character makes that character
					// advance 0, so its neighbour lands on it: every glyph is
					// "drawn" and reads back right, but the line is a smear.
					std::wstring stacked;
					for (size_t i = 0; i + 1 < r.glyphs.size(); ++i) {
						const TextGlyph& a = r.glyphs[i];
						const TextGlyph& b = r.glyphs[i + 1];
						if (a.synthetic || b.synthetic || a.unicode == ' ' || b.unicode == ' ') continue;
						float along = (b.x - a.endX) * r.dir.x + (b.y - a.endY) * r.dir.y;
						if (along < -0.25f * r.size) stacked.push_back(static_cast<wchar_t>(a.unicode));
					}
					std::wprintf(L"  [%hs] overlap check \"%ls\": %ls%ls\n", stage, t.c_str(),
						stacked.empty() ? L"no glyph drawn on top of another" : L"GLYPHS DRAWN OVER THEIR NEIGHBOUR: ", stacked.c_str());
					if (!stacked.empty()) ++failures;
					// The new text must be painted like the text it sits in: same fill,
					// and the same outline if it has one. A heavy fill+stroke header
					// re-typed as plain thin text reads back right, draws, and doesn't
					// overlap -- and is still wrong.
					auto es = expStyle.find(std::to_string(static_cast<int>(r.glyphs[0].x)) + "," + std::to_string(static_cast<int>(r.glyphs[0].y)));
					if (es != expStyle.end()) {
						const TextGlyph& want = es->second.second;
						std::wstring wrong;
						for (size_t i = es->second.first; i < r.glyphs.size(); ++i) {
							const TextGlyph& g = r.glyphs[i];
							if (g.synthetic || g.unicode == ' ') continue;
							bool same = g.stroked == want.stroked && g.fill == want.fill &&
								(!want.stroked || (g.strokeColor == want.strokeColor && std::fabs(g.strokeWidth - want.strokeWidth) < 0.05f));
							if (!same) wrong.push_back(static_cast<wchar_t>(g.unicode));
						}
						std::wprintf(L"  [%hs] style check \"%ls\" (%ls, stroke w=%.2f): %ls%ls\n", stage, t.c_str(),
							want.stroked ? L"fill+stroke" : L"plain", want.stroked ? want.strokeWidth : 0.0f,
							wrong.empty() ? L"new text painted like the original" : L"WRONG STYLE: ", wrong.c_str());
						if (!wrong.empty()) ++failures;
					}
				}
				SelectObject(hdc, old);
				DeleteDC(hdc);
			}
			// Runs away from the edit must also LOOK the same: same ink (allowing
			// 0.5% for anti-aliasing noise).
			{
				auto now = inkSums(d, page, after);
				int checked = 0; std::wstring heavier;
				for (const TextRun& b : before) {
					if (b.glyphs.empty()) continue;
					bool nearEdit = false;
					for (const TextRun& e2 : editedRuns)
						if (std::fabs(((b.bbox.y0 + b.bbox.y1) - (e2.bbox.y0 + e2.bbox.y1)) / 2) < 1.5f * (std::max)(b.size, e2.size) &&
							b.bbox.x0 < e2.bbox.x1 + 20 && b.bbox.x1 > e2.bbox.x0 - 20) nearEdit = true;
					if (nearEdit) continue;
					std::string k = runKey(b);
					auto bi = baseInk.find(k), ni = now.find(k);
					if (bi == baseInk.end() || ni == now.end() || bi->second < 2000) continue;
					++checked;
					double ratio = static_cast<double>(ni->second) / static_cast<double>(bi->second);
					if (ratio > 1.005 || ratio < 0.995) heavier += L"[" + b.text.substr(0, 24) + L"] ";
				}
				std::wprintf(L"  [%hs] render check: %d untouched runs %ls%ls\n", stage, checked,
					heavier.empty() ? L"render identically" : L"RENDER DIFFERENTLY: ", heavier.c_str());
				if (!heavier.empty()) ++failures;
			}
			// Every run we didn't edit must still be there, same text, same place.
			int untouched = 0, lost = 0;
			for (const TextRun& b : before) {
				if (std::find(editedKeys.begin(), editedKeys.end(), runKey(b)) != editedKeys.end()) continue;
				bool same = false;
				for (const TextRun& a2 : after) if (runKey(a2) == runKey(b) && a2.text == b.text) { same = true; break; }
				if (same) ++untouched;
				else { ++lost; std::wprintf(L"  [%hs] CHANGED OTHER RUN: \"%ls\"\n", stage, b.text.c_str()); }
			}
			std::printf("  [%s] other runs unchanged: %d, changed: %d\n", stage, untouched, lost);
			if (lost) ++failures;
		};
		check(doc, "in memory");
		if (!doc.save(output, false, e)) { std::printf("save FAILED: %s\n", e.c_str()); return 4; }
		PdfDocument doc2;
		if (!doc2.open(output, e, npw)) { std::printf("reopen FAILED: %s\n", e.c_str()); return 5; }
		check(doc2, "saved+reopened");
		std::printf("\n--edittexttest failures: %d\n", failures);
		return failures == 0 ? 0 : 1;
	}

	// --redactdiag mode: marks every hit of each search phrase (argv[4..]) for
	// redaction, applies, and prints each text line whose content changed --
	// so text removed OUTSIDE the marks shows up immediately. Also writes
	// <output>.before.png / <output>.after.png of the first affected page.
	if (argc > 4 && wcscmp(argv[3], L"--redactdiag") == 0) {
		Gdiplus::GdiplusStartupInput gdipIn;
		ULONG_PTR gdipToken = 0;
		if (Gdiplus::GdiplusStartup(&gdipToken, &gdipIn, nullptr) != Gdiplus::Ok) return 1;
		struct GdipShutdown { ULONG_PTR t; ~GdipShutdown() { Gdiplus::GdiplusShutdown(t); } } gdipGuard{ gdipToken };
		PdfDocument doc; std::string e; bool npw = false;
		if (!doc.open(input, e, npw)) { std::printf("open FAILED: %s\n", e.c_str()); return 2; }
		int page = -1;
		bool white = false;
		for (int a = 4; a < argc; ++a) {
			if (wcscmp(argv[a], L"--white") == 0) { white = true; continue; }
			std::string needle = ToUtf8(argv[a]);
			for (int p = 0; p < doc.pageCount(); ++p) {
				for (const PageRectPt& r : doc.searchPage(p, needle.c_str(), 16)) {
					std::printf("mark p%d \"%s\" rect (%.1f, %.1f)-(%.1f, %.1f)\n", p, needle.c_str(), r.x0, r.y0, r.x1, r.y1);
					doc.addRedaction(p, r, e);
					if (page < 0) page = p;
				}
			}
		}
		if (page < 0) { std::printf("no phrase found\n"); return 3; }
		auto lines = [&](int p) {
			std::vector<std::pair<float, std::wstring>> out;
			std::wstring cur; float y = -1;
			for (const PageChar& c : doc.pageChars(p)) {
				if (y < 0) y = c.quad.y0;
				cur += static_cast<wchar_t>(c.unicode);
				if (c.lineBreakAfter || c.paragraphBreakAfter) { out.push_back({ y, cur }); cur.clear(); y = -1; }
			}
			if (!cur.empty()) out.push_back({ y, cur });
			return out;
		};
		auto savePng = [&](const wchar_t* suffix) {
			PageBitmap pb = doc.renderPage(page, 1.5f);
			Gdiplus::Bitmap bmp(pb.hbmp, nullptr);
			CLSID pngClsid = { 0x557cf406, 0x1a04, 0x11d3, { 0x9a, 0x73, 0x00, 0x00, 0xf8, 0x1e, 0xf3, 0x2e } };
			bmp.Save((std::wstring(output) + suffix).c_str(), &pngClsid, nullptr);
		};
		auto before = lines(page);
		savePng(L".before.png");
		if (!doc.applyRedactions(white, e)) { std::printf("apply FAILED: %s\n", e.c_str()); return 4; }
		auto after = lines(page);
		savePng(L".after.png");
		std::printf("page %d: %zu lines before, %zu after\n", page, before.size(), after.size());
		// Match lines by y (within 2pt) and report the ones whose text changed.
		for (const auto& b : before) {
			const std::wstring* match = nullptr;
			for (const auto& a : after) if (std::fabs(a.first - b.first) < 2.0f) { match = &a.second; break; }
			if (!match || *match != b.second)
				std::wprintf(L"  CHANGED y=%.1f\n    before: %ls\n    after:  %ls\n", b.first, b.second.c_str(),
					match ? match->c_str() : L"(line gone)");
		}
		return 0;
	}

	// --imagetest mode: Insert Image / paste-an-image, headlessly. Builds a
	// blank page, places a half-transparent PNG and an EXIF-rotated JPEG via
	// addEncodedImageStamp(), then checks real pixel colours after save+reopen
	// and again after flattenAnnotationsToContent() (which must leave no
	// annotations behind). `input` is unused. Writes <output>, <output>.flat.pdf
	// and <output>.page0.png.
	if (argc > 3 && wcscmp(argv[3], L"--imagetest") == 0) {
		Gdiplus::GdiplusStartupInput gdipIn;
		ULONG_PTR gdipToken = 0;
		if (Gdiplus::GdiplusStartup(&gdipToken, &gdipIn, nullptr) != Gdiplus::Ok) return 1;
		struct GdipShutdown { ULONG_PTR t; ~GdipShutdown() { Gdiplus::GdiplusShutdown(t); } } gdipGuard{ gdipToken };

		// Left half red, right half blue; `clearRight` makes the blue half
		// fully transparent instead.
		auto encode = [](const wchar_t* mime, bool clearRight) {
			std::vector<unsigned char> out;
			Gdiplus::Bitmap bmp(200, 100, PixelFormat32bppARGB);
			for (int y = 0; y < 100; ++y)
				for (int x = 0; x < 200; ++x)
					bmp.SetPixel(x, y, x < 100 ? Gdiplus::Color(255, 255, 0, 0)
						: Gdiplus::Color(clearRight ? 0 : 255, 0, 0, 255));
			UINT n = 0, sz = 0;
			Gdiplus::GetImageEncodersSize(&n, &sz);
			std::vector<BYTE> buf(sz);
			auto* codecs = reinterpret_cast<Gdiplus::ImageCodecInfo*>(buf.data());
			Gdiplus::GetImageEncoders(n, sz, codecs);
			IStream* st = nullptr;
			CreateStreamOnHGlobal(nullptr, TRUE, &st);
			for (UINT i = 0; i < n; ++i)
				if (wcscmp(codecs[i].MimeType, mime) == 0) bmp.Save(st, &codecs[i].Clsid, nullptr);
			HGLOBAL hg = nullptr;
			GetHGlobalFromStream(st, &hg);
			STATSTG stat = {};
			st->Stat(&stat, STATFLAG_NONAME);
			const unsigned char* p = static_cast<const unsigned char*>(GlobalLock(hg));
			out.assign(p, p + stat.cbSize.QuadPart);
			GlobalUnlock(hg);
			st->Release();
			return out;
		};
		std::vector<unsigned char> png = encode(L"image/png", true);
		std::vector<unsigned char> jpg = encode(L"image/jpeg", false);
		// Tag the JPEG with EXIF orientation 6 ("rotate 90 CW to view"), the
		// way a phone camera stores a portrait photo: displayed upright it is
		// 100 wide x 200 tall with the red half on TOP.
		const unsigned char app1[] = {
			0xFF, 0xE1, 0x00, 0x22, 'E', 'x', 'i', 'f', 0, 0, 'I', 'I', 0x2A, 0x00, 8, 0, 0, 0,
			1, 0, 0x12, 0x01, 3, 0, 1, 0, 0, 0, 6, 0, 0, 0, 0, 0, 0, 0 };
		jpg.insert(jpg.begin() + 2, std::begin(app1), std::end(app1));

		std::wstring txt = std::wstring(output) + L".blank.txt";
		if (FILE* f = _wfopen(txt.c_str(), L"wb")) std::fclose(f);
		std::wstring blank = std::wstring(output) + L".blank.pdf";
		std::string e;
		if (!PdfDocument::ConvertFilesToPdf({ txt }, blank.c_str(), e, nullptr)) { std::printf("blank page FAILED: %s\n", e.c_str()); return 2; }
		DeleteFileW(txt.c_str());

		PdfDocument doc; bool npw = false;
		if (!doc.open(blank.c_str(), e, npw)) { std::printf("open FAILED: %s\n", e.c_str()); return 3; }
		float pw = 0, ph = 0, jw = 0, jh = 0;
		if (!doc.encodedImageSizePt(png, pw, ph, e) || !doc.encodedImageSizePt(jpg, jw, jh, e)) {
			std::printf("size FAILED: %s\n", e.c_str()); return 4;
		}
		std::printf("natural size: png %.0fx%.0f pt, exif jpeg %.0fx%.0f pt (expect 150x75, 75x150)\n", pw, ph, jw, jh);
		int failures = 0;
		if (!(jh > jw)) { std::printf("FAIL: EXIF rotation did not swap the JPEG's axes\n"); ++failures; }
		if (!doc.addEncodedImageStamp(0, { 50, 50, 250, 150 }, png, e) ||
			!doc.addEncodedImageStamp(0, { 300, 50, 400, 250 }, jpg, e)) {
			std::printf("addEncodedImageStamp FAILED: %s\n", e.c_str()); return 5;
		}

		auto sample = [](PdfDocument& d, int x, int y) {
			PageBitmap bmp = d.renderPage(0, 1.0f);
			HDC hdc = CreateCompatibleDC(nullptr);
			HGDIOBJ old = SelectObject(hdc, bmp.hbmp);
			COLORREF c = GetPixel(hdc, x, y);
			SelectObject(hdc, old); DeleteDC(hdc);
			return c;
		};
		auto isNear = [](COLORREF c, int r, int g, int b) {
			return std::abs(GetRValue(c) - r) < 40 && std::abs(GetGValue(c) - g) < 40 && std::abs(GetBValue(c) - b) < 40;
		};
		auto check = [&](PdfDocument& d, const char* stage) {
			struct { int x, y, r, g, b; const char* what; } pts[] = {
				{ 100, 100, 255, 0, 0, "png left half = red" },
				{ 200, 100, 255, 255, 255, "png right half = transparent (white page shows)" },
				{ 350, 100, 255, 0, 0, "exif jpeg top half = red" },
				{ 350, 200, 0, 0, 255, "exif jpeg bottom half = blue" },
			};
			for (auto& p : pts) {
				COLORREF c = sample(d, p.x, p.y);
				bool ok = isNear(c, p.r, p.g, p.b);
				std::printf("  [%s] %-48s RGB(%3d,%3d,%3d) %s\n", stage, p.what,
					GetRValue(c), GetGValue(c), GetBValue(c), ok ? "ok" : "FAIL");
				if (!ok) ++failures;
			}
		};

		if (!doc.save(output, false, e)) { std::printf("save FAILED: %s\n", e.c_str()); return 6; }
		PdfDocument doc2;
		if (!doc2.open(output, e, npw)) { std::printf("reopen FAILED: %s\n", e.c_str()); return 7; }
		std::printf("saved + reopened: %zu annot(s) on page 0 (expect 2)\n", doc2.pageAnnots(0).size());
		if (doc2.pageAnnots(0).size() != 2) ++failures;
		check(doc2, "stamps");
		{
			PageBitmap pb = doc2.renderPage(0, 1.0f);
			Gdiplus::Bitmap bmp(pb.hbmp, nullptr);
			CLSID pngClsid = { 0x557cf406, 0x1a04, 0x11d3, { 0x9a, 0x73, 0x00, 0x00, 0xf8, 0x1e, 0xf3, 0x2e } };
			std::wstring out = std::wstring(output) + L".page0.png";
			bmp.Save(out.c_str(), &pngClsid, nullptr);
		}

		if (!doc2.flattenAnnotationsToContent(e)) { std::printf("flatten FAILED: %s\n", e.c_str()); return 8; }
		std::wstring flat = std::wstring(output) + L".flat.pdf";
		if (!doc2.save(flat.c_str(), false, e)) { std::printf("flat save FAILED: %s\n", e.c_str()); return 9; }
		PdfDocument doc3;
		if (!doc3.open(flat.c_str(), e, npw)) { std::printf("flat reopen FAILED: %s\n", e.c_str()); return 10; }
		std::printf("flattened + reopened: %zu annot(s) on page 0 (expect 0)\n", doc3.pageAnnots(0).size());
		if (!doc3.pageAnnots(0).empty()) ++failures;
		check(doc3, "flat");
		DeleteFileW(blank.c_str());
		std::printf("\n--imagetest failures: %d\n", failures);
		return failures == 0 ? 0 : 1;
	}

	// --signtest mode: exercises the Sign tool's PDF layer headlessly --
	// RenderSignature() (both typed and drawn) -> addImageStamp() -> save ->
	// reopen -> render, then a second pass through flattenAnnotationsToContent()
	// (what "Finish & Lock" runs) to confirm the stamps bake in and every form
	// widget really does go away. Writes <output> and <output>.locked.pdf.
	if (argc > 3 && wcscmp(argv[3], L"--signtest") == 0) {
		// RenderSignature() draws with GDI+, which the GUI app starts up in
		// wWinMain -- this console harness has to do it itself.
		Gdiplus::GdiplusStartupInput gdipIn;
		ULONG_PTR gdipToken = 0;
		if (Gdiplus::GdiplusStartup(&gdipToken, &gdipIn, nullptr) != Gdiplus::Ok) {
			std::printf("GdiplusStartup FAILED\n");
			return 1;
		}
		struct GdipShutdown {
			ULONG_PTR t;
			~GdipShutdown() { Gdiplus::GdiplusShutdown(t); }
		} gdipGuard{ gdipToken };

		const std::vector<std::wstring>& faces = SignatureFontFaces();
		std::printf("handwriting fonts installed: %zu\n", faces.size());
		for (const auto& f : faces) std::printf("  %ls\n", f.c_str());

		// Every date format, applied to one sample date -- confirms the
		// picture strings resolve and that the chooser's labels match what
		// actually renders.
		std::printf("date formats:\n");
		for (int i = 0; i < 4; ++i) {
			Signature d;
			d.hasDate = true; d.dateYear = 2026; d.dateMonth = 9; d.dateDay = 1;
			d.dateFormat = static_cast<SigDateFormat>(i);
			std::wstring got = FormatSignatureDate(d);
			std::wstring label = SignatureDateFormatLabels()[i];
			std::printf("  [%d] %ls%s\n", i, got.c_str(),
				got == label ? "" : "   MISMATCH vs chooser label!");
			if (got.empty() || got != label) { std::printf("FAIL: date format %d\n", i); return 17; }
		}

		Signature typed;
		typed.kind = Signature::Kind::Typed;
		typed.text = argc > 4 ? argv[4] : L"Jane Q. Sample";
		typed.font = faces.front();
		typed.color = RGB(0, 0, 0);
		// Signature + date as one composed stamp: date below, the common
		// signature-block layout on a paper form.
		typed.hasDate = true;
		typed.dateYear = 2026; typed.dateMonth = 9; typed.dateDay = 1;
		typed.dateFormat = SigDateFormat::DMY;
		typed.datePos = SigDatePos::Below;

		// A simple two-stroke scribble, in the same normalized pad space the
		// signature pad captures into.
		Signature drawn;
		drawn.kind = Signature::Kind::Drawn;
		drawn.padAspect = 3.0f;
		drawn.color = RGB(0, 40, 160);
		std::vector<SigPoint> s1, s2;
		for (int i = 0; i <= 40; ++i) {
			float t = i / 40.0f;
			s1.push_back({ 0.05f + t * 0.6f, 0.6f - 0.35f * std::sin(t * 6.2f) });
		}
		for (int i = 0; i <= 10; ++i) s2.push_back({ 0.70f + i * 0.02f, 0.30f + i * 0.03f });
		drawn.strokes.push_back(s1);
		drawn.strokes.push_back(s2);
		// A drawn signature dates itself in the chosen handwriting face too,
		// laid out to the right this time to exercise the other position.
		drawn.font = faces.front();
		drawn.hasDate = true;
		drawn.dateYear = 2026; drawn.dateMonth = 9; drawn.dateDay = 1;
		drawn.dateFormat = SigDateFormat::DMonthY;
		drawn.datePos = SigDatePos::Right;

		// A dated signature must render WIDER or TALLER than the same
		// signature without one -- proof the date actually got composed in
		// rather than silently dropped.
		{
			Signature bare = typed;
			bare.hasDate = false;
			std::vector<BYTE> b1, b2;
			int w1 = 0, h1 = 0, w2 = 0, h2 = 0;
			if (!RenderSignature(bare, 320, b1, w1, h1) ||
				!RenderSignature(typed, 320, b2, w2, h2)) {
				std::printf("FAIL: could not render dated/undated pair\n");
				return 18;
			}
			std::printf("undated: %dx%d   dated(below): %dx%d\n", w1, h1, w2, h2);
			if (h2 <= h1) { std::printf("FAIL: date below did not add height\n"); return 19; }
		}

		// --- Saved-signature round trip, incl. backward compatibility -------
		// Touches the REAL registry (that's where signatures live), so the
		// user's own saved list is backed up first and restored at the end.
		{
			std::vector<Signature> backup = LoadSignatures();
			std::printf("saved signatures currently stored: %zu (backed up)\n", backup.size());

			// EVERY older record generation must still load rather than being
			// silently dropped -- v1 (pre-dates) and v2 (pre-remembered-size)
			// are both out in the wild on users' machines.
			HKEY key = nullptr;
			bool legacyOk = false;
			if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\PDFast\\Signatures", 0, nullptr, 0,
					KEY_SET_VALUE, nullptr, &key, nullptr) == ERROR_SUCCESS) {
				auto putRaw = [&](const wchar_t* name, const std::wstring& v) {
					RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(v.c_str()),
						static_cast<DWORD>((v.size() + 1) * sizeof(wchar_t)));
				};
				putRaw(L"Sig0", L"T|123456|" + faces.front() + L"|Legacy V1");
				putRaw(L"Sig1", L"T2|123456|2026-09-01,2,0|" + faces.front() + L"|Legacy V2");
				putRaw(L"Sig2", L"D2|001020|" + std::wstring(L"|") + faces.front() +
					L"|3.0000|0.1,0.5 0.9,0.5");
				for (int i = 3; i < 5; ++i) {
					wchar_t n[16]; swprintf(n, 16, L"Sig%d", i);
					RegDeleteValueW(key, n);
				}
				RegCloseKey(key);
				auto loaded = LoadSignatures();
				bool v1ok = loaded.size() > 0 && loaded[0].text == L"Legacy V1" &&
					!loaded[0].hasDate && loaded[0].heightPt == 0.0f;
				bool v2ok = loaded.size() > 1 && loaded[1].text == L"Legacy V2" &&
					loaded[1].hasDate && loaded[1].dateYear == 2026 && loaded[1].dateMonth == 9 &&
					loaded[1].dateFormat == SigDateFormat::DMonthY && loaded[1].heightPt == 0.0f;
				bool d2ok = loaded.size() > 2 && loaded[2].kind == Signature::Kind::Drawn &&
					!loaded[2].strokes.empty();
				std::printf("legacy records load -- v1 typed: %s, v2 typed+date: %s, v2 drawn: %s (%zu total)\n",
					v1ok ? "yes" : "NO", v2ok ? "yes" : "NO", d2ok ? "yes" : "NO", loaded.size());
				legacyOk = v1ok && v2ok && d2ok;
			}
			if (!legacyOk) { SaveSignatures(backup); std::printf("FAIL: legacy parse\n"); return 20; }

			// New form: signature + date must survive a full save/load cycle
			// with every date field intact.
			std::vector<Signature> list;
			Signature rt;
			rt.kind = Signature::Kind::Typed;
			rt.text = L"Round Trip";
			rt.font = faces.front();
			rt.color = RGB(16, 42, 140);
			rt.hasDate = true;
			rt.dateYear = 2027; rt.dateMonth = 3; rt.dateDay = 14;
			rt.dateFormat = SigDateFormat::ISO;
			rt.datePos = SigDatePos::Right;
			rt.heightPt = 42.5f;
			RememberSignature(list, rt);
			auto back = LoadSignatures();
			bool rtOk = !back.empty() && back[0].text == rt.text && back[0].font == rt.font &&
				back[0].color == rt.color && back[0].hasDate &&
				back[0].dateYear == 2027 && back[0].dateMonth == 3 && back[0].dateDay == 14 &&
				back[0].dateFormat == SigDateFormat::ISO && back[0].datePos == SigDatePos::Right &&
				std::fabs(back[0].heightPt - 42.5f) < 0.01f;

			// Re-saving the SAME signature at a new size must UPDATE that entry,
			// not add a second one differing only in height -- this is what
			// makes "resize on the page, then reuse at that size" work.
			Signature resized = rt;
			resized.heightPt = 61.0f;
			RememberSignature(list, resized);
			auto back2 = LoadSignatures();
			bool sizeOk = back2.size() == 1 && std::fabs(back2[0].heightPt - 61.0f) < 0.01f;
			std::printf("resize updates the saved entry in place: %s (%zu entr%s, height %.1f)\n",
				sizeOk ? "yes" : "NO", back2.size(), back2.size() == 1 ? "y" : "ies",
				back2.empty() ? 0.0f : back2[0].heightPt);
			rtOk = rtOk && sizeOk;
			std::printf("signature+date round trip: %s (date reads back as \"%ls\")\n",
				rtOk ? "ok" : "MISMATCH",
				back.empty() ? L"" : FormatSignatureDate(back[0]).c_str());

			SaveSignatures(backup); // restore the user's real list either way
			if (!rtOk) { std::printf("FAIL: signature+date round trip\n"); return 21; }
			std::printf("restored %zu saved signature(s)\n", backup.size());
		}

		PdfDocument doc;
		std::string e; bool npw = false;
		if (!doc.open(input, e, npw)) { std::printf("open failed: %s\n", e.c_str()); return 1; }
		std::printf("opened: %d pages\n", doc.pageCount());
		if (doc.pageCount() < 1) { std::printf("no pages\n"); return 1; }

		int placed = 0;
		float y = 60.0f;
		for (const Signature* sig : { &typed, &drawn }) {
			std::vector<BYTE> bgra; int w = 0, h = 0;
			if (!RenderSignature(*sig, 320, bgra, w, h)) {
				std::printf("RenderSignature FAILED (%s)\n",
					sig->kind == Signature::Kind::Typed ? "typed" : "drawn");
				return 2;
			}
			std::printf("rendered %s: %dx%d px (aspect %.2f)\n",
				sig->kind == Signature::Kind::Typed ? "typed" : "drawn", w, h,
				h ? static_cast<double>(w) / h : 0.0);
			// Place at a fixed 180pt width, aspect preserved -- the same shape
			// the canvas's click-to-drop placement uses.
			float wPt = 180.0f, hPt = wPt * h / static_cast<float>(w);
			PageRectPt rect{ 60.0f, y, 60.0f + wPt, y + hPt };
			if (!doc.addImageStamp(0, rect, bgra.data(), w, h, e)) {
				std::printf("addImageStamp FAILED: %s\n", e.c_str());
				return 3;
			}
			y += hPt + 20.0f;
			++placed;
		}
		std::printf("placed %d stamp(s); dirty=%d\n", placed, doc.dirty() ? 1 : 0);

		// Resize/move the stamps via setAnnotRect (what the resize handles do)
		// and confirm the image appearance survives -- MuPDF has its own Stamp
		// appearance generator that would otherwise replace it.
		{
			auto before = doc.pageAnnots(0);
			int resized = 0;
			for (const auto& ai : before) {
				if (ai.kind != AnnotKind::Stamp) continue;
				float w = ai.rect.x1 - ai.rect.x0, h = ai.rect.y1 - ai.rect.y0;
				// Grow 1.5x and shift right/down, i.e. both a resize and a move.
				PageRectPt moved{ ai.rect.x0 + 25.0f, ai.rect.y0 + 10.0f,
					ai.rect.x0 + 25.0f + w * 1.5f, ai.rect.y0 + 10.0f + h * 1.5f };
				if (!doc.setAnnotRect(0, ai.index, moved, e)) {
					std::printf("setAnnotRect FAILED on annot %d: %s\n", ai.index, e.c_str());
					return 14;
				}
				++resized;
			}
			std::printf("resized %d stamp(s)\n", resized);
			if (resized == 0) { std::printf("FAIL: no stamps found to resize\n"); return 15; }
			auto after = doc.pageAnnots(0);
			for (size_t i = 0; i < before.size() && i < after.size(); ++i) {
				if (before[i].kind != AnnotKind::Stamp) continue;
				float bw = before[i].rect.x1 - before[i].rect.x0;
				float aw = after[i].rect.x1 - after[i].rect.x0;
				std::printf("  annot %d width %.1f -> %.1f\n", before[i].index, bw, aw);
				if (aw < bw * 1.4f) { std::printf("FAIL: resize did not take effect\n"); return 16; }
			}
		}

		if (!doc.save(output, false, e)) { std::printf("save FAILED: %s\n", e.c_str()); return 4; }

		PdfDocument doc2; std::string e2; bool npw2 = false;
		if (!doc2.open(output, e2, npw2)) { std::printf("REOPEN FAILED: %s\n", e2.c_str()); return 5; }
		auto annots = doc2.pageAnnots(0);
		std::printf("reopened OK; page 0 reports %zu markup annot(s)\n", annots.size());
		// Dump page 0 to PNG so the stamps can be eyeballed: "renders without
		// error" is NOT enough here -- if MuPDF ever resynthesised the Stamp
		// appearance it would draw a generic rubber stamp and still succeed.
		{
			PageBitmap pb = doc2.renderPage(0, 1.5f);
			if (pb.hbmp) {
				Gdiplus::Bitmap bmp(pb.hbmp, nullptr);
				CLSID pngClsid = { 0x557cf406, 0x1a04, 0x11d3,
					{ 0x9a, 0x73, 0x00, 0x00, 0xf8, 0x1e, 0xf3, 0x2e } }; // image/png
				std::wstring png = std::wstring(output) + L".page0.png";
				if (bmp.Save(png.c_str(), &pngClsid, nullptr) == Gdiplus::Ok)
					std::printf("wrote %ls (%dx%d)\n", png.c_str(), pb.width, pb.height);
			}
		}
		for (int p = 0; p < doc2.pageCount(); ++p) {
			PageBitmap b = doc2.renderPage(p, 1.0f);
			if (!b.hbmp) { std::printf("RENDER FAILED on page %d\n", p); return 6; }
		}
		std::printf("all pages rendered OK\n");

		// Now the "Finish & Lock" half: bake everything in, confirm no live
		// widgets survive and page text is still extractable.
		size_t widgetsBefore = doc2.pageWidgets(0).size();
		size_t charsBefore = doc2.pageChars(0).size();
		if (!doc2.flattenAnnotationsToContent(e2)) {
			std::printf("flattenAnnotationsToContent FAILED: %s\n", e2.c_str());
			return 7;
		}
		std::wstring lockedPath = std::wstring(output) + L".locked.pdf";
		if (!doc2.save(lockedPath.c_str(), false, e2)) { std::printf("locked save FAILED: %s\n", e2.c_str()); return 8; }
		PdfDocument doc3; std::string e3; bool npw3 = false;
		if (!doc3.open(lockedPath.c_str(), e3, npw3)) { std::printf("LOCKED REOPEN FAILED: %s\n", e3.c_str()); return 9; }
		size_t widgetsAfter = doc3.pageWidgets(0).size();
		size_t annotsAfter = doc3.pageAnnots(0).size();
		size_t charsAfter = doc3.pageChars(0).size();
		std::printf("locked: widgets %zu -> %zu, annots -> %zu, page chars %zu -> %zu\n",
			widgetsBefore, widgetsAfter, annotsAfter, charsBefore, charsAfter);
		if (widgetsAfter != 0) { std::printf("FAIL: form widgets survived the lock\n"); return 10; }
		if (annotsAfter != 0) { std::printf("FAIL: annotations survived the lock\n"); return 11; }
		// Baking only ever APPENDS to page content, so extractable text can
		// grow (widget/free-text values become real content) but must never
		// shrink -- see the flatten notes in pdf_document.cpp.
		if (charsAfter < charsBefore) { std::printf("FAIL: page text shrank after locking\n"); return 12; }
		for (int p = 0; p < doc3.pageCount(); ++p) {
			PageBitmap b = doc3.renderPage(p, 1.0f);
			if (!b.hbmp) { std::printf("LOCKED RENDER FAILED on page %d\n", p); return 13; }
		}
		std::printf("locked file reopened + all pages rendered OK\n");
		return 0;
	}

	bool incremental = argc > 3 && wcscmp(argv[3], L"1") == 0;

	PdfDocument doc;
	std::string err;
	bool needsPw = false;
	if (!doc.open(input, err, needsPw)) {
		std::printf("open failed: %s (needsPw=%d)\n", err.c_str(), needsPw);
		return 1;
	}
	std::printf("opened: %d pages, isPdf=%d\n", doc.pageCount(), doc.isPdf());

	// Simulate real GUI usage: render pages (like thumbnails/canvas do),
	// then edit several different widget kinds across pages, re-rendering
	// after each edit (as the canvas does on invalidatePage), then save --
	// this interleaving is what a plain isolated edit+save test misses.
	for (int p = 0; p < doc.pageCount(); ++p) {
		PageBitmap bmp = doc.renderPage(p, 1.0f);
		std::printf("prerendered page %d (%dx%d)\n", p, bmp.width, bmp.height);
	}

	int editedText = 0, editedCheck = 0, editedChoice = 0;
	for (int p = 0; p < doc.pageCount(); ++p) {
		auto widgets = doc.pageWidgets(p);
		for (const auto& w : widgets) {
			if (w.kind == WidgetKind::Text && editedText < 3) {
				char buf[64]; std::snprintf(buf, sizeof(buf), "SAVE TEST %d", editedText);
				if (!doc.setTextWidget(p, w.index, buf, err))
					std::printf("setTextWidget p%d i%d failed: %s\n", p, w.index, err.c_str());
				else { std::printf("edited text p%d i%d\n", p, w.index); ++editedText; }
				PageBitmap b2 = doc.renderPage(p, 1.0f); (void)b2;
			} else if (w.kind == WidgetKind::Checkbox && editedCheck < 3) {
				if (!doc.toggleWidget(p, w.index, err))
					std::printf("toggleWidget p%d i%d failed: %s\n", p, w.index, err.c_str());
				else { std::printf("toggled checkbox p%d i%d\n", p, w.index); ++editedCheck; }
				PageBitmap b2 = doc.renderPage(p, 1.0f); (void)b2;
			} else if ((w.kind == WidgetKind::Combo || w.kind == WidgetKind::ListBox) && editedChoice < 3 && !w.options.empty()) {
				if (!doc.setChoiceWidget(p, w.index, w.options.back(), err))
					std::printf("setChoiceWidget p%d i%d failed: %s\n", p, w.index, err.c_str());
				else { std::printf("set choice p%d i%d = %s\n", p, w.index, w.options.back().c_str()); ++editedChoice; }
				PageBitmap b2 = doc.renderPage(p, 1.0f); (void)b2;
			}
		}
	}
	std::printf("total edits: text=%d checkbox=%d choice=%d\n", editedText, editedCheck, editedChoice);
	if (editedText == 0 && editedCheck == 0 && editedChoice == 0) {
		std::printf("no widgets edited\n");
		return 1;
	}
	int foundPage = 0, foundIdx = -1; // for the post-reopen spot check below

	// --- New Phase-3 APIs: create/edit/delete a FreeText annotation, and
	// extract page text (backs the "click existing text box to edit it",
	// "font size", "delete", and "select PDF text / copy" features). ---
	{
		PageRectPt rect{ 50, 50, 250, 90 };
		std::string aerr;
		if (!doc.addTextBox(0, rect, "Hello annotation", "Helv", 14.0f, 0x0000FF, aerr))
			std::printf("addTextBox failed: %s\n", aerr.c_str());
		else
			std::printf("addTextBox OK\n");

		auto annots = doc.pageAnnots(0);
		std::printf("page 0 has %d markup annotation(s)\n", static_cast<int>(annots.size()));
		int freeTextIdx = -1;
		for (const auto& a : annots) {
			if (a.kind == AnnotKind::FreeText && a.contents == "Hello annotation") {
				freeTextIdx = a.index;
				std::printf("  found FreeText idx=%d size=%.1f color=%06lX text='%s'\n",
					a.index, a.fontSize, a.color, a.contents.c_str());
			}
		}
		if (freeTextIdx >= 0) {
			AnnotInfo hit = doc.annotAt(0, { 150, 70 });
			std::printf("annotAt hit-test -> index=%d kind=%d\n", hit.index, static_cast<int>(hit.kind));

			PageRectPt resizedRect{ 50, 50, 300, 120 };
			if (!doc.setFreeTextAnnot(0, freeTextIdx, "Edited annotation", 18.0f, 0xFF0000, resizedRect, aerr))
				std::printf("setFreeTextAnnot failed: %s\n", aerr.c_str());
			else
				std::printf("setFreeTextAnnot OK\n");

			auto annots2 = doc.pageAnnots(0);
			for (const auto& a : annots2)
				if (a.index == freeTextIdx)
					std::printf("  after edit: size=%.1f color=%06lX text='%s' rect=(%.0f,%.0f,%.0f,%.0f)\n",
						a.fontSize, a.color, a.contents.c_str(), a.rect.x0, a.rect.y0, a.rect.x1, a.rect.y1);

			// Exercise the "transparent inline edit background" render path:
			// hide freeTextIdx for one render, then confirm the flag was
			// restored (annotation still present/visible in a normal render).
			PageBitmap hiddenRender = doc.renderPageWithoutAnnot(0, 1.0f, freeTextIdx);
			std::printf("renderPageWithoutAnnot -> %dx%d\n", hiddenRender.width, hiddenRender.height);
			auto annotsAfterHide = doc.pageAnnots(0);
			bool stillThere = false;
			for (const auto& a : annotsAfterHide) if (a.index == freeTextIdx) stillThere = true;
			std::printf("annotation still listed after hide/restore: %s\n", stillThere ? "yes" : "NO (bug!)");

			if (!doc.deleteAnnot(0, freeTextIdx, aerr))
				std::printf("deleteAnnot failed: %s\n", aerr.c_str());
			else
				std::printf("deleteAnnot OK\n");

			auto annots3 = doc.pageAnnots(0);
			std::printf("page 0 has %d markup annotation(s) after delete\n", static_cast<int>(annots3.size()));
		} else {
			std::printf("FreeText annotation not found after creation!\n");
		}

		auto chars = doc.pageChars(0);
		std::printf("pageChars(0) returned %d characters\n", static_cast<int>(chars.size()));
		if (!chars.empty()) {
			std::string preview;
			for (size_t i = 0; i < chars.size() && i < 40; ++i) preview += static_cast<char>(chars[i].unicode < 128 ? chars[i].unicode : '?');
			std::printf("  first chars: '%s'\n", preview.c_str());
		}
	}

	if (!doc.save(output, incremental, err)) {
		std::printf("save failed: %s\n", err.c_str());
		return 1;
	}
	std::printf("saved (incremental=%d) to output\n", incremental ? 1 : 0);

	// Reopen the saved file in a FRESH PdfDocument/context to verify it's valid.
	PdfDocument doc2;
	std::string err2;
	bool needsPw2 = false;
	if (!doc2.open(output, err2, needsPw2)) {
		std::printf("REOPEN FAILED: %s (needsPw=%d)\n", err2.c_str(), needsPw2);
		return 2;
	}
	std::printf("reopened OK: %d pages\n", doc2.pageCount());
	for (int p = 0; p < doc2.pageCount(); ++p) {
		for (const auto& w : doc2.pageWidgets(p)) {
			if (w.value.rfind("SAVE TEST", 0) == 0)
				std::printf("  p%d i%d value='%s'\n", p, w.index, w.value.c_str());
		}
	}
	// Also fully render every page post-save to catch any structural damage
	// that only manifests when MuPDF tries to interpret content/resources.
	for (int p = 0; p < doc2.pageCount(); ++p) {
		PageBitmap b = doc2.renderPage(p, 1.0f);
		if (!b.hbmp) { std::printf("RENDER FAILED on page %d after reopen\n", p); return 3; }
	}
	std::printf("all pages re-rendered OK after reopen\n");
	(void)foundPage;
	return 0;
}
