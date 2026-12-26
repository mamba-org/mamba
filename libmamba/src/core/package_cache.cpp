// Copyright (c) 2019, QuantStack and Mamba Contributors
//
// Distributed under the terms of the BSD 3-Clause License.
//
// The full license is in the file LICENSE, distributed with this software.

#include <fstream>
#include <mutex>
#include <ranges>
#include <sstream>
#include <unordered_map>

#include <fmt/ranges.h>
#include <nlohmann/json.hpp>

#include "mamba/core/context.hpp"
#include "mamba/core/output.hpp"
#include "mamba/core/package_cache.hpp"
#include "mamba/core/package_handling.hpp"
#include "mamba/core/util.hpp"
#include "mamba/specs/archive.hpp"
#include "mamba/specs/conda_url.hpp"
#include "mamba/util/string.hpp"
#include "mamba/validation/tools.hpp"

namespace mamba
{
    auto package_cache_folder_relative_path(const specs::PackageInfo& s) -> fs::u8path
    {
        // Lambda to normalize URL paths for filesystem use:
        // 1. Replace "://" with "/" (scheme separator)
        // 2. Replace remaining ":" and "\" with "_" (but keep "/" as "/")
        auto normalize_url_path = [](std::string& path)
        {
            util::replace_all(path, "://", "/");
            std::ranges::replace_if(path, [](char c) { return c == ':' || c == '\\'; }, '_');
        };

        // Prefer package_url if available, as it contains the full URL path
        if (!s.package_url.empty())
        {
            LOG_TRACE << "Using package_url to infer cache folder path";

            // Remove secrets from package_url before processing to ensure consistent cache paths
            std::string dir_path = remove_secrets_and_login_credentials(s.package_url);

            // Remove filename from the end (everything after the last '/')
            if (!s.filename.empty() && dir_path.ends_with(s.filename))
            {
                dir_path = dir_path.substr(0, dir_path.size() - s.filename.size());
            }
            else
            {
                // Try to find the last '/' and remove everything after it
                auto [directory_opt, filename_part] = util::rsplit_once(dir_path, '/');
                if (directory_opt.has_value())
                {
                    dir_path = std::string(directory_opt.value());
                }
                // If no '/' found, dir_path remains as the full URL (edge case)
            }

            // Remove trailing slash if present
            dir_path = util::rstrip(dir_path, '/');

            // Normalize the URL path
            normalize_url_path(dir_path);

            const auto result = fs::u8path(dir_path);
            LOG_TRACE << "Final package cache folder path from package_url: '" << result.string()
                      << "'";
            return result;
        }

        // Fallback to old behavior using channel and platform
        LOG_TRACE << "package_url is empty, falling back to channel/platform-based path";

        const auto platform = s.platform.empty() ? std::string("noarch") : s.platform;
        std::string channel = s.channel.empty() ? "no_channel" : s.channel;

        // Strip trailing subdir so "https://x/conda-forge/noarch" and "conda-forge/linux-64"
        // produce the same base path as "https://x/conda-forge" and "conda-forge"
        if (!platform.empty())
        {
            const std::string suffix = "/" + platform;
            if (channel.ends_with(suffix))
            {
                channel.resize(channel.size() - suffix.size());
            }
        }

        // Normalize the channel URL using the same normalization logic
        normalize_url_path(channel);

        const auto result = fs::u8path(channel) / platform;
        LOG_TRACE << "Final package cache folder path from channel/platform: '" << result.string()
                  << "'";

        return result;
    }

    PackageCacheData::PackageCacheData(const fs::u8path& path)
        : m_path(path)
    {
    }

    bool PackageCacheData::create_directory()
    {
        try
        {
            LOG_DEBUG << "Attempt to create package cache directory '" << m_path.string() << "'";
            bool sudo_safe = path::starts_with_home(m_path);
            path::touch(
                m_path / PACKAGE_CACHE_MAGIC_FILE,
                /*mkdir*/ true,
                sudo_safe
            );
            return true;
        }
        catch (...)
        {
            LOG_DEBUG << "Package cache directory is not writable '" << m_path.string() << "'";
            return false;
        }
    }

    void PackageCacheData::set_writable(Writable writable)
    {
        m_writable = writable;
    }

    auto PackageCacheData::is_writable() -> Writable
    {
        if (m_writable == Writable::UNKNOWN)
        {
            check_writable();
        }

        return m_writable;
    }

    fs::u8path PackageCacheData::path() const
    {
        return m_path;
    }

    void PackageCacheData::clear_query_cache(const specs::PackageInfo& s)
    {
        m_valid_tarballs.erase(s.long_str());
        m_valid_extracted_dir.erase(s.long_str());
    }

    void PackageCacheData::remove_extracted_package(const specs::PackageInfo& s)
    {
        const auto folder = package_cache_folder_relative_path(s);
        const fs::u8path pkg_name = specs::strip_archive_extension(s.filename);
        fs::remove_all(m_path / folder / pkg_name);
        fs::remove_all(m_path / pkg_name);
        clear_query_cache(s);
    }

    void PackageCacheData::check_writable()
    {
        fs::u8path magic_file = m_path / PACKAGE_CACHE_MAGIC_FILE;
        LOG_DEBUG << "Checking if '" << m_path.string() << "' is writable";

        std::error_code ec;
        if (fs::exists(m_path, ec))
        {
            if (fs::is_regular_file(magic_file))
            {
                LOG_TRACE << "'" << magic_file.string() << "' exists, checking if writable";
                if (path::is_writable(magic_file))
                {
                    m_writable = Writable::WRITABLE;
                    LOG_DEBUG << "'" << m_path.string() << "' writable";
                    return;
                }
                else
                {
                    m_writable = Writable::NOT_WRITABLE;
                    LOG_DEBUG << "'" << m_path.string() << "' not writable";
                    return;
                }
            }
        }
        else
        {
            LOG_TRACE << "Cache path does not exists or is not writable";
        }

        try
        {
            path::touch(magic_file, true);
            m_writable = Writable::WRITABLE;
            LOG_DEBUG << "'" << m_path.string() << "' writable";
        }
        catch (const fs::filesystem_error&)
        {
            m_writable = Writable::NOT_WRITABLE;
            LOG_DEBUG << "'" << m_path.string() << "' not writable";
        }
    }

    bool
    PackageCacheData::has_valid_tarball(const specs::PackageInfo& s, const ValidationParams& params)
    {
        const std::string pkg = s.long_str();
        if (m_valid_tarballs.find(pkg) != m_valid_tarballs.end())
        {
            return m_valid_tarballs[pkg];
        }

        assert(!s.filename.empty());
        const auto pkg_name = specs::strip_archive_extension(s.filename);
        const auto folder = package_cache_folder_relative_path(s);

        auto validate_tarball = [&](const fs::u8path& tarball_path)
        {
            if (!fs::exists(tarball_path))
            {
                return false;
            }

            // validate that this tarball has the right size and MD5 sum
            // we handle the case where s.size == 0 (explicit packages) or md5 is unknown
            bool valid = s.size == 0 || validation::file_size(tarball_path, s.size);
            if (!s.md5.empty())
            {
                valid = valid && (validation::md5sum(tarball_path) == s.md5);
            }
            else if (!s.sha256.empty())
            {
                valid = valid && (validation::sha256sum(tarball_path) == s.sha256);
            }
            else
            {
                if (params.safety_checks == VerificationLevel::Warn)
                {
                    LOG_WARNING << "Could not validate package '" + tarball_path.string()
                                       + "': md5 and sha256 sum unknown.\n"
                                         "Set safety_checks to disabled to override this warning.";
                }
                else if (params.safety_checks == VerificationLevel::Enabled)
                {
                    // we cannot validate this archive, but we could also not validate a downloaded
                    // archive since we just don't know the sha256 or md5 sum
                    throw std::runtime_error(
                        "Could not validate package '" + tarball_path.string()
                        + "': md5 and sha256 sum unknown.\n"
                          "Set safety_checks to warn or disabled to override this error."
                    );
                }
            }

            if (valid)
            {
                LOG_TRACE << "Package tarball '" << tarball_path.string() << "' is valid";
            }
            else
            {
                std::stringstream msg;
                msg << "Package tarball '" << tarball_path.string() << "' is invalid.\n";
                if (s.size != 0)
                {
                    msg << "  - Expected size     : " << s.size << "\n"
                        << "  - Effective size    : " << fs::file_size(tarball_path) << "\n";
                }
                if (!s.md5.empty())
                {
                    msg << "  - Expected md5      : " << s.md5 << "\n"
                        << "  - Effective md5     : " << validation::md5sum(tarball_path) << "\n";
                }
                if (!s.sha256.empty())
                {
                    msg << "  - Expected sha256   : " << s.sha256 << "\n"
                        << "  - Effective sha256  : " << validation::sha256sum(tarball_path) << "\n";
                }
                msg << "Deleting '" << tarball_path.string() << "'";
                LOG_TRACE << msg.str();

                std::error_code ec;
                fs::remove(tarball_path, ec);

                if (ec)
                {
                    LOG_ERROR << "Failed to remove invalid tarball '" << tarball_path.string()
                              << "' (error_code: " << ec.message() << ")";
                }
                else
                {
                    LOG_TRACE << "Package tarball '" << tarball_path.string() << "' removed";
                }
            }
            return valid;
        };

        LOG_DEBUG << "Verify cache '" << m_path.string() << "' for package tarball '" << pkg_name
                  << "'";

        // Try hierarchical path
        fs::u8path tarball_path = m_path / folder / s.filename;
        bool valid = validate_tarball(tarball_path);

        // Fall back to flat path if hierarchical is missing or invalid
        if (!valid)
        {
            tarball_path = m_path / s.filename;
            valid = validate_tarball(tarball_path);
        }

        m_valid_tarballs[pkg] = valid;
        LOG_DEBUG << "'" << pkg_name << "' tarball cache is " << (valid ? "valid" : "invalid");
        return valid;
    }

    namespace
    {
        bool compare_cleaned_url(std::string_view url_str1, std::string_view url_str2)
        {
            using Credentials = specs::CondaURL::Credentials;

            auto url1 = specs::CondaURL::parse(url_str1);
            if (!url1)
            {
                return false;
            }
            auto url2 = specs::CondaURL::parse(url_str2);
            if (!url2)
            {
                return false;
            }
            url1->set_scheme("https");
            url2->set_scheme("https");
            return util::rstrip(url1->str(Credentials::Remove), '/')
                   == util::rstrip(url2->str(Credentials::Remove), '/');
        }
    }

    bool
    PackageCacheData::has_valid_extracted_dir(const specs::PackageInfo& s, const ValidationParams& params)
    {
        const std::string pkg = s.long_str();
        if (m_valid_extracted_dir.find(pkg) != m_valid_extracted_dir.end())
        {
            return m_valid_extracted_dir[pkg];
        }

        auto pkg_name = specs::strip_archive_extension(s.filename);
        const auto folder = package_cache_folder_relative_path(s);

        auto validate_extracted_dir = [&](const fs::u8path& extracted_dir) -> bool
        {
            if (!fs::exists(extracted_dir))
            {
                return false;
            }

            auto repodata_record_path = extracted_dir / "info" / "repodata_record.json";
            if (!fs::exists(repodata_record_path))
            {
                return false;
            }

            try
            {
                std::ifstream repodata_record_f(repodata_record_path.std_path());
                nlohmann::json repodata_record;
                repodata_record_f >> repodata_record;

                bool valid = true;

                // we can only validate if we have at least one data point of these three
                bool can_validate = (!s.md5.empty() && repodata_record.contains("md5"))
                                    || (!s.sha256.empty() && repodata_record.contains("sha256"));
                if (!can_validate)
                {
                    if (params.safety_checks == VerificationLevel::Warn)
                    {
                        LOG_WARNING
                            << "Could not validate package '" + repodata_record_path.string()
                                   + "': md5 and sha256 sum unknown.\n"
                                     "Set safety_checks to disabled to override this warning.";
                    }
                    else if (params.safety_checks == VerificationLevel::Enabled)
                    {
                        throw std::runtime_error(
                            "Could not validate package '" + repodata_record_path.string()
                            + "': md5 and sha256 sum unknown.\n"
                              "Set safety_checks to warn or disabled to override this error."
                        );
                    }
                }

                // Validate size
                if (s.size != 0)
                {
                    valid = repodata_record["size"].get<std::size_t>() == s.size;
                    if (!valid)
                    {
                        LOG_WARNING << "Extracted package cache '" << extracted_dir.string()
                                    << "' has invalid size";
                    }
                }

                // Validate checksum
                if (valid && !s.sha256.empty() && repodata_record.contains("sha256"))
                {
                    // TODO handle case if repodata_record __does not__ contain any value
                    if (s.sha256 != repodata_record["sha256"].get<std::string>())
                    {
                        valid = false;
                        LOG_WARNING << "Extracted package cache '" << extracted_dir.string()
                                    << "' has invalid SHA-256 checksum";
                    }
                    else if (s.size == 0)
                    {
                        // in case we have no s.size
                        // set valid true here
                        valid = true;
                    }
                }
                else if (valid && !s.md5.empty() && repodata_record.contains("md5"))
                {
                    // TODO handle case if repodata_record __does not__ contain any value
                    if (s.md5 != repodata_record["md5"].get<std::string>())
                    {
                        LOG_WARNING << "Extracted package cache '" << extracted_dir.string()
                                    << "' has invalid MD5 checksum";
                        valid = false;
                    }
                    else if (s.size == 0)
                    {
                        // for explicit env, we have no size, nor sha256 so we need to
                        // set valid true here
                        valid = true;

                        const auto repodata_url = repodata_record["url"].get<std::string>();
                        if (!repodata_url.empty())
                        {
                            if (!compare_cleaned_url(repodata_url, s.package_url))
                            {
                                LOG_WARNING << "Extracted package cache '" << extracted_dir.string()
                                            << "' has invalid url";
                                valid = false;
                            }
                        }
                        else
                        {
                            const auto pkg_channel = repodata_record["channel"].get<std::string>();
                            if (pkg_channel != s.channel)
                            {
                                LOG_WARNING << "Extracted package cache '" << extracted_dir.string()
                                            << "' has invalid channel";
                                valid = false;
                            }
                        }
                    }
                }
                else if (valid && s.size != 0)
                {
                    // cannot validate if we don't know either md5 or sha256
                    LOG_WARNING << "Extracted package cache '" << extracted_dir.string()
                                << "' has no checksum";
                    valid = false;
                }

                // Validate URL
                if (valid)
                {
                    if (!repodata_record["url"].get<std::string>().empty())
                    {
                        const auto pkg_url = repodata_record["url"].get<std::string>();
                        if (!compare_cleaned_url(pkg_url, s.package_url))
                        {
                            LOG_WARNING << "Extracted package cache '" << extracted_dir.string()
                                        << "' has invalid url";
                            valid = false;
                        }
                    }
                    else
                    {
                        const auto pkg_channel = repodata_record["channel"].get<std::string>();
                        if (pkg_channel != s.channel)
                        {
                            LOG_WARNING << "Extracted package cache '" << extracted_dir.string()
                                        << "' has invalid channel";
                            valid = false;
                        }
                    }
                }

                if (valid)
                {
                    valid = validate(extracted_dir, params);
                }
                return valid;
            }
            catch (const nlohmann::json::exception& e)
            {
                LOG_WARNING << "Extracted package cache '" << extracted_dir.string()
                            << "' has invalid 'repodata_record.json' file: " << e.what();
            }
            catch (const std::runtime_error& re)
            {
                LOG_WARNING << "Extracted package cache '" << extracted_dir.string()
                            << " couldn't be validated due to runtime error: " << re.what();
            }
            catch (const std::exception& ex)
            {
                LOG_WARNING << "Extracted package cache '" << extracted_dir.string()
                            << " couldn't be validated due to error: " << ex.what();
            }
            return false;
        };

        LOG_DEBUG << "Verify cache '" << m_path.string() << "' for package extracted directory '"
                  << pkg_name << "'";

        // Try hierarchical path
        fs::u8path extracted_dir = m_path / folder / pkg_name;
        bool valid = validate_extracted_dir(extracted_dir);

        // Fall back to flat path
        if (!valid)
        {
            extracted_dir = m_path / pkg_name;
            valid = validate_extracted_dir(extracted_dir);
        }

        m_valid_extracted_dir[pkg] = valid;
        LOG_DEBUG << "'" << pkg_name << "' extracted directory cache is "
                  << (valid ? "valid" : "invalid");

        return valid;
    }

    MultiPackageCache::MultiPackageCache(
        const std::vector<fs::u8path>& cache_paths,
        const ValidationParams& params
    )
        : m_params(params)
    {
        m_caches.reserve(cache_paths.size());
        for (auto& c : cache_paths)
        {
            m_caches.emplace_back(c);
        }
        // Ensure root cache directories exist before any operations
        for (auto& cache : m_caches)
        {
            cache.create_directory();
        }
    }

    PackageCacheData& MultiPackageCache::first_writable_cache(bool create)
    {
        for (auto& pc : m_caches)
        {
            auto status = pc.is_writable();
            if (status == Writable::WRITABLE)
            {
                return pc;
            }
            else if (create && (status == Writable::DIR_DOES_NOT_EXIST))
            {
                bool created = pc.create_directory();
                if (created)
                {
                    pc.set_writable(Writable::WRITABLE);
                    return pc;
                }
            }
        }
        // TODO better error class?!
        throw std::runtime_error("Did not find a writable package cache directory!");
    }

    std::vector<PackageCacheData*> MultiPackageCache::writable_caches()
    {
        std::vector<PackageCacheData*> res;
        for (auto& pc : m_caches)
        {
            auto status = pc.is_writable();
            if (status == Writable::WRITABLE)
            {
                res.push_back(&pc);
            }
        }
        return res;
    }

    fs::u8path MultiPackageCache::first_writable_path()
    {
        for (auto& pc : m_caches)
        {
            if (pc.is_writable() == Writable::WRITABLE)
            {
                return pc.path();
            }
        }

        return fs::u8path();
    }

    fs::u8path MultiPackageCache::get_tarball_path(const specs::PackageInfo& s, bool return_empty)
    {
        const std::string pkg(s.long_str());
        const auto cache_iter(m_cached_tarballs.find(pkg));
        if (cache_iter != m_cached_tarballs.end())
        {
            return cache_iter->second;
        }

        const auto folder = package_cache_folder_relative_path(s);
        for (PackageCacheData& c : m_caches)
        {
            if (c.has_valid_tarball(s, m_params))
            {
                fs::u8path path = c.path() / folder;
                if (!fs::exists(path / s.filename))
                {
                    path = c.path();
                }
                m_cached_tarballs[pkg] = path;
                return path;
            }
        }

        if (return_empty)
        {
            return fs::u8path();
        }
        else
        {
            const auto message = fmt::format(
                "Package cache error: Cannot find tarball cache for '{}' (evaluated cache dirs: tarballs {}, local {})",
                s.filename,
                m_cached_tarballs,
                m_caches
                    | std::views::transform([](const auto& pkg_cache_data)
                                            { return pkg_cache_data.path(); })
            );
            LOG_ERROR << message;
            throw mamba_error{ message, mamba_error_code::internal_failure };
        }
    }

    fs::u8path
    MultiPackageCache::get_extracted_dir_path(const specs::PackageInfo& s, bool return_empty)
    {
        const std::string pkg(s.long_str());
        const auto cache_iter(m_cached_extracted_dirs.find(pkg));
        if (cache_iter != m_cached_extracted_dirs.end())
        {
            return cache_iter->second;
        }

        const auto folder = package_cache_folder_relative_path(s);
        for (auto& c : m_caches)
        {
            if (c.has_valid_extracted_dir(s, m_params))
            {
                fs::u8path path = c.path() / folder;
                // Checking the existence of "repodata_record.json" is more robust
                if (!fs::exists(path / s.str() / "info" / "repodata_record.json"))
                {
                    path = c.path();
                }
                m_cached_extracted_dirs[pkg] = path;
                return path;
            }
        }

        if (return_empty)
        {
            return fs::u8path();
        }
        else
        {
            const auto message = fmt::format(
                "Package cache error: Cannot find a valid extracted directory cache for '{}' (evaluated cache dirs: extraction {}, local {})",
                s.filename,
                m_cached_extracted_dirs,
                m_caches
                    | std::views::transform([](const auto& pkg_cache_data)
                                            { return pkg_cache_data.path(); })
            );
            LOG_ERROR << message;
            throw mamba_error{ message, mamba_error_code::internal_failure };
        }
    }

    std::vector<fs::u8path> MultiPackageCache::paths() const
    {
        std::vector<fs::u8path> paths;
        for (auto& c : m_caches)
        {
            paths.push_back(c.path());
        }

        return paths;
    }

    void MultiPackageCache::clear_query_cache(const specs::PackageInfo& s)
    {
        // Packages are extracted concurrently, and each extraction clears its entries
        // FIXME: member data are only protected via this function
        static std::mutex clear_mutex;
        std::lock_guard lock{ clear_mutex };

        const std::string pkg = s.long_str();
        m_cached_tarballs.erase(pkg);
        m_cached_extracted_dirs.erase(pkg);
        for (auto& c : m_caches)
        {
            c.clear_query_cache(s);
        }
    }

    void MultiPackageCache::remove_extracted_package(const specs::PackageInfo& s)
    {
        for (auto& c : m_caches)
        {
            c.remove_extracted_package(s);
        }
        const std::string pkg = s.long_str();
        m_cached_tarballs.erase(pkg);
        m_cached_extracted_dirs.erase(pkg);
    }
}  // namespace mamba
