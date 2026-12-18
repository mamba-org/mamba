#include <iostream>
#include <regex>
#include <vector>

#ifndef _WIN32
#include <clocale>
// To find the path of `libmamba`'s library.
#include <dlfcn.h>
#include <sys/ioctl.h>
#include <sys/utsname.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <cerrno>
#include <cstring>

#include <fcntl.h>
#include <libproc.h>
#include <mach-o/dyld.h>
#include <spawn.h>
#include <sys/wait.h>
#endif
#include <inttypes.h>
#include <limits.h>
#else
#include <atomic>

#include <intrin.h>
#include <io.h>
#include <shlobj_core.h>
#include <windows.h>
// Incomplete header included last
#include <tlhelp32.h>
#include <WinReg.hpp>

#include "mamba/core/context.hpp"
#endif

#include <fmt/color.h>
#include <fmt/format.h>
#include <fmt/ostream.h>

#include "mamba/core/error_handling.hpp"
#include "mamba/core/output.hpp"
#include "mamba/core/util_os.hpp"
#include "mamba/fs/filesystem.hpp"
#include "mamba/util/build.hpp"
#include "mamba/util/environment.hpp"
#include "mamba/util/os_win.hpp"
#include "mamba/util/string.hpp"

#ifdef _WIN32
static_assert(std::is_same_v<mamba::DWORD, ::DWORD>);
#endif

#if defined(__APPLE__)
extern "C" char** environ;
#endif

namespace mamba
{

#ifdef _WIN32
    fs::u8path get_hmodule_path(HMODULE hModule)
    {
        std::wstring buffer(MAX_PATH, '\0');
        DWORD new_size = MAX_PATH;
        DWORD size = 0;
        // There's unfortunately no way to know how much space is needed,
        // so we just keep doubling the size of the buffer until the path fits.
        while (true)
        {
            size = GetModuleFileNameW(hModule, buffer.data(), static_cast<DWORD>(buffer.size()));
            if (size == 0)
            {
                throw mamba::mamba_error(
                    "Could find the filename of the module handle. (GetModuleFileNameW failed)",
                    mamba_error_code::internal_failure
                );
            }
            if (size < new_size)
            {
                break;
            }

            new_size *= 2;
            buffer.resize(new_size);
        }
        buffer.resize(size);
        return fs::absolute(buffer);
    }
#endif

    namespace
    {
        // Heavily inspired by https://github.com/gpakosz/whereami/
        // check their source to add support for other OS
        fs::u8path compute_self_exe_path()
        {
#ifdef _WIN32
            HMODULE hModule = NULL;  // references file used to create the calling process
            return get_hmodule_path(hModule);
#elif defined(__APPLE__)
            uint32_t size = PATH_MAX;
            std::vector<char> buffer(size);
            if (_NSGetExecutablePath(buffer.data(), &size) == -1)
            {
                buffer.reserve(size);
                if (!_NSGetExecutablePath(buffer.data(), &size))
                {
                    throw std::runtime_error("Couldn't find location the micromamba executable!");
                }
            }
            return fs::absolute(buffer.data());
#else
#if defined(__sun)
            return fs::read_symlink("/proc/self/path/a.out");
#else
            return fs::read_symlink("/proc/self/exe");
#endif
#endif
        }

    }  // namespace

    fs::u8path get_self_exe_path()
    {
        // Computed once and cached: on Linux, ``/proc/self/exe`` resolves to
        // ``<path> (deleted)`` once the running executable has been replaced on disk,
        // e.g. when a transaction upgrades or downgrades mamba itself.
        // Anything relying on this path later in the process (such as the activation
        // wrapper of post-link scripts) would then be broken.
        static const fs::u8path self_exe_path = compute_self_exe_path();
        return self_exe_path;
    }

    namespace
    {
        // Resolve the executable path when the library is loaded, i.e. before any
        // transaction had a chance to replace the running executable.
        [[maybe_unused]] const bool self_exe_path_cached = []
        {
            try
            {
                get_self_exe_path();
            }
            catch (...)
            {
                // Will be retried (and reported) at the first explicit call.
            }
            return true;
        }();
    }

    fs::u8path get_libmamba_path()
    {
#ifdef _WIN32
        HMODULE hModule = NULL;
        BOOL ret_code = GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            (LPCWSTR) get_libmamba_path,
            &hModule
        );
        if (!ret_code)
        {
            throw mamba::mamba_error(
                "Could find libmamba's module handle. (GetModuleHandleExW failed)",
                mamba_error_code::internal_failure
            );
        }
        return get_hmodule_path(hModule);
#else
        fs::u8path libmamba_path;
        Dl_info dl_info;
        if (!dladdr(reinterpret_cast<void*>(get_libmamba_path), &dl_info))
        {
            throw mamba_error(
                "Could not find libmamba's path. (dladdr failed)",
                mamba_error_code::internal_failure
            );
        }
        libmamba_path = dl_info.dli_fname;
        return libmamba_path;
#endif
    }

    bool is_admin()
    {
#ifdef _WIN32
        return IsUserAnAdmin();
#else
        return geteuid() == 0 || getegid() == 0;
#endif
    }

#ifdef _WIN32
    namespace
    {
        // https://learn.microsoft.com/en-us/windows/win32/fileio/maximum-file-path-limitation
        constexpr std::string_view windows_long_paths_doc_url = "https://learn.microsoft.com/en-us/windows/win32/fileio/"
                                                                "maximum-file-path-limitation?tabs=registry"
                                                                "#enable-long-paths-in-windows-10-version-1607-and-later";

        constexpr auto file_system_registry_path = L"SYSTEM\\CurrentControlSet\\Control\\FileSystem";
        constexpr std::string_view file_system_registry_subkey = "SYSTEM\\CurrentControlSet\\Control\\FileSystem";
        constexpr auto long_path_windows_settings_namespace = L"http://schemas.microsoft.com/SMI/2016/WindowsSettings";

        struct LongPathsSupportInfo
        {
            bool os_supports = false;
            bool registry_enabled = false;
            bool manifest_long_path_aware = false;

            [[nodiscard]] auto is_enabled() const -> bool
            {
                return os_supports && registry_enabled && manifest_long_path_aware;
            }
        };

        auto windows_version_supports_long_paths() -> bool
        {
            // VerifyVersionInfoW is gated by the exe compatibility manifest and reports
            // Windows 8 (6.2) unless Windows 10 GUIDs are declared. longpath.manifest only
            // sets longPathAware. RtlGetVersion is not manifest-capped.
            HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
            if (ntdll == nullptr)
            {
                return false;
            }

            using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
            auto rtl_get_version = reinterpret_cast<RtlGetVersionFn>(
                ::GetProcAddress(ntdll, "RtlGetVersion")
            );
            if (rtl_get_version == nullptr)
            {
                return false;
            }

            OSVERSIONINFOW version_info = {};
            version_info.dwOSVersionInfoSize = sizeof(version_info);
            if (rtl_get_version(&version_info) != 0)
            {
                return false;
            }

            // Windows 10 version 1607 (Anniversary Update) is build 14393.
            return version_info.dwMajorVersion > 10
                   || (version_info.dwMajorVersion == 10 && version_info.dwBuildNumber >= 14393);
        }

        auto read_long_paths_registry_enabled() -> bool
        {
            HKEY key = nullptr;
            const LSTATUS open_status = RegOpenKeyExW(
                HKEY_LOCAL_MACHINE,
                file_system_registry_path,
                0,
                KEY_QUERY_VALUE,
                &key
            );
            if (open_status == ERROR_FILE_NOT_FOUND)
            {
                return false;
            }
            if (open_status != ERROR_SUCCESS)
            {
                throw mamba_error(
                    fmt::format(
                        "Failed to open registry key '{}': {}",
                        file_system_registry_subkey,
                        open_status
                    ),
                    mamba_error_code::internal_failure
                );
            }

            DWORD value = 0;
            DWORD value_size = sizeof(value);
            DWORD type = 0;
            const LSTATUS query_status = RegQueryValueExW(
                key,
                L"LongPathsEnabled",
                nullptr,
                &type,
                reinterpret_cast<LPBYTE>(&value),
                &value_size
            );
            RegCloseKey(key);

            if (query_status == ERROR_FILE_NOT_FOUND)
            {
                return false;
            }
            if (query_status != ERROR_SUCCESS)
            {
                throw mamba_error(
                    fmt::format("Failed to read LongPathsEnabled registry value: {}", query_status),
                    mamba_error_code::internal_failure
                );
            }
            return value == 1;
        }

        auto read_long_path_aware_manifest() -> bool
        {
            // https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-queryactctxsettingsw
            wchar_t buffer[16] = {};
            SIZE_T written = 0;
            if (::QueryActCtxSettingsW(
                    0,
                    nullptr,
                    long_path_windows_settings_namespace,
                    L"longPathAware",
                    buffer,
                    std::size(buffer),
                    &written
                ))
            {
                return wcscmp(buffer, L"true") == 0;
            }

            const DWORD error = ::GetLastError();
            if (error != ERROR_INSUFFICIENT_BUFFER || written == 0)
            {
                return false;
            }

            std::wstring large_buffer(written, L'\0');
            if (!::QueryActCtxSettingsW(
                    0,
                    nullptr,
                    long_path_windows_settings_namespace,
                    L"longPathAware",
                    large_buffer.data(),
                    large_buffer.size(),
                    &written
                ))
            {
                return false;
            }

            if (written > 0 && large_buffer[written - 1] == L'\0')
            {
                large_buffer.resize(written - 1);
            }
            return large_buffer == L"true";
        }

        auto query_long_paths_support() -> LongPathsSupportInfo
        {
            return LongPathsSupportInfo{
                .os_supports = windows_version_supports_long_paths(),
                .registry_enabled = read_long_paths_registry_enabled(),
                .manifest_long_path_aware = read_long_path_aware_manifest(),
            };
        }

        auto make_long_paths_support_diagnostic(const LongPathsSupportInfo& info) -> std::string
        {
            if (info.is_enabled())
            {
                return {};
            }

            std::vector<std::string> messages;
            if (!info.os_supports)
            {
                messages.push_back(
                    fmt::format(
                        "Windows long path support requires Windows 10 version 1607 (build 14393) or newer. "
                        "See {}",
                        windows_long_paths_doc_url
                    )
                );
            }
            if (!info.registry_enabled)
            {
                messages.push_back(
                    fmt::format(
                        "Windows long path support is disabled at the OS level "
                        "(LongPathsEnabled registry key). "
                        "Run 'micromamba shell enable_long_path_support' or follow Microsoft's guide: {}",
                        windows_long_paths_doc_url
                    )
                );
            }
            if (!info.manifest_long_path_aware)
            {
                messages.push_back(
                    fmt::format(
                        "This executable is not long-path aware (missing longPathAware in the "
                        "application manifest). Use an official micromamba build or embed "
                        "longpath.manifest in your application. See {}",
                        windows_long_paths_doc_url
                    )
                );
            }

            if (messages.empty())
            {
                return fmt::format(
                    "Windows long path support appears to be disabled. See {}",
                    windows_long_paths_doc_url
                );
            }

            return util::join("\n", messages);
        }

        auto is_path_length_related_error(const std::error_code& ec) -> bool
        {
            // ERROR_FILENAME_EXCEED_RANGE; see
            // https://learn.microsoft.com/en-us/windows/win32/debug/system-error-codes--0-499-
#ifndef ERROR_FILENAME_EXCEED_RANGE
#define ERROR_FILENAME_EXCEED_RANGE 206
#endif
            return ec.category() == std::system_category()
                   && ec.value() == ERROR_FILENAME_EXCEED_RANGE;
        }

        auto is_path_length_related_error(const std::exception& error) -> bool
        {
            const auto* fs_error = dynamic_cast<const fs::filesystem_error*>(&error);
            if (fs_error == nullptr)
            {
                return false;
            }
            return is_path_length_related_error(fs_error->code());
        }
    }

    auto are_long_paths_enabled() -> bool
    {
        return query_long_paths_support().is_enabled();
    }

    auto long_paths_support_diagnostic() -> std::string
    {
        return make_long_paths_support_diagnostic(query_long_paths_support());
    }

    void log_long_paths_support_hint_if_relevant(const std::exception& error)
    {
        if (!is_path_length_related_error(error))
        {
            return;
        }

        const auto hint = long_paths_support_diagnostic();
        if (!hint.empty())
        {
            LOG_WARNING << "This error may be caused by disabled Windows long path support. " << hint;
        }
    }

    bool run_as_admin(const std::string& exe, const std::string& args)
    {
        SHELLEXECUTEINFO excinfo;

        // I've tried for quite some time and could not get this to work at all
        // excinfo.lpFile="micromamba.exe";
        // excinfo.lpParameters="shell enable-long-paths-support";

        ZeroMemory(&excinfo, sizeof(SHELLEXECUTEINFO));
        excinfo.cbSize = sizeof(SHELLEXECUTEINFO);
        excinfo.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
        excinfo.lpVerb = "runas";
        excinfo.lpFile = exe.c_str();
        excinfo.lpParameters = args.c_str();
        excinfo.lpDirectory = NULL;
        excinfo.nShow = SW_HIDE;

        if (!ShellExecuteEx(&excinfo))
        {
            LOG_WARNING << "Could not start process as admin.";
            return false;
        }

        // Wait for the process to complete, then get its exit code
        DWORD ExitCode = 0;
        WaitForSingleObject(excinfo.hProcess, INFINITE);
        GetExitCodeProcess(excinfo.hProcess, &ExitCode);
        CloseHandle(excinfo.hProcess);
        if (ExitCode != 0)
        {
            LOG_WARNING << "Process exited with code != 0.";
            return false;
        }
        return true;
    }

    bool enable_long_paths_support(bool force, Palette palette)
    {
        // Needs to be set system-wide & can only be run as admin ...
        const auto status = query_long_paths_support();
        if (status.is_enabled())
        {
            const auto win_ver = util::windows_version();
            LOG_INFO << "Windows long-path support already enabled. (Windows version = "
                     << (win_ver ? win_ver.value() : "unknown") << ")";
            return true;
        }

        if (status.registry_enabled && !status.manifest_long_path_aware)
        {
            LOG_WARNING << make_long_paths_support_diagnostic(status);
            return false;
        }

        const auto win_ver = util::windows_version();
        LOG_DEBUG << fmt::format(
            "Windows version : {}",
            win_ver ? win_ver.value() : win_ver.error().message
        );

        static constexpr auto error_message_wrong_version = "Not setting long path registry key;"
                                                            "Windows version must be at least 10 with the fall 2016 \"Anniversary update\" or newer.";

        if (!status.os_supports)
        {
            LOG_WARNING << "Windows version found:" << (win_ver ? win_ver.value() : "unknown")
                        << " - " << error_message_wrong_version;
            return false;
        }

        if (!status.registry_enabled)
        {
            LOG_INFO << "No LongPathsEnabled key detected. (Windows version = "
                     << (win_ver ? win_ver.value() : "unknown") << ")";
        }

        if (force || is_admin())
        {
            winreg::RegKey key_for_write(HKEY_LOCAL_MACHINE, file_system_registry_path);
            key_for_write.SetDwordValue(L"LongPathsEnabled", 1);
        }
        else
        {
            if (Console::prompt("Enter admin mode to enable long paths support?", 'n'))
            {
                if (!run_as_admin(
                        "reg.exe",
                        fmt::format(
                            "ADD HKEY_LOCAL_MACHINE\\{} /v LongPathsEnabled /d 1 /t REG_DWORD /f",
                            file_system_registry_subkey
                        )
                    ))
                {
                    return false;
                }
            }
            else
            {
                LOG_WARNING << "Did not enable long paths support.";
                return false;
            }
        }

        if (read_long_paths_registry_enabled())
        {
            auto out = Console::stream();
            fmt::print(out, "{}", fmt::styled("Windows long-path support enabled.", palette.success));
            return true;
        }
        LOG_WARNING << "Changing registry value did not succeed.";
        return false;
    }

    DWORD getppid()
    {
        HANDLE hSnapshot;
        PROCESSENTRY32 pe32;
        DWORD ppid = 0, pid = GetCurrentProcessId();

        hSnapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        __try
        {
            if (hSnapshot == INVALID_HANDLE_VALUE)
            {
                __leave;
            }

            ZeroMemory(&pe32, sizeof(pe32));
            pe32.dwSize = sizeof(pe32);
            if (!Process32First(hSnapshot, &pe32))
            {
                __leave;
            }

            do
            {
                if (pe32.th32ProcessID == pid)
                {
                    ppid = pe32.th32ParentProcessID;
                    break;
                }
            } while (Process32Next(hSnapshot, &pe32));
        }
        __finally
        {
            if (hSnapshot != INVALID_HANDLE_VALUE)
            {
                CloseHandle(hSnapshot);
            }
        }
        return ppid;
    }

    std::string get_process_name_by_pid(DWORD processId)
    {
        std::string ret;
        HANDLE handle = OpenProcess(
            PROCESS_QUERY_LIMITED_INFORMATION,
            FALSE,
            processId /* This is the PID, you can find one from windows task manager */
        );
        if (handle)
        {
            DWORD buffSize = 1024;
            CHAR buffer[1024];
            if (QueryFullProcessImageNameA(handle, 0, buffer, &buffSize))
            {
                ret = buffer;
            }
            else
            {
                printf("Error GetModuleBaseNameA : %lu", GetLastError());
            }
            CloseHandle(handle);
        }
        else
        {
            printf("Error OpenProcess : %lu", GetLastError());
        }
        return ret;
    }
#elif defined(__APPLE__)
    std::string get_process_name_by_pid(const int pid)
    {
        std::string ret;
        char name[1024];
        proc_name(pid, name, sizeof(name));
        ret = name;

        return ret;
    }
#elif defined(__linux__)
    std::string get_process_name_by_pid(const int pid)
    {
        std::ifstream f(util::concat("/proc/", std::to_string(pid), "/status"));
        if (f.good())
        {
            std::string l;
            std::getline(f, l);
            return l;
        }
        return "";
    }
#endif

#ifdef _WIN32
    namespace
    {
        static std::atomic<int> init_console_cp(0);
        static std::atomic<int> init_console_output_cp(0);
        static std::atomic<bool> init_console_initialized(false);
    }
#endif

    // init console to make sure UTF8 is properly activated
    void init_console()
    {
#ifdef _WIN32
        init_console_cp = GetConsoleCP();
        init_console_output_cp = GetConsoleOutputCP();
        init_console_initialized = true;

        SetConsoleCP(CP_UTF8);
        SetConsoleOutputCP(CP_UTF8);
        // Enable buffering to prevent VS from chopping up UTF-8 byte sequences
        setvbuf(stdout, nullptr, _IOFBF, 1000);
#else
        static constexpr const char* utf8_locales[] = {
            "C.UTF-8",
            "POSIX.UTF-8",
            "en_US.UTF-8",
        };

        for (const char* utf8_locale : utf8_locales)
        {
            if (::setlocale(LC_ALL, utf8_locale))
            {
                ::setenv("LC_ALL", utf8_locale, true);
                break;
            }
        }
#endif
    }

    void reset_console()
    {
#ifdef _WIN32
        if (init_console_initialized)
        {
            SetConsoleCP(init_console_cp);
            SetConsoleOutputCP(init_console_output_cp);
        }
#endif
    }

    /* From https://github.com/ikalnytskyi/termcolor
     *
     * copyright: (c) 2013 by Ihor Kalnytskyi.
     * license: BSD
     * */
    bool is_atty(const std::ostream& stream)
    {
        FILE* const std_stream = [](const std::ostream& lstream) -> FILE*
        {
            if (&lstream == &std::cout)
            {
                return stdout;
            }
            else if ((&lstream == &std::cerr) || (&lstream == &std::clog))
            {
                return stderr;
            }
            else
            {
                return nullptr;
            }
        }(stream);

        // Unfortunately, fileno() ends with segmentation fault
        // if invalid file descriptor is passed. So we need to
        // handle this case gracefully and assume it's not a tty
        // if standard stream is not detected, and 0 is returned.
        if (!std_stream)
        {
            return false;
        }

#ifdef _WIN32
        return ::_isatty(_fileno(std_stream));
#else
        return ::isatty(fileno(std_stream));
#endif
    }

    ConsoleFeatures get_console_features()
    {
        ConsoleFeatures features;
#ifndef _WIN32
        features.virtual_terminal_processing = true;
        features.true_colors = true;
#else
        DWORD console_mode;
        bool res = GetConsoleMode(GetStdHandle(STD_OUTPUT_HANDLE), &console_mode);
        features.virtual_terminal_processing = res
                                               && console_mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING;
        features.true_colors = false;

        if (auto version = util::windows_version())
        {
            auto split_out = util::split(version.value(), '.');
            if (split_out.size() >= 3 && std::stoull(split_out[0]) >= 10
                && std::stoull(split_out[2]) >= 15063)
            {
                features.true_colors = true;
            }
        }
#endif
        return features;
    }

    int get_console_width()
    {
#ifndef _WIN32
        struct winsize w;
        ioctl(0, TIOCGWINSZ, &w);
        return w.ws_col;
#else

        CONSOLE_SCREEN_BUFFER_INFO coninfo;
        auto res [[maybe_unused]] = GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &coninfo);
        return coninfo.dwSize.X;
#endif
    }

    int get_console_height()
    {
#ifndef _WIN32
        struct winsize w;
        ioctl(0, TIOCGWINSZ, &w);
        return w.ws_row;
#else

        CONSOLE_SCREEN_BUFFER_INFO coninfo;
        auto res [[maybe_unused]] = GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &coninfo);
        return coninfo.srWindow.Bottom - coninfo.srWindow.Top + 1;
#endif
    }

    void codesign([[maybe_unused]] const fs::u8path& path, [[maybe_unused]] bool verbose)
    {
#if defined(__APPLE__)
        // Do not use `reproc` here. It forks and then `fcntl`/closes every FD up to
        // `RLIMIT_NOFILE`; on GitHub Actions that limit is huge, the child aborts,
        // and the parent sees `EINVAL`. `conda` and `rattler` just `posix_spawn` `codesign`
        // with the inherited environment.

        // Ad-hoc sign: `/usr/bin/codesign -s - -f <path>`
        const std::string path_str = path.string();
        char* argv[] = {
            const_cast<char*>("/usr/bin/codesign"),
            const_cast<char*>("-s"),
            const_cast<char*>("-"),
            const_cast<char*>("-f"),
            const_cast<char*>(path_str.c_str()),
            nullptr,
        };

        // File actions describe FD setup applied in the child before exec.
        posix_spawn_file_actions_t file_actions;
        int rc = posix_spawn_file_actions_init(&file_actions);
        if (rc != 0)
        {
            throw mamba_error(
                std::string("Could not initialize codesign spawn file actions: ") + std::strerror(rc),
                mamba_error_code::internal_failure
            );
        }

        // Quiet mode: redirect the child's `stdout` and `stderr` to `/dev/null`.
        int devnull = -1;
        if (!verbose)
        {
            devnull = ::open("/dev/null", O_RDWR | O_CLOEXEC);
            if (devnull >= 0)
            {
                rc = posix_spawn_file_actions_adddup2(&file_actions, devnull, STDOUT_FILENO);
                if (rc == 0)
                {
                    rc = posix_spawn_file_actions_adddup2(&file_actions, devnull, STDERR_FILENO);
                }
                if (rc != 0)
                {
                    posix_spawn_file_actions_destroy(&file_actions);
                    ::close(devnull);
                    throw mamba_error(
                        std::string("Could not redirect codesign stdout/stderr: ") + std::strerror(rc),
                        mamba_error_code::internal_failure
                    );
                }
            }
        }

        // Spawn `codesign` with the inherited environment, then drop parent-side FDs.
        pid_t pid = 0;
        rc = posix_spawn(&pid, argv[0], &file_actions, nullptr, argv, ::environ);
        posix_spawn_file_actions_destroy(&file_actions);
        if (devnull >= 0)
        {
            ::close(devnull);
        }
        if (rc != 0)
        {
            throw mamba_error(
                std::string("Could not spawn /usr/bin/codesign: ") + std::strerror(rc),
                mamba_error_code::internal_failure
            );
        }

        // Block until `codesign` exits and report a non-zero exit or signal.
        int wstatus = 0;
        if (waitpid(pid, &wstatus, 0) < 0)
        {
            throw mamba_error(
                std::string("Could not wait for codesign process: ") + std::strerror(errno),
                mamba_error_code::internal_failure
            );
        }
        if (WIFEXITED(wstatus))
        {
            const int exit_status = WEXITSTATUS(wstatus);
            if (exit_status != 0)
            {
                throw mamba_error(
                    std::string("codesign failed with exit status ") + std::to_string(exit_status),
                    mamba_error_code::internal_failure
                );
            }
        }
        else if (WIFSIGNALED(wstatus))
        {
            throw mamba_error(
                std::string("codesign terminated by signal ") + std::to_string(WTERMSIG(wstatus)),
                mamba_error_code::internal_failure
            );
        }
        else
        {
            throw mamba_error(
                "codesign ended with unexpected wait status",
                mamba_error_code::internal_failure
            );
        }
#endif
    }
}
