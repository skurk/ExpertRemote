#include "controller.hpp"

#include <cerrno>
#include <cctype>
#include <cstring>
#include <fcntl.h>
#include <iomanip>
#include <iostream>
#include <poll.h>
#include <sstream>
#include <stdexcept>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

namespace expert {
namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

bool selectedExit(const Bytes& cells) {
	constexpr std::array<std::uint8_t, 4> exitText{0x25, 0x38, 0x29, 0x34};
	for (std::size_t row = 0; row < 8; ++row) {
		for (std::size_t col = 0; col + exitText.size() <= 40; ++col) {
			bool match = true;
			for (std::size_t i = 0; i < exitText.size(); ++i) {
				if (cells[row * 40 + col + i] != exitText[i] || !(cells[320 + col + i] & (1u << row))) {
					match = false; break;
				}
			}
			if (match) return true;
		}
	}
	return false;
}

bool tuningScreenActive(const std::string& text) {
	std::string normalized;
	for (const unsigned char ch : text) {
		if (std::isspace(ch)) {
			if (!normalized.empty() && normalized.back() != ' ') normalized += ' ';
		} else {
			normalized += static_cast<char>(std::toupper(ch));
		}
	}
	return normalized.find("STORING DATA") == std::string::npos &&
		(normalized.find("WAIT FOR POWER") != std::string::npos ||
			normalized.find("TUNING") != std::string::npos);
}

class SerialPort {
public:
	explicit SerialPort(const SerialOptions& options) {
		fd_ = ::open(options.device.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
		if (fd_ < 0) fail("Open " + options.device);
		try {
			if (::ioctl(fd_, TIOCEXCL) < 0) fail("Acquire exclusive serial access");
			termios config{};
			if (::tcgetattr(fd_, &config) < 0) fail("Read serial configuration");
			::cfmakeraw(&config);
			config.c_cflag &= ~(PARENB | CSTOPB | CSIZE | CRTSCTS | HUPCL);
			config.c_cflag |= CS8 | CLOCAL | CREAD;
			speed_t speed;
			switch (options.baud) {
			case 9600: speed = B9600; break;
			case 19200: speed = B19200; break;
			case 38400: speed = B38400; break;
			case 57600: speed = B57600; break;
			case 115200: speed = B115200; break;
			default: throw std::invalid_argument("Unsupported serial baud rate");
			}
			if (::cfsetispeed(&config, speed) < 0 || ::cfsetospeed(&config, speed) < 0 ||
				::tcsetattr(fd_, TCSANOW, &config) < 0) fail("Configure serial port");
			if (::tcflush(fd_, TCIOFLUSH) < 0) fail("Flush serial port");
		} catch (...) {
			::ioctl(fd_, TIOCNXCL);
			::close(fd_); fd_ = -1; throw;
		}
	}
	~SerialPort() {
		if (fd_ >= 0) {
			if (::ioctl(fd_, TIOCNXCL) < 0) std::cerr << "Serial: failed to release exclusive access: " << std::strerror(errno) << '\n';
			::close(fd_);
		}
	}
	void send(const Bytes& data) {
		std::size_t offset = 0;
		const auto deadline = Clock::now() + 500ms;
		while (offset < data.size()) {
			const auto sent = ::write(fd_, data.data() + offset, data.size() - offset);
			if (sent > 0) { offset += static_cast<std::size_t>(sent); continue; }
			if (sent < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) fail("Write serial port");
			if (Clock::now() >= deadline) throw std::runtime_error("Serial write timed out; command outcome unknown");
			pollfd p{fd_, POLLOUT, 0};
			if (::poll(&p, 1, 20) < 0 && errno != EINTR) fail("Poll serial writer");
		}
	}
	Bytes receive() {
		pollfd p{fd_, POLLIN, 0};
		const int ready = ::poll(&p, 1, 20);
		if (ready < 0) { if (errno == EINTR) return {}; fail("Poll serial reader"); }
		if (p.revents & (POLLERR | POLLHUP | POLLNVAL)) throw std::runtime_error("USB serial device disconnected");
		if (!(p.revents & POLLIN)) return {};
		Bytes data(512);
		const auto count = ::read(fd_, data.data(), data.size());
		if (count < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return {};
			fail("Read serial port");
		}
		if (count == 0) throw std::runtime_error("Serial device reached end of stream");
		data.resize(static_cast<std::size_t>(count));
		return data;
	}
private:
	[[noreturn]] static void fail(const std::string& action) {
		throw std::runtime_error(action + ": " + std::strerror(errno));
	}
	int fd_ = -1;
};
}

Controller::Controller(SerialOptions options) : options_(std::move(options)), worker_(&Controller::run, this) {}
Controller::~Controller() { stop_ = true; if (worker_.joinable()) worker_.join(); }

void Controller::publishError(const std::string& error) {
	std::lock_guard<std::mutex> lock(mutex_);
	if (error_ != error) std::cerr << "Amplifier: " << error << '\n';
	error_ = error;
}

std::string Controller::snapshot() const {
	std::lock_guard<std::mutex> lock(mutex_);
	const bool seen = lastStatus_ != Clock::time_point{};
	const auto age = seen ? std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - lastStatus_).count() : -1;
	const bool live = seen && age < 2500 && (!options_.simulate || simPower_);
	return "{\"simulated\":" + std::string(options_.simulate ? "true" : "false") +
		",\"connected\":" + (live ? "true" : "false") +
		",\"ageMs\":" + std::to_string(age) +
		",\"powerOnSupported\":" + (options_.simulate ? "true" : "false") +
		",\"tuningMonitoring\":" + (live && tuningMonitoring_ ? "true" : "false") +
		",\"tuningActive\":" + (live && tuningMonitoring_ && error_.empty() && tuningScreenActive(lcdText_) ? "true" : "false") +
		",\"temperatureUnit\":" + jsonString(options_.temperatureUnit) +
		",\"protocol\":\"SPE Expert Application Programmer's Guide Rev.1.1\",\"error\":" +
		jsonString(live ? error_ : (error_.empty() ? "No recent amplifier status" : error_)) +
		",\"parserErrors\":" + std::to_string(parserErrors_) + ",\"lcdText\":" +
		(lcdText_.empty() ? "null" : jsonString(lcdText_)) + ",\"lcdAttributes\":" +
		(lcdAttributes_.empty() ? "null" : jsonString(lcdAttributes_)) + ",\"status\":" +
		(seen ? statusJson(status_) : "null") + "}";
}

std::string Controller::blockReason(const std::string& name, Clock::time_point now) const {
	if (!options_.simulate && !serialOpen_) return "Serial device unavailable; command not queued";
	if (name != "on" && (lastStatus_ == Clock::time_point{} || now - lastStatus_ >= 2500ms ||
		(options_.simulate && !simPower_))) return "No live amplifier status; command not sent";
	if ((name == "tune" || (name == "operate" && !status_.operate())) && status_.alarm != 'N')
		return "Amplifier alarm active; command not sent";
	if ((name == "tune" || (name == "operate" && !status_.operate())) && status_.antenna == 0)
		return "No antenna selected; command not sent";
	if (name == "tune" && status_.operate()) return "Select STANDBY before starting tuning; key not sent";
	return {};
}

CommandResult Controller::command(const std::string& name) {
	if (!keyCode(name) && name != "on") return {false, "Unknown front-panel command"};
	if (name == "on" && !options_.simulate)
		return {false, "The published Expert USB protocol has no ON command; power on locally"};
	auto job = std::make_shared<Job>();
	job->name = name; job->expires = Clock::now() + 2500ms;
	auto result = job->result.get_future();
	{
		std::lock_guard<std::mutex> lock(mutex_);
		const auto now = Clock::now();
		const auto blocked = blockReason(name, now);
		if (!blocked.empty()) {
			if (name == "tune") std::cerr << "TUNE not sent: " << blocked << '\n';
			return {false, blocked};
		}
		if (busy_ || now - lastCommand_ < 250ms) {
			if (name == "tune") std::cerr << "TUNE not sent: controller busy or rate limited\n";
			return {false, "Busy; wait before pressing another key"};
		}
		lastCommand_ = now; busy_ = true; queued_ = job;
	}
	const bool screenKey = name == "set" || name == "left" || name == "right";
	if (result.wait_for(screenKey ? 4s : 3s) != std::future_status::ready) {
		std::lock_guard<std::mutex> lock(mutex_);
		if (queued_ == job) { queued_.reset(); busy_ = false; }
		return {false, "Command timed out; outcome unknown. Check the panel before retrying"};
	}
	return result.get();
}

void Controller::simulate(const std::shared_ptr<Job>& job) {
	std::lock_guard<std::mutex> lock(mutex_);
	const auto& name = job->name;
	if (name == "on") simPower_ = true;
	else if (name == "off") simPower_ = false;
	else if (name == "operate") status_.operating = !status_.operating;
	else if (name == "input") status_.input = 3 - status_.input;
	else if (name == "antenna") status_.antenna = status_.antenna % 6 + 1;
	else if (name == "band-up" || name == "band-down") status_.band = (status_.band + (name == "band-up" ? 1 : 10)) % 11;
	else if (name == "power") status_.powerLevel = status_.powerLevel == 'H' ? 'M' : status_.powerLevel == 'M' ? 'L' : 'H';
	status_ = decodeStatus(encodeStatus(status_));
	lastStatus_ = Clock::now(); error_ = simPower_ ? "" : "Simulator powered off";
	busy_ = false;
	job->result.set_value({true, "Simulated key press; no hardware connected"});
}

void Controller::run() {
	if (options_.simulate) {
		while (!stop_) {
			std::shared_ptr<Job> job;
			{
				std::lock_guard<std::mutex> lock(mutex_);
				job = std::move(queued_);
				if (simPower_) { lastStatus_ = Clock::now(); error_.clear(); }
			}
			if (job) simulate(job);
			std::this_thread::sleep_for(20ms);
		}
		return;
	}
	std::unique_ptr<SerialPort> port;
	std::shared_ptr<Job> pending;
	PacketParser parser;
	auto nextOpen = Clock::now();
	auto nextPoll = Clock::now();
	auto deadline = Clock::time_point{};
	bool pollOutstanding = false;
	bool screenKey = false;
	bool screenKeyEchoReceived = false;
	bool screenReceived = false;
	bool refreshOutstanding = false;
	bool refreshExit = false;
	bool refreshFailed = false;
	unsigned refreshAttempts = 0;
	auto nextRefresh = Clock::time_point{};
	bool tuningPollActive = false;
	bool tuningPollOutstanding = false;
	bool tuningScreenSeen = false;
	auto tuningStartupUntil = Clock::time_point{};
	auto nextTuningPoll = Clock::time_point{};
	auto tuningPollSentAt = Clock::time_point{};
	auto tuneStatusStarted = Clock::time_point{};
	auto tuneStatusUntil = Clock::time_point{};
	Bytes lastTuneStatus;
	unsigned tuneStatusSamples = 0;
	Bytes lastTuningScreen;
	unsigned tuningScreensLogged = 0;
	Bytes screenResponse;
	std::size_t screenResponseBytes = 0;
	std::optional<std::uint8_t> expectedEcho;
	auto logScreenResponse = [&]() {
		std::ostringstream out;
		out << pending->name << " response: " << screenResponseBytes << " bytes";
		if (screenResponseBytes > screenResponse.size()) out << " (first " << screenResponse.size() << " shown)";
		out << ':' << std::hex << std::setfill('0');
		for (const auto byte : screenResponse) out << ' ' << std::setw(2) << static_cast<unsigned>(byte);
		std::cerr << out.str() << '\n';
	};
	auto finish = [&](CommandResult result) {
		if (pending) {
			pending->result.set_value(std::move(result)); pending.reset();
			std::lock_guard<std::mutex> lock(mutex_); busy_ = false;
		}
	};
	while (!stop_) {
		try {
			if (!port) {
				if (Clock::now() < nextOpen) { std::this_thread::sleep_for(20ms); continue; }
				nextOpen = Clock::now() + 2s;
				port = std::make_unique<SerialPort>(options_);
				parser.reset(); nextPoll = Clock::now(); pollOutstanding = false; screenKey = false; expectedEcho.reset();
				refreshOutstanding = false; nextRefresh = {}; refreshAttempts = 0;
				tuningPollActive = false; tuningPollOutstanding = false; nextTuningPoll = {}; tuneStatusUntil = {};
				std::lock_guard<std::mutex> lock(mutex_); serialOpen_ = true; tuningMonitoring_ = false;
			}
			if (tuneStatusUntil != Clock::time_point{} && Clock::now() >= tuneStatusUntil && !pollOutstanding) {
				std::cerr << "TUNE STATUS: 10-second capture complete; " << tuneStatusSamples << " valid samples\n";
				tuneStatusUntil = {};
				std::lock_guard<std::mutex> lock(mutex_); tuningMonitoring_ = tuningPollActive;
			}
			if (!pending && !pollOutstanding) {
				std::lock_guard<std::mutex> lock(mutex_);
				pending = std::move(queued_);
			}
			if (pending && deadline == Clock::time_point{}) {
				std::string blocked;
				{
					std::lock_guard<std::mutex> lock(mutex_);
					blocked = Clock::now() >= pending->expires ? "Queued command expired; key not sent" : blockReason(pending->name, Clock::now());
				}
				if (!blocked.empty()) {
					if (pending->name == "tune") std::cerr << "TUNE not sent: " << blocked << '\n';
					finish({false, blocked});
				} else {
					screenKey = pending->name == "set" || pending->name == "left" || pending->name == "right";
					tuningPollActive = pending->name == "tune";
					tuningPollOutstanding = false; tuningScreenSeen = false; tuningStartupUntil = {};
					tuneStatusUntil = {}; lastTuneStatus.clear(); tuneStatusSamples = 0;
					if (tuningPollActive) { lastTuningScreen.clear(); tuningScreensLogged = 0; }
					nextTuningPoll = {};
					nextRefresh = {}; refreshAttempts = 0;
					{
						std::lock_guard<std::mutex> lock(mutex_);
						lcdText_.clear(); lcdAttributes_.clear(); tuningMonitoring_ = tuningPollActive;
					}
					expectedEcho = *keyCode(pending->name);
					if (screenKey) {
						screenKeyEchoReceived = false; screenReceived = false; screenResponse.clear(); screenResponseBytes = 0;
						port->send(frame({*expectedEcho}));
					} else {
						port->send(frame({*expectedEcho}));
						if (tuningPollActive) std::cerr << "TUNE sent: 55 55 55 01 09 09; waiting for echo before LCD requests\n";
						else port->send(frame({0x90}));
					}
					pollOutstanding = true;
					deadline = Clock::now() + (screenKey ? 1s : 900ms); nextPoll = Clock::now() + 500ms;
				}
			}
			if (!pending && !pollOutstanding && nextRefresh != Clock::time_point{} && Clock::now() >= nextRefresh) {
				nextRefresh = {}; ++refreshAttempts;
				port->send(frame({0x80}));
				refreshOutstanding = true; pollOutstanding = true; deadline = Clock::now() + 1s;
			}
			if (!pending && !pollOutstanding && tuningPollActive && nextTuningPoll != Clock::time_point{} &&
				Clock::now() >= nextTuningPoll && Clock::now() < nextPoll) {
				tuningPollSentAt = Clock::now();
				nextTuningPoll = {};
				port->send(frame({0x80}));
				refreshOutstanding = true; tuningPollOutstanding = true; pollOutstanding = true; deadline = Clock::now() + 1s;
			}
			if (!pending && !pollOutstanding && Clock::now() >= nextPoll) {
				port->send(frame({0x90})); pollOutstanding = true;
				deadline = Clock::now() + 900ms;
				nextPoll = Clock::now() + (tuningPollActive || Clock::now() < tuneStatusUntil ? 100ms : 500ms);
			}
			const auto data = port->receive();
			if (screenKey) {
				screenResponseBytes += data.size();
				for (const auto byte : data) {
					if (screenResponse.size() == 1024) break;
					screenResponse.push_back(byte);
				}
			}
			for (const auto& packet : parser.feed(data.data(), data.size())) {
				if (packet.size() == 360) {
					if (screenKey && screenKeyEchoReceived) screenReceived = true;
					const auto text = decodeLcdText(packet);
					const bool storing = text.find("STORING DATA!") != std::string::npos;
					if (screenKey && screenKeyEchoReceived && pending->name == "set" && storing) {
						refreshExit = text.find("SETUP OPTIONS") != std::string::npos && selectedExit(packet);
						refreshAttempts = 0; nextRefresh = Clock::now() + 500ms;
					}
					const bool isTuningPoll = tuningPollOutstanding;
					const bool tuningComplete = isTuningPoll && text.find("STORING DATA") != std::string::npos;
					const bool activeTuningScreen = isTuningPoll && !tuningComplete && tuningScreenActive(text);
					if (isTuningPoll && packet != lastTuningScreen && tuningScreensLogged < 100) {
						lastTuningScreen = packet; ++tuningScreensLogged;
						const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - tuneStatusStarted).count();
						std::ostringstream out;
						out << "TUNE LCD " << tuningScreensLogged << " +" << elapsed << " ms:\n" << text << "\nLCD bytes:" << std::hex << std::setfill('0');
						for (const auto byte : packet) out << ' ' << std::setw(2) << static_cast<unsigned>(byte);
						std::cerr << out.str() << '\n';
						if (tuningScreensLogged == 100) std::cerr << "TUNE LCD logging limit reached\n";
					}
					const bool normalTuningScreen = isTuningPoll && !activeTuningScreen &&
						text.find("EXPERT") != std::string::npos && text.find("Solid State") != std::string::npos &&
						text.find("Fully Automatic") != std::string::npos;
					const bool finishedRefresh = refreshOutstanding && !isTuningPoll && !storing;
					if (isTuningPoll) {
						tuningPollOutstanding = false; refreshOutstanding = false; pollOutstanding = false; deadline = {};
						refreshFailed = false;
						if (activeTuningScreen) tuningScreenSeen = true;
						const bool observationExpired = Clock::now() - tuneStatusStarted >= 60s;
						if (!tuningComplete && !observationExpired && (tuningScreenSeen || Clock::now() < tuningStartupUntil)) {
							nextTuningPoll = tuningPollSentAt + 100ms;
							if (nextTuningPoll < Clock::now()) nextTuningPoll = Clock::now();
						} else {
							tuningPollActive = false; nextTuningPoll = {}; nextPoll = Clock::now();
							if (tuningComplete) {
								std::cerr << "TUNE LCD: STORING DATA received; tuning done, restoring main display\n";
							} else if (observationExpired) {
								refreshFailed = true;
								publishError("TUNE screen observation reached 60 seconds without STORING DATA; outcome unknown. Check the PA display before retrying");
							} else {
								std::cerr << "TUNE LCD: startup observation ended without recognized activity; restoring main display\n";
							}
						}
					} else if (refreshOutstanding) {
						refreshOutstanding = false; pollOutstanding = false; deadline = {}; nextPoll = Clock::now();
						if (storing && refreshAttempts < 10) nextRefresh = Clock::now() + 500ms;
						else if (storing) {
							refreshFailed = true;
							publishError("LCD still reports storing data; screen refresh stopped. Check the amplifier");
						} else refreshFailed = false;
					} else if (screenKey && screenKeyEchoReceived) refreshFailed = false;
					std::ostringstream attributes;
					attributes << std::hex << std::setfill('0');
					for (std::size_t i = 320; i < 360; ++i) attributes << std::setw(2) << static_cast<unsigned>(packet[i]);
					std::lock_guard<std::mutex> lock(mutex_);
					if (isTuningPoll) tuningMonitoring_ = tuningPollActive || Clock::now() < tuneStatusUntil;
					if ((isTuningPoll && !tuningPollActive) || normalTuningScreen || (finishedRefresh && refreshExit && text.find("SETUP OPTIONS") == std::string::npos && text.find("[SET]") == std::string::npos)) {
						lcdText_.clear(); lcdAttributes_.clear();
					} else {
						lcdText_ = text; lcdAttributes_ = attributes.str();
					}
				} else if (packet.size() == 67) {
					const auto decoded = decodeStatus(packet);
					if (Clock::now() < tuneStatusUntil) {
						++tuneStatusSamples;
						if (packet != lastTuneStatus) {
							const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - tuneStatusStarted).count();
							std::cerr << "TUNE STATUS +" << elapsed << " ms sample " << tuneStatusSamples
								<< ": " << std::string(packet.begin(), packet.end()) << '\n';
							lastTuneStatus = packet;
						}
					}
					{
						std::lock_guard<std::mutex> lock(mutex_);
						status_ = decoded; lastStatus_ = Clock::now();
						if (!refreshFailed) error_.clear();
					}
					if (!screenKey && !refreshOutstanding && !(pending && pending->name == "tune")) {
						finish({true, "Amplifier returned status after key press"});
						pollOutstanding = false; deadline = {};
						if (!tuningPollActive && Clock::now() >= tuneStatusUntil) nextPoll = Clock::now() + 500ms;
					}
				} else if (screenKey) {
					if (expectedEcho && packet[0] == *expectedEcho) {
						screenKeyEchoReceived = true; expectedEcho.reset();
						port->send(frame({0x80}));
					} else publishError("Unexpected response to menu key; outcome unknown");
				} else if (refreshOutstanding && packet[0] == 0x80) {
					// The screen request may be echoed before its data.
				} else if (expectedEcho && packet[0] == *expectedEcho) {
					if (*expectedEcho == 0x09 && tuningPollActive) {
						std::cerr << "TUNE: matching key echo received; watching LCD transitions for ten seconds\n";
						tuneStatusStarted = Clock::now(); tuneStatusUntil = tuneStatusStarted + 10s;
						tuningStartupUntil = tuneStatusUntil;
						nextTuningPoll = tuneStatusStarted;
						nextPoll = tuneStatusStarted + 50ms;
						std::cerr << "TUNE STATUS: polling 0x90 every 100 ms for 10 seconds, then while LCD tuning remains active\n";
						pollOutstanding = false;
					}
					expectedEcho.reset();
					finish({true, "Amplifier echoed key code; verify resulting state in telemetry"});
					if (!pollOutstanding) deadline = {};
				} else if (!(pollOutstanding && packet[0] == 0x90)) {
					const std::string error = "Unexpected or mismatched command echo; command outcome unknown";
					publishError(error); finish({false, error});
					if (!pollOutstanding) deadline = {};
				}
			}
			{
				std::lock_guard<std::mutex> lock(mutex_); parserErrors_ = parser.errors();
			}
			if (deadline != Clock::time_point{} && Clock::now() >= deadline) {
				if (screenKey) {
					logScreenResponse();
					const std::string name = pending->name;
					const std::string message = !screenKeyEchoReceived
						? name + " key sent without an echo; outcome unknown. Check the amplifier before retrying"
						: !screenReceived ? "Amplifier echoed " + name + " key, but no LCD screen was decoded. Check the amplifier before retrying"
						: "Amplifier echoed " + name + " key and returned an unverified LCD screen";
					if (!screenKeyEchoReceived || !screenReceived) publishError(message);
					finish({screenKeyEchoReceived && screenReceived, message});
					screenKey = false; pollOutstanding = false; deadline = {}; nextPoll = Clock::now();
					continue;
				}
				if (refreshOutstanding) {
					if (tuningPollOutstanding) {
						tuningPollActive = false; tuningPollOutstanding = false; nextTuningPoll = {};
						refreshOutstanding = false; refreshFailed = true; pollOutstanding = false; deadline = {}; nextPoll = Clock::now();
						parser.reset();
						{ std::lock_guard<std::mutex> lock(mutex_); lcdText_.clear(); lcdAttributes_.clear(); tuningMonitoring_ = false; }
						publishError("Tuning LCD poll timed out; rapid polling stopped. Check the amplifier display");
						continue;
					}
					refreshOutstanding = false; refreshFailed = true; pollOutstanding = false; deadline = {}; nextPoll = Clock::now();
					parser.reset();
					publishError("LCD refresh timed out after storing data; screen may be stale. Check the amplifier");
					continue;
				}
				if (pending) {
					publishError("No command acknowledgement; outcome unknown. Do not retry blindly");
					finish({false, "No command acknowledgement; outcome unknown. Check amplifier before retrying"});
				} else publishError("No valid STATUS response; check power, device, baud and protocol compatibility");
				// Quarantine late replies, then flush on reopen before accepting another key press.
				port.reset(); pollOutstanding = false; deadline = {}; nextOpen = Clock::now() + 2s;
				std::lock_guard<std::mutex> lock(mutex_);
				lastStatus_ = {}; serialOpen_ = false; tuningMonitoring_ = false;
				if (queued_) { queued_->result.set_value({false, "Status poll timed out; key was not sent"}); queued_.reset(); busy_ = false; }
			}
		} catch (const std::exception& e) {
			if (screenKey) { logScreenResponse(); screenKey = false; }
			refreshOutstanding = false; nextRefresh = {};
			tuningPollActive = false; tuningPollOutstanding = false; nextTuningPoll = {};
			publishError(e.what()); finish({false, e.what()});
			port.reset(); pollOutstanding = false; deadline = {}; nextOpen = Clock::now() + 2s;
			std::lock_guard<std::mutex> lock(mutex_);
			lastStatus_ = {}; serialOpen_ = false; tuningMonitoring_ = false;
			if (queued_) { queued_->result.set_value({false, e.what()}); queued_.reset(); busy_ = false; }
		}
	}
	finish({false, "Server stopping"});
	std::lock_guard<std::mutex> lock(mutex_);
	if (queued_) queued_->result.set_value({false, "Server stopping"});
}
}
