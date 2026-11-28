// Exercise the real Win32 writer with local HGLOBAL allocations and a fake
// clipboard owner. No test opens, reads, clears or writes the user's clipboard.
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>

#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "chast/clipboard.h"
#include "chast/clipboard_virtual.h"
#include "chast/png.h"
#include "chast/protocol.h"

namespace {
struct Probe {
    std::map<HGLOBAL, bool> handles;  // true once ownership was transferred
    std::map<UINT, std::vector<uint8_t>> published;
    std::map<UINT, HGLOBAL> published_handles;
    std::vector<UINT> order;
    int allocations = 0, locks = 0, conversions = 0;
    int fail_allocation = 0, fail_lock = 0, fail_conversion = 0;
    int opened = 0, emptied = 0, closed = 0;
    bool deny_open = false, deny_empty = false, freed_owned = false;
    UINT reject_format = 0;
} probe;
bool reject_svg_registration = false;
int failures = 0;
const std::vector<uint8_t> original{'o', 'l', 'd', '-', 'c', 'o', 'p', 'y'};

void check(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++failures;
}

void reset() {
    for (const auto& [handle, owned] : probe.handles) GlobalFree(handle);
    probe = {};
    probe.published[CF_UNICODETEXT] = original;
}

UINT WINAPI register_format(LPCWSTR name) {
    if (reject_svg_registration && std::wstring(name) == L"image/svg+xml") return 0;
    static std::map<std::wstring, UINT> formats;
    const auto [it, inserted] = formats.emplace(name, 0xc000u + static_cast<UINT>(formats.size()));
    return it->second;
}

HGLOBAL WINAPI allocate(UINT flags, SIZE_T bytes) {
    if (++probe.allocations == probe.fail_allocation) return nullptr;
    HGLOBAL handle = GlobalAlloc(flags, bytes);
    if (handle) probe.handles[handle] = false;
    return handle;
}

LPVOID WINAPI lock(HGLOBAL handle) {
    if (++probe.locks == probe.fail_lock) return nullptr;
    return GlobalLock(handle);
}

HGLOBAL WINAPI probe_free(HGLOBAL handle) {
    const auto it = probe.handles.find(handle);
    if (it == probe.handles.end() || it->second) {
        probe.freed_owned = true;
        return handle;
    }
    probe.handles.erase(it);
    return GlobalFree(handle);
}

int WINAPI convert(UINT codepage, DWORD flags, LPCCH source, int bytes,
                   LPWSTR target, int capacity) {
    if (++probe.conversions == probe.fail_conversion) return 0;
    return MultiByteToWideChar(codepage, flags, source, bytes, target, capacity);
}

BOOL WINAPI open(HWND) { ++probe.opened; return !probe.deny_open; }
BOOL WINAPI close() { ++probe.closed; return TRUE; }
BOOL WINAPI empty() {
    ++probe.emptied;
    if (probe.deny_empty) return FALSE;
    probe.published.clear();
    return TRUE;
}
HANDLE WINAPI publish(UINT format, HANDLE handle) {
    if (format == probe.reject_format) return nullptr;
    const auto* data = static_cast<const uint8_t*>(GlobalLock(handle));
    if (!data) return nullptr;
    probe.published[format] = std::vector<uint8_t>(data, data + GlobalSize(handle));
    GlobalUnlock(handle);
    probe.handles.at(handle) = true;
    probe.published_handles[format] = handle;
    probe.order.push_back(format);
    return handle;
}
void WINAPI no_sleep(DWORD) {}
}  // namespace

// Compile the shipping writer, replacing only the OS boundary. Validation,
// conversion, allocation contents, staging and ownership code stay real.
#define RegisterClipboardFormatW register_format
#define GlobalAlloc allocate
#define GlobalLock lock
#define GlobalFree probe_free
#define MultiByteToWideChar convert
#define OpenClipboard open
#define CloseClipboard close
#define EmptyClipboard empty
#define SetClipboardData publish
#define Sleep no_sleep
#include "../src/clipboard/clipboard_win.cc"
#undef RegisterClipboardFormatW
#undef GlobalAlloc
#undef GlobalLock
#undef GlobalFree
#undef MultiByteToWideChar
#undef OpenClipboard
#undef CloseClipboard
#undef EmptyClipboard
#undef SetClipboardData
#undef Sleep

int main(int argc, char** argv) {
    reject_svg_registration = argc == 2 && std::string(argv[1]) == "--registration-failure";
    const std::string text = "  \xe4\xbd\xa0\xe5\xa5\xbd\xf0\x9f\x99\x82\nZ  ";
    const std::string rtf = "{\\rtf1 fallback}";
    const std::string svg = "<svg xmlns='http://www.w3.org/2000/svg'><path d='M0 0h4v4z'/></svg>";
    const uint8_t pixels[4] = {0, 0, 255, 255};
    std::vector<uint8_t> png;
    std::string error;
    if (!chast::encode_png_bgra(pixels, 1, 1, 4, png, &error)) {
        std::fprintf(stderr, "PNG fixture: %s\n", error.c_str());
        return 1;
    }
    chast::ClipboardContent content;
    content.formats = {
        {chast::ClipboardFormat::Text, {text.begin(), text.end()}},
        {chast::ClipboardFormat::Rtf, {rtf.begin(), rtf.end()}},
        {chast::ClipboardFormat::Png, png},
        {chast::ClipboardFormat::Svg, {svg.begin(), svg.end()}}};
    check(chast::valid_clipboard_content(content, &error), "valid mixed Text/RTF/PNG/SVG source");

    const auto preserves_original = [&] (const std::string& stage) {
        error.clear();
        check(!chast::write_clipboard(content, &error), stage + " refuses incomplete preparation");
        check(!error.empty(), stage + " reports a reason");
        check(probe.opened == 0 && probe.emptied == 0 && probe.closed == 0 &&
                  probe.published.size() == 1 && probe.published.at(CF_UNICODETEXT) == original,
              stage + " leaves the original clipboard untouched");
        check(probe.handles.empty() && !probe.freed_owned, stage + " releases every staged handle");
    };
    if (reject_svg_registration) {
        reset();
        preserves_original("format registration failure");
    } else {
        // Five independent allocations: SVG, PNG, image/png, RTF, Unicode text.
        for (int index = 1; index <= 5; ++index) {
            reset(); probe.fail_allocation = index;
            preserves_original("allocation " + std::to_string(index));
            reset(); probe.fail_lock = index;
            preserves_original("lock " + std::to_string(index));
        }
        for (int index = 1; index <= 2; ++index) {
            reset(); probe.fail_conversion = index;
            preserves_original("text conversion " + std::to_string(index));
        }
        reset(); probe.deny_open = true;
        check(!chast::write_clipboard(content, &error) && probe.emptied == 0 &&
                  probe.published.at(CF_UNICODETEXT) == original && probe.handles.empty(),
              "busy clipboard retains original and frees all staged handles");
        reset(); probe.deny_empty = true;
        check(!chast::write_clipboard(content, &error) && probe.closed == 1 &&
                  probe.published.at(CF_UNICODETEXT) == original && probe.handles.empty(),
              "failed clear retains original and frees all staged handles");
        reset();
        check(chast::write_clipboard(content, &error) && probe.opened == 1 &&
                  probe.emptied == 1 && probe.closed == 1 && probe.published.size() == 5,
              "successful item publishes all five native representations once");
        const UINT png_id = register_format(L"PNG"), png_mime_id = register_format(L"image/png");
        const auto equals_bytes = [](UINT format, const std::vector<uint8_t>& bytes) {
            const auto it = probe.published.find(format);
            // GlobalSize may round up; only the requested payload is meaningful.
            return it != probe.published.end() && it->second.size() >= bytes.size() &&
                   std::memcmp(it->second.data(), bytes.data(), bytes.size()) == 0;
        };
        const std::wstring wide = L"  \u4f60\u597d\U0001f642\nZ  ";
        const auto* wide_bytes = reinterpret_cast<const uint8_t*>(wide.c_str());
        check(equals_bytes(CF_UNICODETEXT, {wide_bytes, wide_bytes + (wide.size() + 1) * sizeof(wchar_t)}) &&
                  probe.order.back() == CF_UNICODETEXT,
              "Unicode, whitespace and terminator survive; plain fallback is published last");
        check(equals_bytes(png_id, png) && equals_bytes(png_mime_id, png) &&
                  probe.published_handles[png_id] != probe.published_handles[png_mime_id],
              "PNG aliases carry intact bytes in independently owned handles");
        check(equals_bytes(register_format(L"image/svg+xml"), {svg.begin(), svg.end()}) &&
                  equals_bytes(register_format(L"Rich Text Format"), {rtf.begin(), rtf.end()}) &&
                  !probe.freed_owned,
              "SVG/RTF bytes survive and transferred handles are never freed by writer");
        reset(); probe.reject_format = png_id;
        check(chast::write_clipboard(content, &error) && probe.published.size() == 4 &&
                  probe.handles.size() == 4 && !probe.freed_owned && probe.closed == 1,
              "OS rejection frees the rejected PNG handle and preserves accepted fallbacks");
    }
    reset();
    std::printf("clipboard write checks: %d failure(s)\n", failures);
    return failures == 0 ? 0 : 1;
}
