// Copyright (c) 2025, QuantStack and Mamba Contributors
//
// Distributed under the terms of the BSD 3-Clause License.
//
// The full license is in the file LICENSE, distributed with this software.

#include <chrono>
#include <fstream>
#include <map>
#include <sstream>

#include <catch2/catch_all.hpp>
#include <nlohmann/json.hpp>

#include "mamba/api/channel_loader.hpp"
#include "mamba/core/channel_context.hpp"
#include "mamba/core/context.hpp"
#include "mamba/core/package_cache.hpp"
#include "mamba/core/subdir_index.hpp"
#include "mamba/core/util.hpp"
#include "mamba/solver/libsolv/database.hpp"
#include "mamba/solver/libsolv/repo_info.hpp"
#include "mamba/util/url_manip.hpp"

#include "mambatests.hpp"
#include "mambatests_utils.hpp"

using namespace mamba;
using mambatests::make_simple_channel;

namespace
{
    [[nodiscard]] auto make_subdir_loader(
        const specs::Channel& channel,
        const fs::u8path& cache_root,
        const std::string& platform = "linux-64"
    ) -> SubdirIndexLoader
    {
        auto caches = MultiPackageCache({ cache_root }, ValidationParams{});
        return SubdirIndexLoader::create({}, channel, platform, caches).value();
    }

    void write_chain_repodata(const fs::u8path& repodata_path, std::size_t package_count)
    {
        nlohmann::json repodata;
        repodata["info"]["subdir"] = "linux-64";
        repodata["repodata_version"] = 1;
        repodata["packages"] = nlohmann::json::object();

        for (std::size_t i = 0; i < package_count; ++i)
        {
            nlohmann::json record;
            record["name"] = "pkg-" + std::to_string(i);
            record["version"] = "1.0";
            record["build"] = "0";
            record["build_number"] = 0;
            record["subdir"] = "linux-64";
            record["depends"] = nlohmann::json::array();
            if (i > 0)
            {
                record["depends"].push_back("pkg-" + std::to_string(i - 1) + " >=1.0");
            }
            repodata["packages"]["pkg-" + std::to_string(i) + "-1.0-0.tar.bz2"] = std::move(record);
        }

        nlohmann::json python;
        python["name"] = "python";
        python["version"] = "3.11";
        python["build"] = "0";
        python["build_number"] = 0;
        python["subdir"] = "linux-64";
        python["depends"] = nlohmann::json::array(
            { "pkg-" + std::to_string(package_count - 1) + " >=1.0" }
        );
        repodata["packages"]["python-3.11-0.tar.bz2"] = std::move(python);

        std::ofstream out(repodata_path.string());
        out << repodata.dump();
    }
}

TEST_CASE("init_channels", "[mamba::api][channel_loader]")
{
    auto ctx = Context();
    auto channel_context = ChannelContext::make_conda_compatible(ctx);

    SECTION("Empty channels and mirrored_channels does not add channel mirrors")
    {
        ctx.channels = {};
        ctx.mirrored_channels = {};

        init_channels(ctx, channel_context);

        // mirror_map always has a default PassThroughMirror(""); no channel-specific
        // mirrors should be added when channels are empty.
        REQUIRE_FALSE(ctx.mirrors.has_mirrors("conda-forge"));
    }

    SECTION("Single channel registers mirrors")
    {
        ctx.channels = { "conda-forge" };
        ctx.mirrored_channels = {};

        init_channels(ctx, channel_context);

        for (const auto& location : ctx.channels)
        {
            for (const specs::Channel& channel : channel_context.make_channel(location))
            {
                REQUIRE(ctx.mirrors.has_mirrors(channel.id()));
            }
        }
    }

    SECTION("Mirrored channel registers mirrors")
    {
        ctx.channels = {};
        ctx.mirrored_channels = { { "conda-forge", { "https://conda.anaconda.org/conda-forge" } } };

        init_channels(ctx, channel_context);

        for (const auto& [name, urls] : ctx.mirrored_channels)
        {
            for (const specs::Channel& channel : channel_context.make_channel(name, urls))
            {
                REQUIRE(ctx.mirrors.has_mirrors(channel.id()));
            }
        }
    }

    SECTION("Regular channel skipped when in mirrored_channels")
    {
        ctx.channels = { "conda-forge" };
        ctx.mirrored_channels = { { "conda-forge", { "https://conda.anaconda.org/conda-forge" } } };

        init_channels(ctx, channel_context);

        // conda-forge is in mirrored_channels so it was processed there; still should have mirrors
        REQUIRE(ctx.mirrors.has_mirrors("conda-forge"));
    }
}

TEST_CASE("init_channels_from_package_urls", "[mamba::api][channel_loader]")
{
    auto ctx = Context();
    auto channel_context = ChannelContext::make_conda_compatible(ctx);

    SECTION("Package URL spec registers mirrors for package channel")
    {
        // Valid conda package URL; channel will be conda-forge
        std::vector<std::string> specs = {
            "https://conda.anaconda.org/conda-forge/linux-64/python-3.11.0-h1234567_0.conda"
        };

        init_channels_from_package_urls(ctx, channel_context, specs);

        REQUIRE(ctx.mirrors.has_mirrors("conda-forge"));
    }
}

TEST_CASE("load_channels", "[mamba::api][channel_loader]")
{
    // Use test singletons so Console/progress bar are initialized (avoids SIGABRT)
    Context& ctx = mambatests::context();
    mambatests::ScopedContextChange context_change{ ctx };
    context_change.preserve(ctx.channels)
        .preserve(ctx.mirrored_channels)
        .preserve(ctx.pkgs_dirs)
        .preserve(ctx.offline)
        .preserve(ctx.remote_fetch_params)
        .preserve(ctx.channel_alias);

    ctx.channels = {};
    ctx.mirrored_channels = {};
    ctx.pkgs_dirs = {};
    ctx.offline = true;

    auto channel_context = ChannelContext::make_conda_compatible(ctx);
    auto database = solver::libsolv::Database(channel_context.params());
    const auto tmp_dir = TemporaryDirectory();
    auto package_caches = MultiPackageCache({ tmp_dir.path() }, ValidationParams{});

    auto result = load_channels(ctx, channel_context, database, package_caches);

    REQUIRE(result.has_value());
    REQUIRE(database.repo_count() == 0);
}

TEST_CASE("load_channels skips mirrored channels not in channels", "[mamba::api][channel_loader]")
{
    Context& ctx = mambatests::context();
    mambatests::ScopedContextChange context_change{ ctx };
    context_change.preserve(ctx.channels)
        .preserve(ctx.mirrored_channels)
        .preserve(ctx.pkgs_dirs)
        .preserve(ctx.offline)
        .preserve(ctx.remote_fetch_params)
        .preserve(ctx.channel_alias);

    ctx.channels = {};
    ctx.mirrored_channels = { { "conda-forge", { "https://conda.anaconda.org/conda-forge" } } };
    ctx.pkgs_dirs = {};
    ctx.offline = true;

    auto channel_context = ChannelContext::make_conda_compatible(ctx);
    solver::libsolv::Database database(channel_context.params());
    const auto tmp_dir = TemporaryDirectory();
    auto package_caches = MultiPackageCache({ tmp_dir.path() }, ValidationParams{});

    auto result = load_channels(ctx, channel_context, database, package_caches);

    // Mirrored channels not explicitly listed in ctx.channels must not be
    // loaded into the solver. Regression test for mirrored channels being
    // processed in a separate first pass that assigned them higher priority
    // than channels listed in ctx.channels.
    REQUIRE(result.has_value());
    REQUIRE(database.repo_count() == 0);
}

TEST_CASE("load_channels loads a duplicated channel once", "[mamba::api][channel_loader][issue_4496]")
{
    Context& ctx = mambatests::context();
    mambatests::ScopedContextChange context_change{ ctx };
    context_change.preserve(ctx.channels)
        .preserve(ctx.mirrored_channels)
        .preserve(ctx.pkgs_dirs)
        .preserve(ctx.platform)
        .preserve(ctx.channel_alias);

    const auto tmp_dir = TemporaryDirectory();
    for (const auto* name : { "chan-a", "chan-b" })
    {
        for (const auto* platform : { "linux-64", "noarch" })
        {
            const auto subdir_path = tmp_dir.path() / name / platform;
            fs::create_directories(subdir_path);
            // Two "pkg-*" packages and "python"
            write_chain_repodata(subdir_path / "repodata.json", 2);
        }
    }
    const auto root_url = util::path_to_url(tmp_dir.path().string());

    ctx.mirrored_channels = {};
    ctx.pkgs_dirs = { tmp_dir.path() / "pkgs" };
    ctx.platform = "linux-64";
    ctx.channel_alias = root_url;

    const auto check_loaded = [&](std::vector<std::string> channels, std::size_t repo_count)
    {
        CAPTURE(channels);
        ctx.channels = std::move(channels);
        auto channel_context = ChannelContext::make_conda_compatible(ctx);
        solver::libsolv::Database database(channel_context.params());
        auto package_caches = MultiPackageCache(ctx.pkgs_dirs, ValidationParams{});

        REQUIRE(load_channels(ctx, channel_context, database, package_caches).has_value());
        REQUIRE(database.repo_count() == repo_count);
        REQUIRE(database.package_count() == 3 * repo_count);
    };

    // Not sections: the mirrors registered in the context outlive a temporary directory
    check_loaded({ "chan-a", "chan-a" }, 2);
    check_loaded({ "chan-a", root_url + "/chan-a", root_url + "/chan-a/" }, 2);
    check_loaded({ "chan-a", "chan-b", "chan-a" }, 4);
    // Different channels and platforms that are not loaded yet are kept
    check_loaded({ "chan-a", "chan-b" }, 4);
    check_loaded({ "chan-a[linux-64]" }, 1);
    check_loaded({ "chan-a[linux-64]", "chan-a" }, 2);
    // Same first URL, but with a fallback mirror that must not be lost
    ctx.mirrored_channels = {
        { "mirrored", { root_url + "/chan-a", root_url + "/chan-b" } },
    };
    check_loaded({ "chan-a", "mirrored" }, 4);
    check_loaded({ "mirrored", "mirrored" }, 2);
}

TEST_CASE("load_channels with root_packages", "[mamba::core][mamba::api::channel_loader]")
{
    auto& ctx = mambatests::context();
    mambatests::ScopedContextChange context_change{ ctx };
    context_change.set_channels({ "conda-forge" }).set_use_sharded_repodata(true);

    auto channel_context = ChannelContext::make_conda_compatible(ctx);
    solver::libsolv::Database db{ channel_context.params() };
    MultiPackageCache package_caches(ctx.pkgs_dirs, ctx.validation_params);

    SECTION("Empty root_packages")
    {
        auto result = load_channels(ctx, channel_context, db, package_caches, {});
        REQUIRE(result.has_value());
    }

    SECTION("With root_packages")
    {
        std::vector<std::string> root_packages = { "python" };
        auto result = load_channels(ctx, channel_context, db, package_caches, root_packages);
        REQUIRE(result.has_value());
    }
}

TEST_CASE("should_shard_then_expand_roots", "[mamba::api][channel_loader][issue_4277]")
{
    const auto tmp_dir = TemporaryDirectory();
    const auto channel = make_simple_channel("conda-forge");
    auto subdir = make_subdir_loader(channel, tmp_dir.path());

    SECTION("false when sharded repodata is disabled")
    {
        REQUIRE_FALSE(should_shard_then_expand_roots(false, { "python" }, { subdir }, 0));
    }

    SECTION("false when root_packages is empty")
    {
        subdir.set_shards_availability(true);
        REQUIRE_FALSE(should_shard_then_expand_roots(true, {}, { subdir }, 86400));
    }

    SECTION("false when no subdir has shards (pure-flat channel set)")
    {
        REQUIRE_FALSE(should_shard_then_expand_roots(true, { "python" }, { subdir }, 86400));
    }

    SECTION("true when at least one subdir has up-to-date shards")
    {
        subdir.set_shards_availability(true);
        REQUIRE(should_shard_then_expand_roots(true, { "python" }, { subdir }, 86400));
    }

    SECTION("true when only one of several subdirs has shards")
    {
        auto flat_subdir = make_subdir_loader(channel, tmp_dir.path(), "noarch");
        subdir.set_shards_availability(true);
        REQUIRE(should_shard_then_expand_roots(true, { "python" }, { flat_subdir, subdir }, 86400));
    }
}

TEST_CASE("should_expand_shard_roots_from_loaded_shards", "[mamba::api][channel_loader][issue_4304]")
{
    const auto tmp_dir = TemporaryDirectory();
    const auto channel = make_simple_channel("conda-forge");
    auto subdir = make_subdir_loader(channel, tmp_dir.path());

    SECTION("false when no subdir has shards")
    {
        REQUIRE_FALSE(should_expand_shard_roots_from_loaded_shards({ subdir }, 86400));
    }

    SECTION("false when only one channel has shards")
    {
        subdir.set_shards_availability(true);
        REQUIRE_FALSE(should_expand_shard_roots_from_loaded_shards({ subdir }, 86400));
    }

    SECTION("true when two channels have shards")
    {
        subdir.set_shards_availability(true);
        auto other_channel = make_simple_channel("https://prefix.dev/emscripten-forge-4x");
        auto other_subdir = make_subdir_loader(other_channel, tmp_dir.path());
        other_subdir.set_shards_availability(true);
        REQUIRE(should_expand_shard_roots_from_loaded_shards({ subdir, other_subdir }, 86400));
    }

    SECTION("true when flat and sharded channels are mixed")
    {
        auto flat_subdir = make_subdir_loader(channel, tmp_dir.path(), "noarch");
        subdir.set_shards_availability(true);
        auto other_channel = make_simple_channel("https://prefix.dev/emscripten-forge-4x");
        auto other_subdir = make_subdir_loader(other_channel, tmp_dir.path());
        other_subdir.set_shards_availability(true);
        REQUIRE(
            should_expand_shard_roots_from_loaded_shards({ flat_subdir, subdir, other_subdir }, 86400)
        );
    }
}

TEST_CASE("expand_shard_root_packages_from_full_repodata_repos", "[mamba::api][channel_loader][issue_4277]")
{
    const auto resolve_params = ChannelContext::ChannelResolveParams{
        { "linux-64" },
        specs::CondaURL::parse("https://conda.anaconda.org").value()
    };
    solver::libsolv::Database db{ resolve_params };
    std::vector<specs::PackageInfo> packages;
    packages.reserve(5);

    auto python = specs::PackageInfo("python", "3.11", "test", 0);
    python.dependencies = { "libzlib >=1.0" };
    packages.push_back(std::move(python));

    auto libzlib = specs::PackageInfo("libzlib", "1.0", "test", 0);
    packages.push_back(std::move(libzlib));

    const auto repo = db.add_repo_from_packages(
        packages,
        "flat",
        solver::libsolv::PipAsPythonDependency::No
    );

    std::vector<std::string> roots = { "python" };
    expand_shard_root_packages_from_full_repodata_repos(db, { repo }, roots);

    REQUIRE(std::find(roots.begin(), roots.end(), "python") != roots.end());
    REQUIRE(std::find(roots.begin(), roots.end(), "libzlib") != roots.end());
}

TEST_CASE(
    "expand_shard_root_packages merges deps from all records with the same name",
    "[mamba::api][channel_loader][issue_4277]"
)
{
    const auto resolve_params = ChannelContext::ChannelResolveParams{
        { "linux-64" },
        specs::CondaURL::parse("https://conda.anaconda.org").value()
    };
    solver::libsolv::Database db{ resolve_params };

    auto root = specs::PackageInfo("root", "1.0", "test", 0);
    auto root_other_build = specs::PackageInfo("root", "2.0", "test", 0);
    root_other_build.dependencies = { "only-in-2.0 >=1.0" };

    std::vector<specs::PackageInfo> packages;
    packages.push_back(std::move(root));
    packages.push_back(std::move(root_other_build));
    const auto repo = db.add_repo_from_packages(
        packages,
        "flat",
        solver::libsolv::PipAsPythonDependency::No
    );

    std::vector<std::string> roots = { "root" };
    expand_shard_root_packages_from_full_repodata_repos(db, { repo }, roots);

    REQUIRE(std::find(roots.begin(), roots.end(), "only-in-2.0") != roots.end());
}

TEST_CASE(
    "flat file channel subdirs do not request shard_then_expand",
    "[mamba::api][channel_loader][issue_4277]"
)
{
    const auto tmp_dir = TemporaryDirectory();
    const auto channel_root = tmp_dir.path() / "flat-channel";
    const auto subdir_path = channel_root / "linux-64";
    fs::create_directories(subdir_path);
    write_chain_repodata(subdir_path / "repodata.json", 8);

    const auto channel = make_simple_channel("file://" + channel_root.string() + "[linux-64]");
    auto subdir = make_subdir_loader(channel, tmp_dir.path());

    REQUIRE_FALSE(subdir.metadata().has_shards());
    REQUIRE_FALSE(should_shard_then_expand_roots(true, { "python" }, { subdir }, 86400));
}

TEST_CASE(
    "expand_shard_root_packages_from_full_repodata_repos chain repodata",
    "[mamba::api][channel_loader][issue_4277]"
)
{
    const auto resolve_params = ChannelContext::ChannelResolveParams{
        { "linux-64" },
        specs::CondaURL::parse("https://conda.anaconda.org").value()
    };
    solver::libsolv::Database db{ resolve_params };

    const auto tmp_dir = TemporaryDirectory();
    const auto repodata_path = tmp_dir.path() / "repodata.json";
    write_chain_repodata(repodata_path, 1500);

    const auto repo = db.add_repo_from_repodata_json(
        repodata_path,
        "file://flat/linux-64",
        "flat",
        solver::libsolv::PipAsPythonDependency::No,
        solver::libsolv::PackageTypes::CondaOrElseTarBz2,
        solver::libsolv::RepodataParser::Mamba
    );
    REQUIRE(repo.has_value());

    std::vector<std::string> roots = { "python" };
    const auto started = std::chrono::steady_clock::now();
    expand_shard_root_packages_from_full_repodata_repos(db, { repo.value() }, roots);
    const auto elapsed = std::chrono::steady_clock::now() - started;

    // Regression guard: indexed BFS over ~1500 records must stay well under multi-minute wall time.
    REQUIRE(roots.size() >= 1500);
    REQUIRE(elapsed < std::chrono::seconds(2));
}
