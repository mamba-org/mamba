// Copyright (c) 2019, QuantStack and Mamba Contributors
//
// Distributed under the terms of the BSD 3-Clause License.
//
// The full license is in the file LICENSE, distributed with this software.

#include <algorithm>
#include <iterator>
#include <ranges>
#include <string_view>

#include <fmt/format.h>
#include <solv/evr.h>
#include <solv/selection.h>
#include <solv/solver.h>

#include "mamba/core/channel_context.hpp"
#include "mamba/core/context.hpp"
#include "mamba/core/output.hpp"
#include "mamba/core/package_database_loader.hpp"
#include "mamba/core/prefix_data.hpp"
#include "mamba/core/subdir_index.hpp"
#include "mamba/core/virtual_packages.hpp"
#include "mamba/solver/libsolv/database.hpp"
#include "mamba/solver/libsolv/repo_info.hpp"
#include "mamba/util/build.hpp"
#include "mamba/util/string.hpp"

#include "solver/libsolv/helpers.hpp"

namespace mamba
{
    namespace
    {

        constexpr auto to_mamba(solver::libsolv::LogLevel level) -> log_level
        {
            switch (level)
            {
                case (solver::libsolv::LogLevel::Fatal):
                    return log_level::critical;
                case (solver::libsolv::LogLevel::Error):
                    return log_level::err;
                case (solver::libsolv::LogLevel::Warning):
                    return log_level::warn;
                case (solver::libsolv::LogLevel::Debug):
                    return log_level::debug;
            }

            // TODO(c++23): std::unreachable()
            assert(false);
            return log_level::off;
        }
    }

    void add_logger_to_database(solver::libsolv::Database& database)
    {
        database.set_logger(
            [](solver::libsolv::LogLevel level, std::string_view msg)
            {
                logging::log(
                    {
                        .message = std::string{ msg },
                        .level = to_mamba(level),
                        .source = log_source::libsolv,
                        // THINK: add a location? this line?
                    }
                );
            }
        );
    }

    auto load_subdir_in_database(
        const Context& ctx,
        solver::libsolv::Database& database,
        const SubdirIndexLoader& subdir
    ) -> expected_t<solver::libsolv::RepoInfo>
    {
        const auto expected_cache_origin = solver::libsolv::RepodataOrigin{
            /* .url= */ util::rsplit(subdir.metadata().url(), "/", 1).front(),
            /* .etag= */ subdir.metadata().etag(),
            /* .mod= */ subdir.metadata().last_modified(),
        };

        const auto add_pip = static_cast<solver::libsolv::PipAsPythonDependency>(
            ctx.add_pip_as_python_dependency
        );
        const auto json_parser = ctx.mamba_repodata_parsing
                                     ? solver::libsolv::RepodataParser::Mamba
                                     : solver::libsolv::RepodataParser::Libsolv;

        // Solv files are too slow on Windows. They also bypass `exclude_newer` filtering.
        if (!util::on_win && ctx.exclude_newer_params.exclude_newer.empty()
            && ctx.exclude_newer_params.exclude_newer_package.empty())
        {
            auto maybe_repo = subdir.valid_libsolv_cache_path().and_then(
                [&](fs::u8path&& solv_file)
                {
                    return database.add_repo_from_native_serialization(
                        solv_file,
                        expected_cache_origin,
                        subdir.channel_id(),
                        add_pip
                    );
                }
            );
            if (maybe_repo)
            {
                return maybe_repo;
            }
        }

        return subdir.valid_json_cache_path()
            .and_then(
                [&](fs::u8path&& repodata_json)
                {
                    using PackageTypes = solver::libsolv::PackageTypes;

                    LOG_INFO << "Trying to load repo from json file " << repodata_json;
                    return database.add_repo_from_repodata_json(
                        repodata_json,
                        util::rsplit(subdir.metadata().url(), "/", 1).front(),
                        subdir.channel_id(),
                        add_pip,
                        ctx.use_only_tar_bz2 ? PackageTypes::TarBz2Only
                                             : PackageTypes::CondaOrElseTarBz2,
                        json_parser
                    );
                }
            )
            .transform(
                [&](solver::libsolv::RepoInfo&& repo) -> solver::libsolv::RepoInfo
                {
                    if (!util::on_win)
                    {
                        auto result = database.native_serialize_repo(
                            repo,
                            subdir.writable_libsolv_cache_path(),
                            expected_cache_origin
                        );
                        if (!result)
                        {
                            LOG_WARNING << R"(Fail to write native serialization to file ")"
                                        << subdir.writable_libsolv_cache_path() << R"(" for repo ")"
                                        << subdir.name() << ": " << std::move(result).error().what();
                            ;
                        }
                    }
                    return std::move(repo);
                }
            );
    }

    auto load_installed_packages_in_database(
        const Context& ctx,
        solver::libsolv::Database& database,
        const PrefixData& prefix
    ) -> solver::libsolv::RepoInfo
    {
        return load_installed_packages_in_database(ctx, database, prefix, false);
    }

    auto load_installed_packages_in_database(
        const Context& ctx,
        solver::libsolv::Database& database,
        const PrefixData& prefix,
        bool refresh_repodata
    ) -> solver::libsolv::RepoInfo
    {
        // TODO(C++20): We could do a PrefixData range that returns packages without storing them.
        auto pkgs = prefix.sorted_records();

        // Resolve against current channel metadata while keeping the on-disk prefix records intact.
        if (refresh_repodata)
        {
            for (auto& installed : pkgs)
            {
                if (auto repodata = database.find_repodata_package(installed))
                {
                    installed.dependencies = std::move(repodata->dependencies);
                    installed.constrains = std::move(repodata->constrains);
                }
            }
        }

        // When prefix_data_interoperability is enabled, include pip packages in the solver database
        // so they can be removed when replaced by conda packages. The solver will handle conflicts
        // and remove pip packages when conda packages with the same name are installed.
        // This is part of the prefix interoperability feature.
        if (ctx.prefix_data_interoperability)
        {
            // Filter pip packages to only those that don't have a conda equivalent
            auto pip_packages_to_add = prefix.pip_records()
                                       | std::ranges::views::filter(
                                           [&pkgs](const auto& pair)
                                           {
                                               const auto& name = pair.first;
                                               return !std::ranges::any_of(
                                                   pkgs,
                                                   [&name](const auto& pkg)
                                                   { return pkg.name == name; }
                                               );
                                           }
                                       )
                                       | std::ranges::views::values;  // Extract the PackageInfo
                                                                      // values

            // Add filtered pip packages to pkgs
            // If a conda package already exists, we don't add the pip package.
            // This represents a conflict state that shouldn't normally exist, but if it does,
            // the existing conda package takes precedence.
            std::ranges::copy(pip_packages_to_add, std::back_inserter(pkgs));
        }

        database.clear_virtual_package_lock_jobs();

        // Not adding Pip dependency since it might needlessly make the installed/active environment
        // broken if pip is not already installed (debatable).
        auto repo = database.add_repo_from_packages(
            pkgs,
            "installed",
            solver::libsolv::PipAsPythonDependency::No
        );
        database.add_virtual_packages(
            repo,
            get_virtual_packages(ctx.platform, ctx.override_virtual_packages)
        );
        database.internalize_repo(repo);
        database.set_installed_repo(repo);
        return repo;
    }
}
