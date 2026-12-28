// Copyright (c) 2023, QuantStack and Mamba Contributors
//
// Distributed under the terms of the BSD 3-Clause License.
//
// The full license is in the file LICENSE, distributed with this software.

#include <catch2/catch_all.hpp>

#ifndef _WIN32
#include <atomic>
#include <cstring>
#include <functional>
#include <thread>

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "mamba/api/configuration.hpp"
#include "mamba/core/util.hpp"
#include "mamba/download/downloader.hpp"
#include "mamba/download/mirror_map.hpp"
#include "mamba/util/string.hpp"

#include "../src/download/mirror_impl.hpp"

namespace mamba
{
    namespace
    {
        TEST_CASE("file_does_not_exist", "[mamba::download]")
        {
            download::Request request(
                "test",
                download::MirrorName(""),
                "file:///nonexistent/repodata.json",
                "test_download_repodata_1.json",
                false,
                true
            );

            download::MultiRequest dl_request{ std::vector{ std::move(request) } };
            download::MultiResult res = download::download(dl_request, {}, {}, {});
            REQUIRE(res.size() == std::size_t(1));
            REQUIRE(!res[0]);
            REQUIRE(res[0].error().attempt_number == std::size_t(1));
        }

        TEST_CASE("file_does_not_exist_throw", "[mamba::download]")
        {
            download::Request request(
                "test",
                download::MirrorName(""),
                "file:///nonexistent/repodata.json",
                "test_download_repodata_2.json"
            );
            download::MultiRequest dl_request{ std::vector{ std::move(request) } };
            REQUIRE_THROWS_AS(download::download(dl_request, {}, {}, {}), std::runtime_error);
        }

        TEST_CASE("Use CA certificate from the root prefix", "[mamba::download]")
        {
            const auto tmp_dir = TemporaryDirectory();

            // Set the context values to the default ones
            auto params = download::RemoteFetchParams{};
            params.curl_initialized = false;
            params.ssl_verify = "<system>";

            download::Request request(
                "test",
                download::MirrorName(""),
                "https://conda.anaconda.org/conda-forge/linux-64/repodata.json",
                tmp_dir.path() / "test_download_repodata_3.json"
            );
            download::MultiRequest dl_request{ std::vector{ std::move(request) } };

            // Downloading must initialize curl and set `ssl_verify` to the path of the CA
            // certificate
            REQUIRE(!params.curl_initialized);
            download::MultiResult res = download::download(dl_request, {}, params, {});
            REQUIRE(params.curl_initialized);

            auto certificates = params.ssl_verify;
            const fs::u8path root_prefix = detail::get_root_prefix();
            const fs::u8path expected_certificates = root_prefix / "ssl" / "cert.pem";

            // TODO: is libmamba tested without a root prefix or a base installation?
            bool reach_fallback_certificates;
            if (util::on_win)
            {
                // Default certificates from libcurl/libssl are used on Windows
                reach_fallback_certificates = certificates == "";
            }
            else
            {
                reach_fallback_certificates = (certificates.ends_with("cert.pem") || certificates.ends_with("ca-certificates.crt"));
            }
            REQUIRE((certificates == expected_certificates || reach_fallback_certificates));
        }

#ifndef _WIN32
        namespace
        {
            class LoopbackHTTPServer
            {
            public:

                using Handler = std::function<std::string(const std::string& request)>;

                explicit LoopbackHTTPServer(Handler handler)
                    : m_handler(std::move(handler))
                {
                    m_listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
                    REQUIRE(m_listen_fd >= 0);

                    int opt = 1;
                    ::setsockopt(m_listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

                    sockaddr_in addr{};
                    addr.sin_family = AF_INET;
                    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                    addr.sin_port = 0;

                    REQUIRE(::bind(m_listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
                    socklen_t len = sizeof(addr);
                    REQUIRE(::getsockname(m_listen_fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
                    m_port = ntohs(addr.sin_port);
                    REQUIRE(::listen(m_listen_fd, 16) == 0);

                    m_thread = std::thread([this]() { serve(); });
                }

                ~LoopbackHTTPServer()
                {
                    m_stop.store(true);
                    if (m_listen_fd >= 0)
                    {
                        ::shutdown(m_listen_fd, SHUT_RDWR);
                        ::close(m_listen_fd);
                    }
                    if (m_thread.joinable())
                    {
                        m_thread.join();
                    }
                }

                std::uint16_t port() const
                {
                    return m_port;
                }

            private:

                void serve()
                {
                    while (!m_stop.load())
                    {
                        int client_fd = ::accept(m_listen_fd, nullptr, nullptr);
                        if (client_fd < 0)
                        {
                            break;
                        }
                        std::string req;
                        char buf[4096];
                        while (req.find("\r\n\r\n") == std::string::npos)
                        {
                            ssize_t n = ::recv(client_fd, buf, sizeof(buf), 0);
                            if (n <= 0)
                            {
                                break;
                            }
                            req.append(buf, static_cast<std::size_t>(n));
                        }
                        if (!req.empty())
                        {
                            std::string resp = m_handler(req);
                            const char* data = resp.data();
                            std::size_t remaining = resp.size();
                            while (remaining > 0)
                            {
                                ssize_t sent = ::send(client_fd, data, remaining, 0);
                                if (sent <= 0)
                                {
                                    break;
                                }
                                data += sent;
                                remaining -= static_cast<std::size_t>(sent);
                            }
                        }
                        ::close(client_fd);
                    }
                }

                Handler m_handler;
                int m_listen_fd = -1;
                std::uint16_t m_port = 0;
                std::atomic_bool m_stop{ false };
                std::thread m_thread;
            };

            std::string http_response(
                const std::string& status,
                const std::string& extra_headers,
                const std::string& body
            )
            {
                return "HTTP/1.1 " + status + "\r\n" + extra_headers + "Content-Length: "
                       + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
            }
        }

        TEST_CASE("oci_mirror_www_authenticate", "[mamba::download]")
        {
            const std::string manifest_body = R"({"layers":[{"mediaType":"application/vnd.conda.repodata.v1+json","digest":"sha256:abcdef0123456789"}]})";
            const std::string blob_body = R"({"packages":{}})";

            SECTION("Harbor 401 Bearer realm and service")
            {
                bool hit_hardcoded_token = false;
                bool hit_harbor_token = false;
                std::uint16_t port = 0;

                LoopbackHTTPServer server(
                    [&](const std::string& req) -> std::string
                    {
                        if (req.starts_with("GET /v2/ "))
                        {
                            return http_response(
                                "401 Unauthorized",
                                "WWW-Authenticate: Bearer realm=\"http://127.0.0.1:"
                                    + std::to_string(port)
                                    + "/service/token\",service=\"harbor-registry\"\r\n",
                                ""
                            );
                        }
                        if (req.starts_with("GET /token?"))
                        {
                            hit_hardcoded_token = true;
                            return http_response(
                                "200 OK",
                                "Content-Type: text/html\r\n",
                                "<html>Harbor UI</html>"
                            );
                        }
                        if (req.starts_with(
                                "GET /service/token?service=harbor-registry&scope=repository:org/ch/noarch/repodata.json:pull "
                            ))
                        {
                            hit_harbor_token = true;
                            return http_response(
                                "200 OK",
                                "Content-Type: application/json\r\n",
                                R"({"access_token":"harbor-tok-123"})"
                            );
                        }
                        if (req.starts_with("GET /v2/org/ch/noarch/repodata.json/manifests/latest ")
                            && req.find("Authorization: Bearer harbor-tok-123\r\n")
                                   != std::string::npos)
                        {
                            return http_response(
                                "200 OK",
                                "Content-Type: application/vnd.oci.image.manifest.v1+json\r\n",
                                manifest_body
                            );
                        }
                        if (req.starts_with(
                                "GET /v2/org/ch/noarch/repodata.json/blobs/sha256:abcdef0123456789 "
                            )
                            && req.find("Authorization: Bearer harbor-tok-123\r\n")
                                   != std::string::npos)
                        {
                            return http_response(
                                "200 OK",
                                "Content-Type: application/json\r\n",
                                blob_body
                            );
                        }
                        return http_response("404 Not Found", "", "unexpected request");
                    }
                );
                port = server.port();

                download::mirror_map mirrors;
                mirrors.add_unique_mirror(
                    "harbor",
                    std::make_unique<download::OCIMirror>(
                        "http://127.0.0.1:" + std::to_string(port),
                        "org/ch",
                        "pull"
                    )
                );

                download::Request request(
                    "repodata",
                    download::MirrorName("harbor"),
                    "noarch/repodata.json",
                    std::nullopt,
                    false,
                    true
                );
                download::MultiRequest dl_request{ std::vector{ std::move(request) } };
                download::MultiResult res = download::download(dl_request, mirrors, {}, {});

                REQUIRE(res.size() == std::size_t(1));
                REQUIRE(res[0].has_value());
                REQUIRE_FALSE(hit_hardcoded_token);
                REQUIRE(hit_harbor_token);
                REQUIRE(std::get<download::Buffer>(res[0].value().content).value == blob_body);
            }

            SECTION("401 Basic with AuthenticationDataBase")
            {
                bool probe_had_auth = false;
                LoopbackHTTPServer server(
                    [&](const std::string& req) -> std::string
                    {
                        if (req.starts_with("GET /v2/ "))
                        {
                            if (req.find("Authorization:") != std::string::npos)
                            {
                                probe_had_auth = true;
                            }
                            return http_response(
                                "401 Unauthorized",
                                "WWW-Authenticate: Basic realm=\"Registry\"\r\n",
                                ""
                            );
                        }
                        // Base64("user:pass") == "dXNlcjpwYXNz"
                        if (req.starts_with("GET /v2/org/ch/noarch/repodata.json/manifests/latest ")
                            && req.find("Authorization: Basic dXNlcjpwYXNz\r\n") != std::string::npos)
                        {
                            return http_response(
                                "200 OK",
                                "Content-Type: application/vnd.oci.image.manifest.v1+json\r\n",
                                manifest_body
                            );
                        }
                        if (req.starts_with(
                                "GET /v2/org/ch/noarch/repodata.json/blobs/sha256:abcdef0123456789 "
                            )
                            && req.find("Authorization: Basic dXNlcjpwYXNz\r\n") != std::string::npos)
                        {
                            return http_response(
                                "200 OK",
                                "Content-Type: application/json\r\n",
                                blob_body
                            );
                        }
                        return http_response("401 Unauthorized", "", "missing basic auth");
                    }
                );
                const std::string host_port = "127.0.0.1:" + std::to_string(server.port());

                download::mirror_map mirrors;
                mirrors.add_unique_mirror(
                    "basic-reg",
                    std::make_unique<download::OCIMirror>("http://" + host_port, "org/ch", "pull")
                );

                specs::AuthenticationDataBase auth_info;
                auth_info.emplace(host_port, specs::BasicHTTPAuthentication{ "user", "pass" });

                download::Request request(
                    "repodata",
                    download::MirrorName("basic-reg"),
                    "noarch/repodata.json",
                    std::nullopt,
                    false,
                    true
                );
                download::MultiRequest dl_request{ std::vector{ std::move(request) } };
                download::MultiResult res = download::download(dl_request, mirrors, {}, auth_info);

                REQUIRE(res.size() == std::size_t(1));
                REQUIRE(res[0].has_value());
                REQUIRE_FALSE(probe_had_auth);
                REQUIRE(std::get<download::Buffer>(res[0].value().content).value == blob_body);
            }

            SECTION("200 OK anonymous registry")
            {
                bool any_auth_header = false;
                LoopbackHTTPServer server(
                    [&](const std::string& req) -> std::string
                    {
                        if (req.find("Authorization:") != std::string::npos)
                        {
                            any_auth_header = true;
                        }
                        if (req.starts_with("GET /v2/ "))
                        {
                            return http_response("200 OK", "", "");
                        }
                        if (req.starts_with("GET /v2/org/ch/noarch/repodata.json/manifests/latest "))
                        {
                            return http_response(
                                "200 OK",
                                "Content-Type: application/vnd.oci.image.manifest.v1+json\r\n",
                                manifest_body
                            );
                        }
                        if (req.starts_with(
                                "GET /v2/org/ch/noarch/repodata.json/blobs/sha256:abcdef0123456789 "
                            ))
                        {
                            return http_response(
                                "200 OK",
                                "Content-Type: application/json\r\n",
                                blob_body
                            );
                        }
                        return http_response("404 Not Found", "", "unexpected request");
                    }
                );

                download::mirror_map mirrors;
                mirrors.add_unique_mirror(
                    "anon-reg",
                    std::make_unique<download::OCIMirror>(
                        "http://127.0.0.1:" + std::to_string(server.port()),
                        "org/ch",
                        "pull"
                    )
                );

                download::Request request(
                    "repodata",
                    download::MirrorName("anon-reg"),
                    "noarch/repodata.json",
                    std::nullopt,
                    false,
                    true
                );
                download::MultiRequest dl_request{ std::vector{ std::move(request) } };
                download::MultiResult res = download::download(dl_request, mirrors, {}, {});

                REQUIRE(res.size() == std::size_t(1));
                REQUIRE(res[0].has_value());
                REQUIRE_FALSE(any_auth_header);
                REQUIRE(std::get<download::Buffer>(res[0].value().content).value == blob_body);
            }
        }
#endif
    }
}
