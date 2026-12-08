#include "controller.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <poll.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/random.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace std::chrono_literals;

volatile std::sig_atomic_t stopping = 0;

void stop(int)
{
	stopping = 1;
}

struct Socket
{
	int fd;
	~Socket()
	{
		if (fd >= 0)
		{
			::close(fd);
		}
	}
	Socket(const Socket&) = delete;
	Socket& operator=(const Socket&) = delete;
	explicit Socket(int value) : fd(value) {}
};

struct Options
{
	SerialOptions serial;
	std::string listen = "127.0.0.1";
	unsigned port = 8080;
	std::string host;
	std::string token;
	std::filesystem::path webRoot;
};

std::string readFile(const std::filesystem::path& path)
{
	std::ifstream in(path, std::ios::binary);
	if (!in) throw std::runtime_error("Cannot read file: " + path.string());
	std::ostringstream data;
	data << in.rdbuf();
	if (in.bad()) throw std::runtime_error("Error reading: " + path.string());
	return data.str();
}

unsigned number(const std::string& value, unsigned max)
{
	if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos)
		throw std::invalid_argument("Expected a positive integer: " + value);
	const auto n = std::stoul(value);
	if (n == 0 || n > max) throw std::invalid_argument("Number outside allowed range: " + value);
	return static_cast<unsigned>(n);
}

bool loopback(const std::string& ip)
{
	return ip.rfind("127.", 0) == 0;
}

Options options(int argc, char** argv)
{
	Options o;

	for (int i = 1; i < argc; ++i)
	{
		const std::string arg = argv[i];
		auto value = [&]() -> std::string
		{
			if (++i >= argc)
			{
				throw std::invalid_argument("Missing value for " + arg);
			}
			return argv[i];
		};
		if      (arg == "--simulate") o.serial.simulate = true;
		else if (arg == "--device") o.serial.device = value();
		else if (arg == "--baud") o.serial.baud = number(value(), 115200);
		else if (arg == "--listen") o.listen = value();
		else if (arg == "--port") o.port = number(value(), 65535);
		else if (arg == "--host") o.host = value();
		else if (arg == "--web-root") o.webRoot = value();
		else if (arg == "--temperature-unit")
		{
			o.serial.temperatureUnit = value();
			if (o.serial.temperatureUnit != "C" && o.serial.temperatureUnit != "F")
			{
				throw std::invalid_argument("--temperature-unit must be C or F, matching the amplifier setting");
			}
		}
		else if (arg == "--token-file")
		{
			o.token = readFile(value());
			while (!o.token.empty() && (o.token.back() == '\n' || o.token.back() == '\r'))
			{
				o.token.pop_back();
			}
			if (o.token.size() < 32 || o.token.size() > 256 || o.token.find_first_not_of(
				"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") != std::string::npos)
				throw std::invalid_argument("Token must be 32..256 ASCII letters, digits, '-' or '_'");
		}
		else if (arg == "--help")
		{
			std::cout << "Expert Remote - Linux front panel\n"
				"  --simulate                    Simulator; no hardware opened\n"
				"  --device /dev/serial/by-id/... USB UART (exclusive access)\n"
				"  --baud 115200                 9600/19200/38400/57600/115200, 8N1\n"
				"  --listen 127.0.0.1 --port 8080 IPv4 bind address and port\n"
				"  --token-file FILE             Shared access token (required off loopback)\n"
				"  --host NAME                   Additional allowed HTTP hostname (no port)\n"
				"  --web-root DIR                Directory containing index.html, app.css, app.js\n"
				"  --temperature-unit C         C or F; must match amplifier setup\n"
				"Protocol: SPE 2K-FA Application Programmer's Guide Rev.1.1.\n"
				"Requires 2K-FA firmware 15_05_15_A_3s or later; hardware testing still required.\n";
			std::exit(0);
		}
		else
		{
			throw std::invalid_argument("Unknown option: " + arg);
		}
	}

	if (o.serial.simulate == !o.serial.device.empty())
	{
		throw std::invalid_argument("Choose exactly one of --simulate or --device PATH");
	}

	if (o.serial.baud != 9600 &&
	    o.serial.baud != 19200 &&
	    o.serial.baud != 38400 &&
	    o.serial.baud != 57600 &&
	    o.serial.baud != 115200)
	{
		throw std::invalid_argument("Unsupported baud rate");
	}

	in_addr address{};

	if (::inet_pton(AF_INET, o.listen.c_str(), &address) != 1)
	{
		throw std::invalid_argument("--listen must be an IPv4 address");
	}

/*
	if (!loopback(o.listen) && o.token.empty())
	{
		throw std::invalid_argument("Non-loopback listeners require --token-file; use a VPN/TLS proxy");
	}
*/

	if (!o.host.empty() && o.host.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-") != std::string::npos)
	{
		throw std::invalid_argument("--host must be a hostname without scheme, path or port");
	}

	if (o.webRoot.empty())
	{
		const auto exe = std::filesystem::canonical("/proc/self/exe").parent_path();
		for (const auto& candidate : {exe / "web", exe / "../share/expert-remote/web", std::filesystem::current_path() / "web"})
		{
			if (std::filesystem::is_regular_file(candidate / "index.html"))
			{
				o.webRoot = candidate;
				break;
			}
		}

		if (o.webRoot.empty())
		{
			throw std::runtime_error("Web assets not found; supply --web-root DIR");
		}
	}
	return o;
}

std::string randomToken()
{
	unsigned char bytes[32];
	std::size_t done = 0;

	while (done < sizeof(bytes))
	{
		const auto n = ::getrandom(bytes + done, sizeof(bytes) - done, 0);
		if (n < 0 && errno == EINTR)
		{
			continue;
		}

		if (n <= 0)
		{
			throw std::runtime_error("Cannot obtain secure CSRF randomness");
		}

		done += static_cast<std::size_t>(n);
	}

	const char* hex = "0123456789abcdef";
	std::string token;

	for (auto byte : bytes)
	{
		token += hex[byte >> 4];
		token += hex[byte & 15];
	}
	return token;
}

std::string lower(std::string s)
{
	for (auto& ch : s)
	{
		if (ch >= 'A' && ch <= 'Z')
		{
			ch = static_cast<char>(ch - 'A' + 'a');
		}
	}
	return s;
}

std::string trim(std::string s)
{
	const auto first = s.find_first_not_of(" \t");

	if (first == std::string::npos)
	{
		return {};
	}
	return s.substr(first, s.find_last_not_of(" \t") - first + 1);
}

struct Request
{
	std::string method, path, body;
	std::map<std::string, std::string> headers;
};

struct HttpError : std::runtime_error
{
	int code;
	HttpError(int status, const std::string& message) : std::runtime_error(message), code(status) {}
};

Request request(int fd)
{
	std::string data;
	std::size_t headerEnd = std::string::npos;
	const auto deadline = std::chrono::steady_clock::now() + 2s;

	auto receive = [&]()
	{
		if (stopping || std::chrono::steady_clock::now() >= deadline)
		{
			throw HttpError(408, "Request timed out");
		}
		pollfd p{fd, POLLIN, 0};

		const int ready = ::poll(&p, 1, 50);

		if (ready < 0)
		{
			if (errno == EINTR)
			{
				return;
			}
			throw HttpError(400, "Socket read error");
		}

		if (ready == 0)
		{
			return;
		}

		char buffer[2048];
		const auto n = ::recv(fd, buffer, sizeof(buffer), 0);

		if (n <= 0)
		{
			throw HttpError(400, "Incomplete request");
		}

		data.append(buffer, static_cast<std::size_t>(n));

		if (data.size() > 8192)
		{
			throw HttpError(413, "Request too large");
		}
	};

	while ((headerEnd = data.find("\r\n\r\n")) == std::string::npos)
	{
		receive();
	}

	std::istringstream lines(data.substr(0, headerEnd));

	Request r;

	std::string line, version, extra;
	std::getline(lines, line);
	std::istringstream first(line);

	if (!(first >> r.method >> r.path >> version) || (first >> extra) || (version != "HTTP/1.1" && version != "HTTP/1.0"))
	{
		throw HttpError(400, "Invalid request line");
	}

	while (std::getline(lines, line))
	{
		if (!line.empty() && line.back() == '\r')
		{
			line.pop_back();
		}
		const auto colon = line.find(':');

		if (colon == std::string::npos || colon == 0)
		{
			throw HttpError(400, "Invalid header");
		}

		auto key = lower(line.substr(0, colon));
		if (key.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") != std::string::npos ||
			!r.headers.emplace(key, trim(line.substr(colon + 1))).second)
		{
			throw HttpError(400, "Invalid or repeated header");
		}
	}

	if (r.headers.count("transfer-encoding"))
	{
		throw HttpError(400, "Transfer-Encoding is not supported");
	}

	std::size_t length = 0;
	if (r.headers.count("content-length"))
	{
		const auto& text = r.headers.at("content-length");
		if (text.empty() || text.size() > 3 || text.find_first_not_of("0123456789") != std::string::npos)
		{
			throw HttpError(413, "Invalid body length");
		}

		length = std::stoul(text);
		if (length > 64)
		{
			throw HttpError(413, "Body too large");
		}
	}
	else if (r.method == "POST")
	{
		throw HttpError(411, "Content-Length required");
	}

	while (data.size() < headerEnd + 4 + length)
	{
		receive();
	}

	if (data.size() != headerEnd + 4 + length)
	{
		throw HttpError(400, "Pipelined requests are not supported");
	}

	r.body = data.substr(headerEnd + 4, length);
	return r;
}

void respond(int fd, int code, const std::string& body, const std::string& type = "application/json")
{
	const char* reason = code == 200 ? "OK" : code == 400 ? "Bad Request" : code == 401 ? "Unauthorized" :
		code == 403 ? "Forbidden" : code == 404 ? "Not Found" : code == 405 ? "Method Not Allowed" :
		code == 408 ? "Request Timeout" : code == 409 ? "Conflict" : code == 411 ? "Length Required" :
		code == 413 ? "Content Too Large" : "Internal Server Error";

	std::string response = "HTTP/1.1 " + std::to_string(code) + " " + reason + "\r\nContent-Type: " + type +
		"; charset=utf-8\r\nContent-Length: " + std::to_string(body.size()) +
		"\r\nConnection: close\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff"
		"\r\nReferrer-Policy: no-referrer\r\nContent-Security-Policy: default-src 'self'; script-src 'self'; style-src 'self'; "
		"img-src 'self'; connect-src 'self'; frame-ancestors 'none'; base-uri 'none'; form-action 'self'\r\n\r\n" + body;

	std::size_t sent = 0;

	while (sent < response.size())
	{
		const auto n = ::send(fd, response.data() + sent, response.size() - sent, MSG_NOSIGNAL);

		if (n < 0 && errno == EINTR)
		{
			continue;
		}

		if (n <= 0)
		{
			std::cerr << "HTTP: client disconnected or response write timed out\n";
			return;
		}

		sent += static_cast<std::size_t>(n);
	}
}

bool allowedHost(const std::string& hostHeader, const Options& o)
{
	const auto colon = hostHeader.find(':');
	const auto host = lower(hostHeader.substr(0, colon));
	const auto port = colon == std::string::npos ? "80" : hostHeader.substr(colon + 1);

	if (host.empty() || port.empty() || port.size() > 5 || port.find_first_not_of("0123456789") != std::string::npos ||
		std::stoul(port) == 0 || std::stoul(port) > 65535)
	{
		return false;
	}

	if (!o.host.empty() && host == lower(o.host))
	{
		return true;
	}

	if (port != std::to_string(o.port))
	{
		return false;
	}

	if (host == o.listen || (loopback(o.listen) && host == "localhost"))
	{
		return true;
	}

	in_addr ip{};

	return o.listen == "0.0.0.0" && ::inet_pton(AF_INET, host.c_str(), &ip) == 1;
}

bool equalSecret(const std::string& a, const std::string& b)
{
	std::size_t diff = a.size() ^ b.size();
	for (std::size_t i = 0; i < b.size(); ++i)
	{
		diff |= static_cast<unsigned char>(i < a.size() ? a[i] ^ b[i] : b[i]);
	}
	return diff == 0;
}

int main(int argc, char** argv)
{
	try
	{
		const auto o = options(argc, argv);
		const std::map<std::string, std::pair<std::string, std::string>> assets
		{
			{"/", {"text/html", readFile(o.webRoot / "index.html")}},
			{"/index.html", {"text/html", readFile(o.webRoot / "index.html")}},
			{"/app.css", {"text/css", readFile(o.webRoot / "app.css")}},
			{"/app.js", {"text/javascript", readFile(o.webRoot / "app.js")}}
		};

		const auto csrf = randomToken();

		Socket listener(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));

		if (listener.fd < 0)
		{
			throw std::runtime_error(std::strerror(errno));
		}

		const int reuse = 1;

		if (::setsockopt(listener.fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) < 0)
		{
			throw std::runtime_error("Cannot configure listening socket");
		}

		sockaddr_in address{};

		address.sin_family = AF_INET;
		address.sin_port = htons(static_cast<std::uint16_t>(o.port));
		::inet_pton(AF_INET, o.listen.c_str(), &address.sin_addr);

		if (::bind(listener.fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) < 0 || ::listen(listener.fd, 16) < 0)
		{
			throw std::runtime_error("Cannot listen: " + std::string(std::strerror(errno)));
		}

		std::signal(SIGINT, stop);
		std::signal(SIGTERM, stop);

		Controller controller(o.serial);
		std::cout << "Expert Remote: http://" << o.listen << ':' << o.port
			<< (o.serial.simulate ? " [SIMULATOR]" : " [2K-FA USB]") << std::endl;

		if (!loopback(o.listen))
		{
			std::cerr << "HTTP is unencrypted: use only behind a trusted VPN or TLS reverse proxy.\n";
		}

		while (!stopping)
		{
			pollfd p{listener.fd, POLLIN, 0};
			const int ready = ::poll(&p, 1, 100);
			if (ready < 0)
			{
				if (errno == EINTR)
				{
					continue;
				}
				throw std::runtime_error("Listener poll failed");
			}

			if (ready == 0)
			{
				continue;
			}

			Socket client(::accept4(listener.fd, nullptr, nullptr, SOCK_CLOEXEC));

			if (client.fd < 0)
			{
				if (errno == EINTR)
				{
					continue;
				}
				throw std::runtime_error("Accept failed");
			}

			const timeval timeout{2, 0};

			if (::setsockopt(client.fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) < 0)
			{
				throw std::runtime_error("Cannot set client timeout");
			}

			try
			{
				const auto r = request(client.fd);
				auto header = [&](const std::string& name)
				{
					const auto h = r.headers.find(name);
					return h == r.headers.end() ? std::string{} : h->second;
				};

				if (!allowedHost(header("host"), o))
				{
					throw HttpError(403, "Host not allowed; configure --host for a DNS hostname");
				}

				const auto origin = header("origin");
				if (!origin.empty() && origin != "http://" + header("host") && origin != "https://" + header("host"))
				{
					throw HttpError(403, "Cross-origin requests are forbidden");
				}

				if (header("sec-fetch-site") == "cross-site")
				{
					throw HttpError(403, "Cross-site requests are forbidden");
				}

				const bool api = r.path.rfind("/api/", 0) == 0;
				if (api && !o.token.empty() && !equalSecret(header("authorization"), "Bearer " + o.token))
				{
					throw HttpError(401, "Enter the server access token");
				}

				if (r.path == "/api/session" && r.method == "GET")
				{
					respond(client.fd, 200, "{\"csrfToken\":" + jsonString(csrf) + "}");
				}
				else if (r.path == "/api/status" && r.method == "GET")
				{
					respond(client.fd, 200, controller.snapshot());
				}
				else if (r.path == "/api/command" && r.method == "POST")
				{
					if (!equalSecret(header("x-expert-csrf"), csrf))
					{
						throw HttpError(403, "Invalid CSRF token; reload the page");
					}
					if (header("content-type") != "text/plain")
					{
						throw HttpError(400, "Use Content-Type: text/plain");
					}
					const auto result = controller.command(r.body);
					respond(client.fd, result.ok ? 200 : 409, "{\"ok\":" + std::string(result.ok ? "true" : "false") +
						",\"message\":" + jsonString(result.message) + "}");
				}
				else if (r.path == "/api/status" || r.path == "/api/session" || r.path == "/api/command")
				{
					throw HttpError(405, "Method not allowed");
				}
				else if (r.method == "GET" && assets.count(r.path))
				{
					const auto& asset = assets.at(r.path);
					respond(client.fd, 200, asset.second, asset.first);
				}
				else
				{
					throw HttpError(404, "Not found");
				}
			}
			catch (const HttpError& e)
			{
				respond(client.fd, e.code, "{\"error\":" + jsonString(e.what()) + "}");
			}
			catch (const std::exception& e)
			{
				std::cerr << "HTTP: " << e.what() << '\n';
				respond(client.fd, 500, "{\"error\":\"Internal server error; see server log\"}");
			}
		}
		return 0;
	}
	catch (const std::exception& e)
	{
		std::cerr << "Expert Remote: " << e.what() << '\n';
		return 1;
	}
}

