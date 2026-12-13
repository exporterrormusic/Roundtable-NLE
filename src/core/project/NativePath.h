#pragma once
#include <filesystem>
namespace studio2 {
// Only pass the extended form to filesystem I/O. The project retains its
// original display path so relative asset resolution is unchanged.
inline std::filesystem::path fileIO(const std::filesystem::path &path) {
#ifdef _WIN32
    if(path.empty()) return path;
    std::error_code ec;
    auto full=std::filesystem::absolute(path,ec);
    if(ec || full.native().size()<240) return path;
    auto native=full.lexically_normal().make_preferred().native();
    if(native.starts_with(L"\\\\?\\") || native.starts_with(L"\\\\.\\")) return path;
    if(native.starts_with(L"\\\\")) return L"\\\\?\\UNC\\"+native.substr(2);
    if(native.size()>=3 && native[1]==L':' && native[2]==L'\\') return L"\\\\?\\"+native;
#endif
    return path;
}
}
