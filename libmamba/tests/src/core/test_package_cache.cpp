// Copyright (c) 2026, QuantStack and Mamba Contributors
//
// Distributed under the terms of the BSD 3-Clause License.
//
// The full license is in the file LICENSE, distributed with this software.

#include <fstream>
#include <latch>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_all.hpp>
#include <nlohmann/json.hpp>

#include "mamba/core/context.hpp"
#include "mamba/core/package_cache.hpp"
#include "mamba/core/util.hpp"
#include "mamba/fs/filesystem.hpp"

#include "mambatests.hpp"

namespace mamba
{
    TEST_CASE("PackageCache")
    {
        auto& ctx = mambatests::context();
        // Disable safety checks for these tests because our manual setup is minimal
        // and doesn't contain 'paths.json', which would cause 'validate()' to fail.
        auto params = ctx.validation_params;
        params.safety_checks = VerificationLevel::Disabled;

        TemporaryDirectory temp_dir;
        fs::u8path pkgs_dir = temp_dir.path() / "pkgs";
        fs::create_directories(pkgs_dir);

        specs::PackageInfo pkg_info;
        pkg_info.name = "test-pkg";
        pkg_info.version = "1.0.0";
        pkg_info.build_string = "h123456_0";
        pkg_info.filename = "test-pkg-1.0.0-h123456_0.tar.bz2";
        pkg_info.channel = "conda-forge";
        pkg_info.platform = "noarch";
        pkg_info.package_url = "https://conda.anaconda.org/conda-forge/noarch/test-pkg-1.0.0-h123456_0.tar.bz2";
        pkg_info.size = 100;
        pkg_info.md5 = "d41d8cd98f00b204e9800998ecf8427e";  // md5 of empty string

        auto write_repodata_record = [](const fs::u8path& path, const specs::PackageInfo& s)
        {
            fs::create_directories(path.parent_path());
            nlohmann::json j;
            j["name"] = s.name;
            j["version"] = s.version;
            j["build"] = s.build_string;
            j["build_number"] = 0;
            j["size"] = s.size;
            j["md5"] = s.md5;
            j["url"] = s.package_url;
            j["channel"] = s.channel;
            std::ofstream f(path.std_path());
            f << j.dump();
        };

        auto write_empty_file = [](const fs::u8path& path)
        {
            fs::create_directories(path.parent_path());
            std::ofstream f(path.std_path());
        };

        const auto rel_path = package_cache_folder_relative_path(pkg_info);
        const fs::u8path hierarchical_dir = pkgs_dir / rel_path / "test-pkg-1.0.0-h123456_0";
        const fs::u8path flat_dir = pkgs_dir / "test-pkg-1.0.0-h123456_0";

        SECTION("Find package in flat cache")
        {
            write_repodata_record(flat_dir / "info" / "repodata_record.json", pkg_info);

            MultiPackageCache cache({ pkgs_dir }, params);
            REQUIRE(cache.get_extracted_dir_path(pkg_info) == pkgs_dir);
        }

        SECTION("Find package in hierarchical cache")
        {
            write_repodata_record(hierarchical_dir / "info" / "repodata_record.json", pkg_info);

            MultiPackageCache cache({ pkgs_dir }, params);
            REQUIRE(cache.get_extracted_dir_path(pkg_info) == pkgs_dir / rel_path);
        }

        SECTION("Prefer hierarchical cache if both exist")
        {
            write_repodata_record(flat_dir / "info" / "repodata_record.json", pkg_info);
            write_repodata_record(hierarchical_dir / "info" / "repodata_record.json", pkg_info);

            MultiPackageCache cache({ pkgs_dir }, params);
            REQUIRE(cache.get_extracted_dir_path(pkg_info) == pkgs_dir / rel_path);
        }

        SECTION("Fallback to flat if hierarchical is empty/invalid")
        {
            // Create the hierarchical directory but NO repodata_record.json inside it
            fs::create_directories(hierarchical_dir / "info");

            // Create valid flat cache
            write_repodata_record(flat_dir / "info" / "repodata_record.json", pkg_info);

            MultiPackageCache cache({ pkgs_dir }, params);
            // It must bypass the empty hierarchical dir and find the flat one
            REQUIRE(cache.get_extracted_dir_path(pkg_info) == pkgs_dir);
        }

        SECTION("Tarball: Find in flat cache")
        {
            write_empty_file(pkgs_dir / pkg_info.filename);

            MultiPackageCache cache({ pkgs_dir }, params);
            // We need to set size to 0 to bypass validation for empty file
            specs::PackageInfo pkg_no_val = pkg_info;
            pkg_no_val.size = 0;

            REQUIRE(cache.get_tarball_path(pkg_no_val) == pkgs_dir);
        }

        SECTION("Tarball: Find in hierarchical cache")
        {
            write_empty_file(pkgs_dir / rel_path / pkg_info.filename);

            MultiPackageCache cache({ pkgs_dir }, params);
            specs::PackageInfo pkg_no_val = pkg_info;
            pkg_no_val.size = 0;

            REQUIRE(cache.get_tarball_path(pkg_no_val) == pkgs_dir / rel_path);
        }

        SECTION("Tarball: Prefer hierarchical cache if both exist")
        {
            write_empty_file(pkgs_dir / rel_path / pkg_info.filename);
            write_empty_file(pkgs_dir / pkg_info.filename);

            MultiPackageCache cache({ pkgs_dir }, params);
            specs::PackageInfo pkg_no_val = pkg_info;
            pkg_no_val.size = 0;

            REQUIRE(cache.get_tarball_path(pkg_no_val) == pkgs_dir / rel_path);
        }

        SECTION("Tarball: Fallback to flat if hierarchical is missing")
        {
            // Create directory but no file inside it
            fs::create_directories(pkgs_dir / rel_path);

            write_empty_file(pkgs_dir / pkg_info.filename);

            MultiPackageCache cache({ pkgs_dir }, params);
            specs::PackageInfo pkg_no_val = pkg_info;
            pkg_no_val.size = 0;

            REQUIRE(cache.get_tarball_path(pkg_no_val) == pkgs_dir);
        }

        SECTION("Hierarchical cache under a long path")
        {
            // Needs OS-level long paths and a longPathAware manifest for this process;
            // otherwise create_directories may fail before cache logic is exercised.
            constexpr std::size_t min_pkgs_dir_path_length = 300;
            constexpr auto segment = "very_long_directory_name_segment";

            fs::u8path long_pkgs_dir = temp_dir.path();
            while ((long_pkgs_dir / segment / "pkgs").generic_string().size()
                   <= min_pkgs_dir_path_length)
            {
                long_pkgs_dir /= segment;
            }
            long_pkgs_dir /= "pkgs";
            fs::create_directories(long_pkgs_dir);

            const fs::u8path long_hierarchical_dir = long_pkgs_dir / rel_path
                                                     / "test-pkg-1.0.0-h123456_0";
            write_repodata_record(long_hierarchical_dir / "info" / "repodata_record.json", pkg_info);

            MultiPackageCache cache({ long_pkgs_dir }, params);
            REQUIRE(cache.get_extracted_dir_path(pkg_info) == long_pkgs_dir / rel_path);
        }

        SECTION("Stale negative cache is cleared and package is found")
        {
            MultiPackageCache cache({ pkgs_dir }, params);

            // Negative lookup is cached before the extracted directory exists
            REQUIRE(cache.get_extracted_dir_path(pkg_info).empty());

            write_repodata_record(hierarchical_dir / "info" / "repodata_record.json", pkg_info);

            // Without clearing the query cache, the negative result is reused
            REQUIRE(cache.get_extracted_dir_path(pkg_info).empty());

            cache.clear_query_cache(pkg_info);
            REQUIRE(cache.get_extracted_dir_path(pkg_info) == pkgs_dir / rel_path);
        }

        // Non-regression for https://github.com/mamba-org/mamba/issues/4322
        SECTION("Invalid extracted cache with missing paths.json file is rejected #4322")
        {
            auto warn_params = ctx.validation_params;
            warn_params.safety_checks = VerificationLevel::Warn;

            const fs::u8path extract_dir = flat_dir;
            fs::create_directories(extract_dir / "info");
            write_repodata_record(extract_dir / "info" / "repodata_record.json", pkg_info);

            nlohmann::json paths_json;
            paths_json["paths_version"] = 1;
            paths_json["paths"] = nlohmann::json::array(
                {
                    nlohmann::json{
                        { "_path", "etc/conda/test-files/missing-file.txt" },
                        { "path_type", "hardlink" },
                        { "size_in_bytes", 42 },
                    },
                }
            );
            {
                std::ofstream paths_out((extract_dir / "info" / "paths.json").std_path());
                paths_out << paths_json.dump();
            }

            MultiPackageCache cache({ pkgs_dir }, warn_params);
            REQUIRE(cache.get_extracted_dir_path(pkg_info).empty());
        }

        // Non-regression for https://github.com/mamba-org/mamba/issues/4331#issuecomment-4771693736
        SECTION("remove_extracted_package clears invalid hierarchical cache #4331")
        {
            auto warn_params = ctx.validation_params;
            warn_params.safety_checks = VerificationLevel::Warn;

            const fs::u8path invalid_hierarchical_dir = pkgs_dir / rel_path
                                                        / "test-pkg-1.0.0-h123456_0";
            fs::create_directories(invalid_hierarchical_dir / "info");
            write_repodata_record(invalid_hierarchical_dir / "info" / "repodata_record.json", pkg_info);

            nlohmann::json paths_json;
            paths_json["paths_version"] = 1;
            paths_json["paths"] = nlohmann::json::array(
                {
                    nlohmann::json{
                        { "_path", "etc/conda/test-files/missing-file.txt" },
                        { "path_type", "hardlink" },
                        { "size_in_bytes", 42 },
                    },
                }
            );
            {
                std::ofstream paths_out((invalid_hierarchical_dir / "info" / "paths.json").std_path());
                paths_out << paths_json.dump();
            }

            MultiPackageCache cache({ pkgs_dir }, warn_params);
            REQUIRE(cache.get_extracted_dir_path(pkg_info).empty());
            REQUIRE(fs::exists(invalid_hierarchical_dir));

            cache.remove_extracted_package(pkg_info);

            REQUIRE_FALSE(fs::exists(invalid_hierarchical_dir));
            REQUIRE(cache.get_extracted_dir_path(pkg_info).empty());
        }
    }

    // Packages are extracted concurrently, and each extraction clears its entries
    TEST_CASE("MultiPackageCache::clear_query_cache is safe to call concurrently", "[regression]")
    {
        constexpr std::size_t thread_count = 8;
        constexpr std::size_t packages_per_thread = 1000;

        TemporaryDirectory temp_dir;
        MultiPackageCache cache({ temp_dir.path() }, mambatests::context().validation_params);

        std::vector<specs::PackageInfo> packages;
        for (std::size_t i = 0; i < thread_count * packages_per_thread; ++i)
        {
            auto& pkg = packages.emplace_back("pkg" + std::to_string(i), "1.0", "0", i);
            pkg.filename = pkg.str() + ".conda";
            // Lookups are cached even if the package is not found
            REQUIRE(cache.get_tarball_path(pkg).empty());
            REQUIRE(cache.get_extracted_dir_path(pkg).empty());
        }

        std::latch start{ thread_count };
        std::vector<std::thread> threads;
        for (std::size_t t = 0; t < thread_count; ++t)
        {
            threads.emplace_back(
                [&, t]
                {
                    start.arrive_and_wait();
                    for (std::size_t i = t; i < packages.size(); i += thread_count)
                    {
                        cache.clear_query_cache(packages[i]);
                    }
                }
            );
        }
        for (auto& thread : threads)
        {
            thread.join();
        }

        // The cache is still usable
        for (const auto& pkg : packages)
        {
            REQUIRE(cache.get_tarball_path(pkg).empty());
        }
    }
}  // namespace mamba
