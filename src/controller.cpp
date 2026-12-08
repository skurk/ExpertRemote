#include "controller.hpp"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <poll.h>
#include <stdexcept>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

class SerialPort
{
	public:
		explicit SerialPort(const SerialOptions& options)
		{
			fd_ = ::open(options.device.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);

			if (fd_ < 0)
			{
				fail("Open " + options.device);
			}

			try
			{
				if (::ioctl(fd_, TIOCEXCL) < 0)
				{
					fail("Acquire exclusive serial access");
				}

			termios config{};

			if (::tcgetattr(fd_, &config) < 0)
			{
				fail("Read serial configuration");
			}
			::cfmakeraw(&config);
			config.c_cflag &= ~(PARENB | CSTOPB | CSIZE | CRTSCTS | HUPCL);
			config.c_cflag |= CS8 | CLOCAL | CREAD;
			speed_t speed;

			switch (options.baud)
			{
				case 9600:
					speed = B9600;
					break;
				case 19200:
					speed = B19200;
					break;
				case 38400:
					speed = B38400;
					break;
				case 57600:
					speed = B57600;
					break;
				case 115200:
					speed = B115200;
					break;
				default:
					throw std::invalid_argument("Unsupported serial baud rate");
					break;
			}

			if (::cfsetispeed(&config, speed) < 0 || ::cfsetospeed(&config, speed) < 0 ||
				::tcsetattr(fd_, TCSANOW, &config) < 0)
			{
				fail("Configure serial port");
			}

			if (::tcflush(fd_, TCIOFLUSH) < 0)
			{
				fail("Flush serial port");
			}
		}
		catch (...)
		{
			::ioctl(fd_, TIOCNXCL);
			::close(fd_);
			fd_ = -1;
			throw;
		}
	}

	~SerialPort()
	{
		if (fd_ >= 0)
		{
			if (::ioctl(fd_, TIOCNXCL) < 0)
			{
				std::cerr << "Serial: failed to release exclusive access: " << std::strerror(errno) << '\n';
			}
			::close(fd_);
		}
	}

	void send(const Bytes& data)
	{
		std::size_t offset = 0;
		const auto deadline = Clock::now() + 500ms;

		while (offset < data.size())
		{
			const auto sent = ::write(fd_, data.data() + offset, data.size() - offset);

			if (sent > 0)
			{
				offset += static_cast<std::size_t>(sent);
				continue;
			}

			if (sent < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
			{
				fail("Write serial port");
			}

			if (Clock::now() >= deadline)
			{
				throw std::runtime_error("Serial write timed out; command outcome unknown");
			}

			pollfd p{fd_, POLLOUT, 0};
			if (::poll(&p, 1, 20) < 0 && errno != EINTR)
			{
				fail("Poll serial writer");
			}
		}
	}

	Bytes receive()
	{
		pollfd p{fd_, POLLIN, 0};
		const int ready = ::poll(&p, 1, 20);

		if (ready < 0)
		{
			if (errno == EINTR)
			{
				return {};
			}
			fail("Poll serial reader");
		}

		if (p.revents & (POLLERR | POLLHUP | POLLNVAL))
		{
			throw std::runtime_error("USB serial device disconnected");
		}

		if (!(p.revents & POLLIN))
		{
			return {};
		}

		Bytes data(512);
		const auto count = ::read(fd_, data.data(), data.size());

		if (count < 0)
		{
			if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
			{
				return {};
			}
			fail("Read serial port");
		}

		if (count == 0)
		{
			throw std::runtime_error("Serial device reached end of stream");
		}

		data.resize(static_cast<std::size_t>(count));
		return data;
	}

	private:
		[[noreturn]] static void fail(const std::string& action) {
			throw std::runtime_error(action + ": " + std::strerror(errno));
		}
		int fd_ = -1;
};

Controller::Controller(SerialOptions options) : options_(std::move(options)), worker_(&Controller::run, this) {}

Controller::~Controller()
{
	stop_ = true;
	if (worker_.joinable())
	{
		worker_.join();
	}
}

void Controller::publishError(const std::string& error)
{
	std::lock_guard<std::mutex> lock(mutex_);
	if (error_ != error)
	{
		std::cerr << "Amplifier: " << error << '\n';
	}
	error_ = error;
}

std::string Controller::snapshot() const
{
	std::lock_guard<std::mutex> lock(mutex_);
	const bool seen = lastStatus_ != Clock::time_point{};
	const auto age = seen ? std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - lastStatus_).count() : -1;
	const bool live = seen && age < 2500 && (!options_.simulate || simPower_);
	return "{\"simulated\":" + std::string(options_.simulate ? "true" : "false") +
		",\"connected\":" + (live ? "true" : "false") +
		",\"ageMs\":" + std::to_string(age) +
		",\"powerOnSupported\":" + (options_.simulate ? "true" : "false") +
		",\"temperatureUnit\":" + jsonString(options_.temperatureUnit) +
		",\"protocol\":\"SPE 2K-FA Application Programmer's Guide Rev.1.1\",\"error\":" +
		jsonString(live ? error_ : (error_.empty() ? "No recent amplifier status" : error_)) +
		",\"parserErrors\":" + std::to_string(parserErrors_) + ",\"status\":" +
		(seen ? statusJson(status_) : "null") + "}";
}

std::string Controller::blockReason(const std::string& name, Clock::time_point now) const
{
	if (!options_.simulate && !serialOpen_)
	{
		return "Serial device unavailable; command not queued";
	}

	if (name != "on" && (lastStatus_ == Clock::time_point{} || now - lastStatus_ >= 2500ms ||
		(options_.simulate && !simPower_)))
	{
		return "No live amplifier status; command not sent";
	}

	if ((name == "tune" || (name == "operate" && !status_.operate())) && status_.alarm != 'N')
	{
		return "Amplifier alarm active; command not sent";
	}

	if ((name == "tune" || (name == "operate" && !status_.operate())) && status_.antenna == 0)
	{
		return "No antenna selected; command not sent";
	}

	if (name == "tune" && status_.transmitting())
	{
		return "Stop transmitting before starting tuning";
	}

	return {};
}

CommandResult Controller::command(const std::string& name)
{
	if (!keyCode(name) && name != "on")
	{
		return {false, "Unknown front-panel command"};
	}

	if (name == "on" && !options_.simulate)
	{
		return {false, "The published 2K-FA USB protocol has no ON command; power on locally"};
	}

	auto job = std::make_shared<Job>();
	job->name = name;
	job->expires = Clock::now() + 2500ms;

	auto result = job->result.get_future();
	{
		std::lock_guard<std::mutex> lock(mutex_);
		const auto now = Clock::now();
		const auto blocked = blockReason(name, now);
		if (!blocked.empty())
		{
			return {false, blocked};
		}
		if (busy_ || now - lastCommand_ < 250ms)
		{
			return {false, "Busy; wait before pressing another key"};
		}
		lastCommand_ = now;
		busy_ = true;
		queued_ = job;
	}

	if (result.wait_for(3s) != std::future_status::ready)
	{
		std::lock_guard<std::mutex> lock(mutex_);
		if (queued_ == job)
		{
			queued_.reset();
			busy_ = false;
		}
		return {false, "Command timed out; outcome unknown. Check the panel before retrying"};
	}

	return result.get();
}

void Controller::simulate(const std::shared_ptr<Job>& job)
{
	std::lock_guard<std::mutex> lock(mutex_);
	const auto& name = job->name;
	if (name == "on")
	{
		simPower_ = true;
	}
	else if (name == "off") simPower_ = false;
	else if (name == "operate") status_.operating = !status_.operating;
	else if (name == "input") status_.input = 3 - status_.input;
	else if (name == "antenna") status_.antenna = status_.antenna % 6 + 1;
	else if (name == "band-up" || name == "band-down") status_.band = (status_.band + (name == "band-up" ? 1 : 10)) % 11;
	else if (name == "power") status_.powerLevel = status_.powerLevel == 'H' ? 'M' : status_.powerLevel == 'M' ? 'L' : 'H';
	status_ = decodeStatus(encodeStatus(status_));
	lastStatus_ = Clock::now();
	error_ = simPower_ ? "" : "Simulator powered off";
	busy_ = false;
	job->result.set_value({true, "Simulated key press; no hardware connected"});
}

void Controller::run()
{
	if (options_.simulate)
	{
		while (!stop_)
		{
			std::shared_ptr<Job> job;
			{
				std::lock_guard<std::mutex> lock(mutex_);
				job = std::move(queued_);
				if (simPower_)
				{
					lastStatus_ = Clock::now();
					error_.clear();
				}
			}
			if (job)
			{
				simulate(job);
			}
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
	std::optional<std::uint8_t> expectedEcho;
	auto finish = [&](CommandResult result)
	{
		if (pending)
		{
			pending->result.set_value(std::move(result));
			pending.reset();
			std::lock_guard<std::mutex> lock(mutex_);
			busy_ = false;
		}
	};
	while (!stop_)
	{
		try
		{
			if (!port)
			{
				if (Clock::now() < nextOpen)
				{
					std::this_thread::sleep_for(20ms);
					continue;
				}
				nextOpen = Clock::now() + 2s;
				port = std::make_unique<SerialPort>(options_);
				parser.reset();
				nextPoll = Clock::now();
				pollOutstanding = false;
				expectedEcho.reset();
				std::lock_guard<std::mutex> lock(mutex_);
				serialOpen_ = true;
			}

			if (!pending && !pollOutstanding)
			{
				std::lock_guard<std::mutex> lock(mutex_);
				pending = std::move(queued_);
			}

			if (pending && deadline == Clock::time_point{})
			{
				std::string blocked;
				{
					std::lock_guard<std::mutex> lock(mutex_);
					blocked = Clock::now() >= pending->expires
						? "Queued command expired; key not sent"
						: blockReason(pending->name, Clock::now());
				}

				if (!blocked.empty())
				{
					finish({false, blocked});
				}
				else
				{
					expectedEcho = *keyCode(pending->name);
					port->send(frame({*expectedEcho}));
					port->send(frame({0x90}));
					pollOutstanding = true;
					deadline = Clock::now() + 900ms;
					nextPoll = Clock::now() + 500ms;
				}
			}

			if (!pending && !pollOutstanding && Clock::now() >= nextPoll)
			{
				port->send(frame({0x90}));
				pollOutstanding = true;
				deadline = Clock::now() + 900ms;
				nextPoll = Clock::now() + 500ms;
			}

			const auto data = port->receive();

			for (const auto& packet : parser.feed(data.data(), data.size()))
			{
				if (packet.size() == 67)
				{
					{
						std::lock_guard<std::mutex> lock(mutex_);
						status_ = decodeStatus(packet);
						lastStatus_ = Clock::now();
						error_.clear();
					}
					finish({true, "Amplifier returned status after key press"});
					pollOutstanding = false;
					deadline = {};
					nextPoll = Clock::now() + 500ms;
				}
				else if (expectedEcho && packet[0] == *expectedEcho)
				{
					expectedEcho.reset();
					finish({true, "Amplifier echoed key code; verify resulting state in telemetry"});
					if (!pollOutstanding)
					{
						deadline = {};
					}
				}
				else if (!(pollOutstanding && packet[0] == 0x90))
				{
					const std::string error = "Unexpected or mismatched command echo; command outcome unknown";
					publishError(error);
					finish({false, error});
					if (!pollOutstanding)
					{
						deadline = {};
					}
				}
			}

			{

				std::lock_guard<std::mutex> lock(mutex_);
				parserErrors_ = parser.errors();
			}

			if (deadline != Clock::time_point{} && Clock::now() >= deadline)
			{
				if (pending)
				{
					publishError("No command acknowledgement; outcome unknown. Do not retry blindly");
					finish({false, "No command acknowledgement; outcome unknown. Check amplifier before retrying"});
				}
				else
				{
					publishError("No valid STATUS response; check power, device, baud and protocol compatibility");
				}

				port.reset();
				pollOutstanding = false;
				deadline = {};
				nextOpen = Clock::now() + 2s;
				std::lock_guard<std::mutex> lock(mutex_);
				lastStatus_ = {};
				serialOpen_ = false;

				if (queued_)
				{
					queued_->result.set_value({false, "Status poll timed out; key was not sent"});
					queued_.reset();
					busy_ = false;
				}
			}
		}
		catch (const std::exception& e)
		{
			publishError(e.what());
			finish({false, e.what()});
			port.reset();
			pollOutstanding = false;
			deadline = {};
			nextOpen = Clock::now() + 2s;
			std::lock_guard<std::mutex> lock(mutex_);
			lastStatus_ = {};
			serialOpen_ = false;

			if (queued_)
			{
				queued_->result.set_value({false, e.what()});
				queued_.reset();
				busy_ = false;
			}
		}
	}

	finish({false, "Server stopping"});
	std::lock_guard<std::mutex> lock(mutex_);

	if (queued_)
	{
		queued_->result.set_value({false, "Server stopping"});
	}
}

