#include <windows.h>
#include <shlwapi.h>
#include <algorithm>
#pragma comment(lib, "Shlwapi.lib")
#include "conv.h"
#include <string.h>

// Decode with the same code page as the Win32 A APIs. In CP932 a 0x5c
// trail byte belongs to the preceding character, not to the path syntax.
bool ValidNfsComponent(const std::string &name, unsigned codePage)
{
    if (name.empty() || name.size() > 255 || name == ".." ||
        name.find('\0') != std::string::npos) return false;
    wchar_t decoded[255];
    int n = MultiByteToWideChar(codePage, MB_ERR_INVALID_CHARS, name.data(),
                                static_cast<int>(name.size()), decoded, 255);
    if (!n) return false;
    for (int i = 0; i < n; ++i)
        if (decoded[i] == L'\\' || decoded[i] == L'/' || decoded[i] == L':') return false;
    return true;
}

size_t PathSeparator(const std::string &path, bool first, size_t start)
{
    const UINT cp = GetACP();
    size_t result = std::string::npos;
    for (size_t i = start; i < path.size(); ++i) {
        const unsigned char c = path[i];
        if (c >= 0x80 && IsDBCSLeadByteEx(cp, c)) ++i;
        else if (c == '\\') {
            if (first) return i;
            result = i;
        }
    }
    return result;
}

bool EndsInPathSeparator(const std::string &path)
{
    return !path.empty() && path.back() == '\\' && PathSeparator(path) == path.size() - 1;
}

void NormalizeMountSeparators(std::string &path)
{
    const UINT cp = GetACP();
    for (size_t i = 0; i < path.size(); ++i) {
        const unsigned char c = path[i];
        if (c >= 0x80 && IsDBCSLeadByteEx(cp, c)) ++i;
        else if (c == '\\') path[i] = '/';
    }
}

// Windows normalizes the link path, but the stored target can mix long
// names and 8.3 aliases. Query only the link's ancestors, never the target
// itself. A dangling link must still return its literal unmatched suffix.
static void MatchShortParents(const std::wstring &source, std::wstring &target)
{
    size_t start = 0;
    for (;;) {
        const size_t end = source.find(L'\\', start);
        const size_t targetEnd = target.find(L'\\', start);
        if (end == std::wstring::npos || targetEnd == std::wstring::npos) return;

        const std::wstring part = target.substr(start, targetEnd - start);
        const std::wstring name = source.substr(start, end - start);
        if (CompareStringOrdinal(name.c_str(), -1, part.c_str(), -1, TRUE) != CSTR_EQUAL) {
            wchar_t path[MAX_PATH];
            DWORD n = GetShortPathNameW(source.substr(0, end).c_str(), path, MAX_PATH);
            if (!n || n >= MAX_PATH ||
                CompareStringOrdinal(PathFindFileNameW(path), -1, part.c_str(), -1, TRUE) != CSTR_EQUAL)
                return;
            target.replace(start, part.size(), name);
        }
        start = end + 1;
    }
}

bool FormatLinkTarget(const char *link, std::wstring target, std::string &result)
{
    if (target.empty() || target.find(L'\0') != std::wstring::npos) return false;
    const UINT cp = GetACP();
    if (!PathIsRelativeW(target.c_str())) {
        // Junction substitute names use the NT prefix. Match the extended
        // Win32 path of the link before computing a path from its parent.
        if (target.compare(0, 4, L"\\??\\") == 0) target[1] = L'\\';
        else if (target.compare(0, 4, L"\\\\?\\") != 0) {
            if (target.compare(0, 2, L"\\\\") == 0)
                target = L"\\\\?\\UNC\\" + target.substr(2);
            else target = L"\\\\?\\" + target;
        }
        wchar_t source[MAX_PATH], relative[MAX_PATH];
        if (target.size() >= MAX_PATH ||
            !MultiByteToWideChar(cp, MB_ERR_INVALID_CHARS, link, -1, source, MAX_PATH)) return false;
        MatchShortParents(source, target);
        if (target.size() >= MAX_PATH ||
            !PathRelativePathToW(relative, source, FILE_ATTRIBUTE_NORMAL,
                                 target.c_str(), FILE_ATTRIBUTE_DIRECTORY)) return false;
        target = relative;
    }
    // Replace separators before encoding. A CP932 trail byte can also be 0x5c.
    std::replace(target.begin(), target.end(), L'\\', L'/');
    return EncodeLinkTarget(target, result);
}

bool EncodeLinkTarget(const std::wstring &target, std::string &result)
{
    const UINT cp = GetACP();
    BOOL substituted = FALSE;
    BOOL *usedDefault = cp == CP_UTF8 ? nullptr : &substituted;
    const DWORD flags = cp == CP_UTF8 ? WC_ERR_INVALID_CHARS : WC_NO_BEST_FIT_CHARS;
    int bytes = WideCharToMultiByte(cp, flags, target.data(), (int)target.size(),
                                    nullptr, 0, nullptr, usedDefault);
    if (!bytes || substituted) return false;
    result.resize(bytes);
    return WideCharToMultiByte(cp, flags, target.data(), (int)target.size(),
                               &result[0], bytes, nullptr, usedDefault) == bytes && !substituted;
}

wchar_t* _conv_from_utf8(const char* s) {
	if (!s) return NULL;
	auto count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, NULL, 0);
	if (count == 0) {
		return NULL;
	}
	auto dest = new wchar_t[count];
	auto err = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, dest, count);
	if (err == 0) {
		delete[] dest;
		return NULL;
	}
	return dest;
}

wchar_t* _conv_from_932(const char* s) {
	if (!s) return NULL;
	auto count = MultiByteToWideChar(932, MB_ERR_INVALID_CHARS, s, -1, NULL, 0);
	if (count == 0) {
		return NULL;
	}
	auto dest = new wchar_t[count];
	auto err = MultiByteToWideChar(932, MB_ERR_INVALID_CHARS, s, -1, dest, count);
	if (err == 0) {
		delete[] dest;
		return NULL;
	}
	return dest;
}

char* _conv_to_932(const wchar_t* s) {
	if (!s) return NULL;
	auto count = WideCharToMultiByte(932, 0, s, -1, NULL, 0, NULL, NULL);
	if (count == 0) {
		return NULL;
	}
	auto dest = new char[count];
	auto err = WideCharToMultiByte(932, 0, s, -1, dest, count, NULL, NULL);
	if (err == 0) {
		delete[] dest;
		return NULL;
	}
	return dest;
}

char* _utf8_to_932(const char* s){
    auto utf8 = _conv_from_utf8(s);
    if (!utf8) return NULL;
    auto sjis = _conv_to_932(utf8);
    delete[] utf8;
    return sjis;
}

