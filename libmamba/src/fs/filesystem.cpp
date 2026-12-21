// Copyright (c) 2019, QuantStack and Mamba Contributors
//
// Distributed under the terms of the BSD 3-Clause License.
//
// The full license is in the file LICENSE, distributed with this software.

#ifdef _WIN32
#include <algorithm>
#endif
#include <filesystem>
#include <string>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
// We can use the presence of UTIME_OMIT to detect platforms that provide
// utimensat.
#if defined(UTIME_OMIT)
#define USE_UTIMENSAT
#endif
#endif

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "mamba/fs/filesystem.hpp"
#include "mamba/util/encoding.hpp"
#include "mamba/util/string.hpp"

namespace mamba::fs
{

#if defined(_WIN32)
    // Maintain `\` on Windows, `/` on other platforms
    std::filesystem::path normalized_separators(std::filesystem::path path)
    {
        auto native_string = path.native();
        static constexpr wchar_t platform_sep = L'\\';
        static constexpr wchar_t other_sep = L'/';
        std::replace(native_string.begin(), native_string.end(), other_sep, platform_sep);
        path = std::move(native_string);
        return path;
    }

    bool is_network_path(const std::filesystem::path& path)
    {
        std::error_code ec;
        const std::filesystem::path absolute_path = std::filesystem::absolute(path, ec);
        if (ec)
        {
            return false;
        }
        std::wstring_view native = absolute_path.native();

        // The Win32 namespace prefixes `\\?\` and `\\.\` are followed by either
        // `UNC\server\share` (case insensitive) or a drive such as `C:\`.
        static constexpr std::wstring_view file_namespace_prefix = L"\\\\?\\";
        static constexpr std::wstring_view device_namespace_prefix = L"\\\\.\\";
        static constexpr std::wstring_view namespace_unc = L"UNC\\";
        static constexpr std::wstring_view unc_prefix = L"\\\\";
        if (native.starts_with(file_namespace_prefix) || native.starts_with(device_namespace_prefix))
        {
            // Both prefixes have the same length.
            native.remove_prefix(file_namespace_prefix.size());
            if (util::to_upper(native.substr(0, namespace_unc.size())) == namespace_unc)
            {
                return true;
            }
        }
        else if (native.starts_with(unc_prefix))
        {
            return true;
        }

        // A drive letter, possibly mapped to a network share. Anything else before the colon
        // (e.g. `0:` or `?:`) is not a drive.
        const auto is_drive_letter = [](wchar_t c)
        { return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z'); };
        if (native.size() >= 2 && is_drive_letter(native[0]) && native[1] == L':')
        {
            const std::wstring drive_root = std::wstring(native.substr(0, 2)) + L"\\";
            return ::GetDriveTypeW(drive_root.c_str()) == DRIVE_REMOTE;
        }
        return false;
    }
#else
    // noop on non-Windows platforms
    std::filesystem::path normalized_separators(std::filesystem::path path)
    {
        return path;
    }

    bool is_network_path(const std::filesystem::path&)
    {
        return false;
    }
#endif

    std::string to_utf8(const std::filesystem::path& path, Utf8Options utf8_options)
    {
        const auto u8str = [&]
        {
            if (utf8_options.normalize_sep)
            {
                return normalized_separators(path).u8string();
            }
            else
            {
                return path.u8string();
            }
        }();

        return util::to_utf8_std_string(u8str);
    }

    std::filesystem::path from_utf8(std::string_view u8string)
    {
        return normalized_separators(util::to_u8string(u8string));
    }

    void last_write_time(const u8path& path, now, std::error_code& ec) noexcept
    {
#if defined(USE_UTIMENSAT)
        if (utimensat(AT_FDCWD, path.string().c_str(), NULL, 0) == -1)
        {
            ec = std::error_code(errno, std::generic_category());
        }
#else
        auto new_time = fs::file_time_type::clock::now();
        std::filesystem::last_write_time(path, new_time, ec);
#endif
    }
}
