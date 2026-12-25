// Copyright (c) 2019, QuantStack and Mamba Contributors
//
// Distributed under the terms of the BSD 3-Clause License.
//
// The full license is in the file LICENSE, distributed with this software.

#include <iostream>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "mamba/api/channel_loader.hpp"
#include "mamba/api/configuration.hpp"
#include "mamba/api/repoquery.hpp"
#include "mamba/core/channel_context.hpp"
#include "mamba/core/logging.hpp"
#include "mamba/core/package_cache.hpp"
#include "mamba/core/package_database_loader.hpp"
#include "mamba/core/prefix_data.hpp"
#include "mamba/solver/libsolv/database.hpp"
#include "mamba/solver/libsolv/repo_info.hpp"
#include "mamba/specs/match_spec.hpp"
#include "mamba/util/string.hpp"

#include "utils.hpp"

namespace mamba
{
    namespace
    {
        void warn_redundant_search_specs(const std::vector<std::string>& queries)
        {
            if (queries.size() < 2)
            {
                return;
            }

            struct SearchSpecs
            {
                std::unordered_set<specs::MatchSpec> seen;
                bool has_name_only_spec = false;
                bool warned = false;
            };

            std::unordered_map<std::string, SearchSpecs> specs_by_name;
            for (const auto& query : queries)
            {
                auto spec = specs::MatchSpec::parse(query);
                if (!spec)
                {
                    // Query::find reports parse errors.
                    continue;
                }

                const auto entry = specs_by_name.try_emplace(spec->name().to_string()).first;
                auto& previous = entry->second;
                if (previous.warned)
                {
                    continue;
                }

                const bool name_only = spec->is_only_package_name();
                const bool overlaps_name_only = previous.has_name_only_spec
                                                || (name_only && !previous.seen.empty());
                const bool duplicate = !previous.seen.insert(std::move(*spec)).second;
                if (overlaps_name_only || duplicate)
                {
                    LOG_WARNING << "Redundant search specs for '" << entry->first
                                << "'. Search evaluates each spec independently. "
                                   "Use a single spec to combine constraints.";
                    previous.warned = true;
                }
                previous.has_name_only_spec = previous.has_name_only_spec || name_only;
            }
        }

        auto repoquery_root_packages(QueryType type, const std::vector<std::string>& queries)
            -> std::vector<std::string>
        {
            if (type == QueryType::Depends)
            {
                return extract_package_names_from_specs(queries);
            }
            if (type == QueryType::Search)
            {
                // Search queries that are not exact names (e.g. globs) require full repodata.
                return extract_exact_package_names_from_specs(queries);
            }
            return {};
        }

        auto repoquery_init(
            Context& ctx,
            Configuration& config,
            QueryType type,
            QueryResultFormat format,
            bool use_local,
            const std::vector<std::string>& queries
        )
        {
            config.at("use_target_prefix_fallback").set_value(true);
            config.at("use_default_prefix_fallback").set_value(true);
            config.at("use_root_prefix_fallback").set_value(true);
            config.at("target_prefix_checks")
                .set_value(
                    MAMBA_ALLOW_EXISTING_PREFIX | MAMBA_ALLOW_MISSING_PREFIX | MAMBA_ALLOW_NOT_ENV_PREFIX
                );
            config.load();

            auto channel_context = ChannelContext::make_conda_compatible(ctx);
            auto db = make_solver_database(
                channel_context,
                ctx.experimental_matchspec_parsing,
                ctx.exclude_newer_params
            );
            add_logger_to_database(db);

            // bool installed = (type == QueryType::kDepends) || (type == QueryType::kWhoneeds);
            MultiPackageCache package_caches(ctx.pkgs_dirs, ctx.validation_params);
            if (use_local)
            {
                if (format != QueryResultFormat::Json)
                {
                    Console::stream() << "Using local repodata..." << std::endl;
                }
                auto exp_prefix_data = PrefixData::create(
                    ctx.prefix_params.target_prefix,
                    channel_context
                );
                if (!exp_prefix_data)
                {
                    // TODO: propagate tl::expected mechanism
                    throw std::runtime_error(exp_prefix_data.error().what());
                }
                PrefixData& prefix_data = exp_prefix_data.value();

                load_installed_packages_in_database(ctx, db, prefix_data);

                if (format != QueryResultFormat::Json)
                {
                    Console::stream()
                        << "Loaded current active prefix: " << ctx.prefix_params.target_prefix
                        << std::endl;
                }
            }
            else
            {
                if (format != QueryResultFormat::Json)
                {
                    Console::stream() << "Getting repodata from channels..." << std::endl;
                }
                const auto root_packages = ctx.use_sharded_repodata
                                               ? repoquery_root_packages(type, queries)
                                               : std::vector<std::string>{};
                auto exp_load = load_channels(ctx, channel_context, db, package_caches, root_packages);
                if (!exp_load)
                {
                    throw std::runtime_error(exp_load.error().what());
                }
            }
            return db;
        }
    }

    auto make_repoquery(
        solver::libsolv::Database& database,
        QueryType type,
        QueryResultFormat format,
        const std::vector<std::string>& queries,
        bool show_all_builds,
        const Context::GraphicsParams& graphics_params,
        std::ostream& out
    ) -> bool
    {
        if (type == QueryType::Search)
        {
            auto res = Query::find(database, queries);
            switch (format)
            {
                case QueryResultFormat::Json:
                    Console::instance().set_json_output(
                        JSONEdit::from_json_object_members(res.groupby("name").json())
                    );
                    break;
                case QueryResultFormat::Pretty:
                    res.pretty(out, show_all_builds);
                    break;
                default:
                    res.groupby("name").table(out);
            }
            return !res.empty();
        }
        else if (type == QueryType::Depends)
        {
            if (queries.size() != 1)
            {
                throw std::invalid_argument("Only one query supported for 'depends'.");
            }
            auto res = Query::depends(
                database,
                queries.front(),
                /* tree= */ format == QueryResultFormat::Tree
                    || format == QueryResultFormat::RecursiveTable
            );
            switch (format)
            {
                case QueryResultFormat::Tree:
                case QueryResultFormat::Pretty:
                    res.tree(out, graphics_params);
                    break;
                case QueryResultFormat::Json:
                    Console::instance().set_json_output(JSONEdit::from_json_object_members(res.json()));
                    break;
                case QueryResultFormat::Table:
                case QueryResultFormat::RecursiveTable:
                    res.sort("name").table(out);
            }
            return !res.empty();
        }
        else if (type == QueryType::WhoNeeds)
        {
            if (queries.size() != 1)
            {
                throw std::invalid_argument("Only one query supported for 'whoneeds'.");
            }
            auto res = Query::whoneeds(
                database,
                queries.front(),
                /* tree= */ format == QueryResultFormat::Tree
                    || format == QueryResultFormat::RecursiveTable
            );
            switch (format)
            {
                case QueryResultFormat::Tree:
                case QueryResultFormat::Pretty:
                    res.tree(out, graphics_params);
                    break;
                case QueryResultFormat::Json:
                    Console::instance().set_json_output(JSONEdit::from_json_object_members(res.json()));
                    break;
                case QueryResultFormat::Table:
                case QueryResultFormat::RecursiveTable:
                    res.sort("name").table(
                        out,
                        { "Name",
                          "Version",
                          "Build",
                          printers::alignmentMarker(printers::alignment::left),
                          printers::alignmentMarker(printers::alignment::right),
                          util::concat("Depends:", queries.front()),
                          "Channel",
                          "Subdir" }
                    );
            }
            return !res.empty();
        }
        throw std::invalid_argument("Invalid QueryType");
    }

    bool repoquery(
        Configuration& config,
        QueryType type,
        QueryResultFormat format,
        bool use_local,
        const std::vector<std::string>& queries
    )
    {
        auto& ctx = config.context();
        auto db = repoquery_init(ctx, config, type, format, use_local, queries);
        if (type == QueryType::Search)
        {
            warn_redundant_search_specs(queries);
        }
        return make_repoquery(
            db,
            type,
            format,
            queries,
            ctx.output_params.verbosity > 0,
            ctx.graphics_params,
            std::cout
        );
    }

}
