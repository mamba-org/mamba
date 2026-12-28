// Copyright (c) 2023, QuantStack and Mamba Contributors
//
// Distributed under the terms of the BSD 3-Clause License.
//
// The full license is in the file LICENSE, distributed with this software.

#include <typeinfo>

#include <catch2/catch_all.hpp>

#include "../src/download/mirror_impl.hpp"

namespace mamba::download
{
    namespace utils
    {
        std::pair<std::string, std::string> split_path_tag(const std::string& path);

        namespace
        {
            TEST_CASE("tar_bz2_extension", "[mamba::download]")
            {
                auto [split_path, split_tag] = split_path_tag("xtensor-0.23.10-h2acdbc0_0.tar.bz2");
                REQUIRE(split_path == "xtensor");
                REQUIRE(split_tag == "0.23.10-h2acdbc0-0");
            }

            TEST_CASE("multiple_parts", "[mamba::download]")
            {
                auto [split_path, split_tag] = split_path_tag("x-tensor-10.23.10-h2acdbc0_0.tar.bz2");
                REQUIRE(split_path == "x-tensor");
                REQUIRE(split_tag == "10.23.10-h2acdbc0-0");
            }

            TEST_CASE("more_multiple_parts", "[mamba::download]")
            {
                auto [split_path, split_tag] = split_path_tag("x-tens-or-10.23.10-h2acdbc0_0.tar.bz2");
                REQUIRE(split_path == "x-tens-or");
                REQUIRE(split_tag == "10.23.10-h2acdbc0-0");
            }

            TEST_CASE("json_extension", "[mamba::download]")
            {
                auto [split_path, split_tag] = split_path_tag("xtensor-0.23.10-h2acdbc0_0.json");
                REQUIRE(split_path == "xtensor-0.23.10-h2acdbc0_0.json");
                REQUIRE(split_tag == "latest");
            }

            TEST_CASE("not_enough_parts", "[mamba::download]")
            {
                REQUIRE_THROWS_AS(split_path_tag("xtensor.tar.bz2"), std::runtime_error);
            }

            TEST_CASE("parse_www_authenticate", "[mamba::download]")
            {
                SECTION("Bearer with realm and service")
                {
                    auto res = parse_www_authenticate(
                        R"(Bearer realm="https://harbor.example.com/service/token",service="harbor-registry")"
                    );
                    REQUIRE(res.has_value());
                    REQUIRE(res->scheme == AuthChallenge::Scheme::Bearer);
                    REQUIRE(res->realm == "https://harbor.example.com/service/token");
                    REQUIRE(res->service == "harbor-registry");
                }

                SECTION("Case-insensitive scheme and reversed parameters")
                {
                    auto res = parse_www_authenticate(
                        R"(bearer service="ghcr.io", realm="https://ghcr.io/token", scope="repository:a/b:pull")"
                    );
                    REQUIRE(res.has_value());
                    REQUIRE(res->scheme == AuthChallenge::Scheme::Bearer);
                    REQUIRE(res->realm == "https://ghcr.io/token");
                    REQUIRE(res->service == "ghcr.io");
                }

                SECTION("Bearer without service")
                {
                    auto res = parse_www_authenticate(R"(Bearer realm="https://ghcr.io/token")");
                    REQUIRE(res.has_value());
                    REQUIRE(res->scheme == AuthChallenge::Scheme::Bearer);
                    REQUIRE(res->realm == "https://ghcr.io/token");
                    REQUIRE(res->service.empty());
                }

                SECTION("Basic challenge")
                {
                    auto res = parse_www_authenticate(R"(Basic realm="Registry")");
                    REQUIRE(res.has_value());
                    REQUIRE(res->scheme == AuthChallenge::Scheme::Basic);
                }

                SECTION("Invalid headers")
                {
                    REQUIRE_FALSE(parse_www_authenticate("").has_value());
                    REQUIRE_FALSE(parse_www_authenticate("Bearer service=\"s\"").has_value());
                    REQUIRE_FALSE(parse_www_authenticate("Digest realm=\"r\"").has_value());
                }
            }
        }
    }

    namespace
    {
        TEST_CASE("PassThroughMirror", "[mamba::download]")
        {
            std::unique_ptr<Mirror> mir = make_mirror("");
            // `mir_ref` is used here to provide an explicit expression to `typeid`
            // and avoid expression with side effects evaluation warning
            auto& mir_ref = *mir;
            REQUIRE(typeid(mir_ref) == typeid(PassThroughMirror));

            Mirror::request_generator_list req_gen = mir->get_request_generators("", "");
            REQUIRE(req_gen.size() == 1);

            Request req_repodata("some_request_name", MirrorName("mirror_name"), "linux-64/repodata.json");
            MirrorRequest mir_req = req_gen[0](req_repodata, nullptr);

            REQUIRE(mir_req.name == "some_request_name");
            REQUIRE(mir_req.url == "linux-64/repodata.json");
        }

        TEST_CASE("HTTPMirror", "[mamba::download]")
        {
            SECTION("https")
            {
                std::unique_ptr<Mirror> mir = make_mirror("https://conda.anaconda.org/conda-forge");
                // `mir_ref` is used here to provide an explicit expression to `typeid`
                // and avoid expression with side effects evaluation warning
                auto& mir_ref = *mir;
                REQUIRE(typeid(mir_ref) == typeid(HTTPMirror));

                Mirror::request_generator_list req_gen = mir->get_request_generators("", "");
                REQUIRE(req_gen.size() == 1);

                Request req_repodata(
                    "repodata_request",
                    MirrorName("mirror_name"),
                    "linux-64/repodata.json"
                );
                MirrorRequest mir_req = req_gen[0](req_repodata, nullptr);

                REQUIRE(mir_req.name == "repodata_request");
                REQUIRE(mir_req.url == "https://conda.anaconda.org/conda-forge/linux-64/repodata.json");
            }

            SECTION("http")
            {
                std::unique_ptr<Mirror> mir = make_mirror("http://conda.anaconda.org/conda-forge");
                // `mir_ref` is used here to provide an explicit expression to `typeid`
                // and avoid expression with side effects evaluation warning
                auto& mir_ref = *mir;
                REQUIRE(typeid(mir_ref) == typeid(HTTPMirror));

                Mirror::request_generator_list req_gen = mir->get_request_generators("", "");
                REQUIRE(req_gen.size() == 1);

                Request req_repodata(
                    "repodata_request",
                    MirrorName("mirror_name"),
                    "linux-64/repodata.json"
                );
                MirrorRequest mir_req = req_gen[0](req_repodata, nullptr);

                REQUIRE(mir_req.name == "repodata_request");
                REQUIRE(mir_req.url == "http://conda.anaconda.org/conda-forge/linux-64/repodata.json");
            }

            SECTION("file")
            {
                std::unique_ptr<Mirror> mir = make_mirror("file://channel_path");
                // `mir_ref` is used here to provide an explicit expression to `typeid`
                // and avoid expression with side effects evaluation warning
                auto& mir_ref = *mir;
                REQUIRE(typeid(mir_ref) == typeid(HTTPMirror));

                Mirror::request_generator_list req_gen = mir->get_request_generators("", "");
                REQUIRE(req_gen.size() == 1);

                Request req_repodata(
                    "repodata_request",
                    MirrorName("mirror_name"),
                    "linux-64/repodata.json"
                );
                MirrorRequest mir_req = req_gen[0](req_repodata, nullptr);

                REQUIRE(mir_req.name == "repodata_request");
                REQUIRE(mir_req.url == "file://channel_path/linux-64/repodata.json");
            }
        }

        TEST_CASE("OCIMirror", "[mamba::download]")
        {
            SECTION("Request repodata.json")
            {
                std::unique_ptr<Mirror> mir = make_mirror("oci://ghcr.io/channel-mirrors/conda-forge");
                // `mir_ref` is used here to provide an explicit expression to `typeid`
                // and avoid expression with side effects evaluation warning
                auto& mir_ref = *mir;
                REQUIRE(typeid(mir_ref) == typeid(OCIMirror));

                Mirror::request_generator_list req_gen = mir->get_request_generators(
                    "linux-64/repodata.json",
                    ""
                );
                REQUIRE(req_gen.size() == 4);

                Request req_repodata(
                    "repodata_request",
                    MirrorName("mirror_name"),
                    "linux-64/repodata.json"
                );
                MirrorRequest probe_req = req_gen[0](req_repodata, nullptr);
                REQUIRE(probe_req.name == "repodata_request");
                REQUIRE(probe_req.url == "https://ghcr.io/v2/");
                REQUIRE(probe_req.accept_unauthorized);

                MirrorRequest mir_req = req_gen[1](req_repodata, nullptr);
                REQUIRE(mir_req.name == "repodata_request");
                REQUIRE(
                    mir_req.url
                    == "https://ghcr.io/token?scope=repository:channel-mirrors/conda-forge/linux-64/repodata.json:pull"
                );

                // Empty token leads to throwing an exception
                REQUIRE_THROWS_AS(req_gen[2](req_repodata, nullptr), std::invalid_argument);
                REQUIRE_THROWS_AS(req_gen[3](req_repodata, nullptr), std::invalid_argument);
            }

            SECTION("Request spec with sha")
            {
                std::unique_ptr<Mirror> mir = make_mirror("oci://ghcr.io/channel-mirrors/conda-forge");
                // `mir_ref` is used here to provide an explicit expression to `typeid`
                // and avoid expression with side effects evaluation warning
                auto& mir_ref = *mir;
                REQUIRE(typeid(mir_ref) == typeid(OCIMirror));

                Mirror::request_generator_list req_gen = mir->get_request_generators(
                    "linux-64/pandoc-3.2-ha770c72_0.conda",
                    "418348076c1a39170efb0bdc8a584ddd11e9ed0ff58ccd905488d3f165ca98ba"
                );
                REQUIRE(req_gen.size() == 3);

                Request req_spec(
                    "pandoc_request",
                    MirrorName("mirror_name"),
                    "linux-64/pandoc-3.2-ha770c72_0.conda"
                );
                MirrorRequest probe_req = req_gen[0](req_spec, nullptr);
                REQUIRE(probe_req.url == "https://ghcr.io/v2/");
                REQUIRE(probe_req.accept_unauthorized);

                MirrorRequest mir_req = req_gen[1](req_spec, nullptr);
                REQUIRE(mir_req.name == "pandoc_request");
                REQUIRE(
                    mir_req.url
                    == "https://ghcr.io/token?scope=repository:channel-mirrors/conda-forge/linux-64/pandoc:pull"
                );

                // Empty token leads to throwing an exception
                REQUIRE_THROWS_AS(req_gen[2](req_spec, nullptr), std::invalid_argument);
            }

            SECTION("Harbor Bearer challenge with realm, service and access_token")
            {
                std::unique_ptr<Mirror> mir = make_mirror("oci://harbor.example.com/org/ch");
                auto req_gen = mir->get_request_generators("noarch/repodata.json", "");
                REQUIRE(req_gen.size() == 4);

                Request req("repodata", MirrorName("m"), "noarch/repodata.json");
                MirrorRequest probe_req = req_gen[0](req, nullptr);
                REQUIRE(probe_req.url == "https://harbor.example.com/v2/");

                Success probe_res;
                probe_res.transfer.http_status = 401;
                probe_res.www_authenticate = R"(Bearer realm="https://harbor.example.com/service/token",service="harbor-registry")";
                REQUIRE(probe_req.on_success.value()(probe_res).has_value());

                MirrorRequest auth_req = req_gen[1](req, nullptr);
                REQUIRE(
                    auth_req.url
                    == "https://harbor.example.com/service/token?service=harbor-registry&scope=repository:org/ch/noarch/repodata.json:pull"
                );

                Success auth_res;
                auth_res.transfer.http_status = 200;
                auth_res.content = Buffer{ R"({"access_token":"tok-abc"})" };
                REQUIRE(auth_req.on_success.value()(auth_res).has_value());

                MirrorRequest manifest_req = req_gen[2](req, nullptr);
                REQUIRE(
                    std::find(
                        manifest_req.headers.begin(),
                        manifest_req.headers.end(),
                        "Authorization: Bearer tok-abc"
                    )
                    != manifest_req.headers.end()
                );
            }

            SECTION("Basic challenge and oci:// port and credentials")
            {
                std::unique_ptr<Mirror> mir = make_mirror(
                    "oci://user:p%40ss@host.example.com:5000/org/ch"
                );
                auto req_gen = mir->get_request_generators("noarch/repodata.json", "");
                REQUIRE(req_gen.size() == 4);

                Request req("repodata", MirrorName("m"), "noarch/repodata.json");
                MirrorRequest probe_req = req_gen[0](req, nullptr);
                REQUIRE(probe_req.url == "https://host.example.com:5000/v2/");

                Success probe_res;
                probe_res.transfer.http_status = 401;
                probe_res.www_authenticate = R"(Basic realm="Registry")";
                REQUIRE(probe_req.on_success.value()(probe_res).has_value());

                // Token step is skipped for Basic auth
                MirrorRequest auth_req = req_gen[1](req, nullptr);
                REQUIRE(auth_req.url.empty());

                MirrorRequest manifest_req = req_gen[2](req, nullptr);
                REQUIRE(manifest_req.username == "user");
                REQUIRE(manifest_req.password == "p@ss");
                REQUIRE(
                    manifest_req.url
                    == "https://host.example.com:5000/v2/org/ch/noarch/repodata.json/manifests/latest"
                );
            }

            SECTION("Anonymous 200 OK registry skips token and Authorization header")
            {
                std::unique_ptr<Mirror> mir = make_mirror("oci://anon.example.com/org/ch");
                auto req_gen = mir->get_request_generators("noarch/repodata.json", "");
                REQUIRE(req_gen.size() == 4);

                Request req("repodata", MirrorName("m"), "noarch/repodata.json");
                MirrorRequest probe_req = req_gen[0](req, nullptr);

                Success probe_res;
                probe_res.transfer.http_status = 200;
                REQUIRE(probe_req.on_success.value()(probe_res).has_value());

                MirrorRequest auth_req = req_gen[1](req, nullptr);
                REQUIRE(auth_req.url.empty());

                MirrorRequest manifest_req = req_gen[2](req, nullptr);
                REQUIRE(manifest_req.headers.size() == 1);
                REQUIRE(
                    manifest_req.headers[0] == "Accept: application/vnd.oci.image.manifest.v1+json"
                );
            }
        }

        TEST_CASE("nullptr", "[mamba::download]")
        {
            std::unique_ptr<Mirror> mir = make_mirror("ghcr.io/channel-mirrors/conda-forge");
            REQUIRE(mir == nullptr);
        }
    }
}
