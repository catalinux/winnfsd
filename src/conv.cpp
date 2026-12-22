#include <windows.h>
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

size_t PathSeparator(const std::string &path, bool first)
{
    const UINT cp = GetACP();
    size_t result = std::string::npos;
    for (size_t i = 0; i < path.size(); ++i) {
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

