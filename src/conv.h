#pragma once
#include <string>

bool ValidNfsComponent(const std::string &name, unsigned codePage);
// Start at a character boundary. The returned offset is relative to the whole path.
size_t PathSeparator(const std::string &path, bool first = false, size_t start = 0);
bool EndsInPathSeparator(const std::string &path);
void NormalizeMountSeparators(std::string &path);
bool FormatLinkTarget(const char *link, std::wstring target, std::string &result);
bool EncodeLinkTarget(const std::wstring &target, std::string &result);

wchar_t* _conv_from_utf8(const char* s);
wchar_t* _conv_from_932(const char* s);
char* _conv_to_932(const wchar_t* s);
char* _utf8_to_932(const char* s);
