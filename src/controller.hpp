#pragma once

#include "protocol.hpp"
#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace expert {
struct SerialOptions {
	bool simulate = false;
	std::string device;
	unsigned baud = 115200;
	std::string temperatureUnit = "C";
};
struct CommandResult { bool ok; std::string message; };

class Controller {
public:
	explicit Controller(SerialOptions options);
	~Controller();
	Controller(const Controller&) = delete;
	Controller& operator=(const Controller&) = delete;
	std::string snapshot() const;
	CommandResult command(const std::string& name);
private:
	using Clock = std::chrono::steady_clock;
	struct Job { std::string name; Clock::time_point expires; std::promise<CommandResult> result; };
	void run();
	void simulate(const std::shared_ptr<Job>& job);
	void publishError(const std::string& error);
	std::string blockReason(const std::string& name, Clock::time_point now) const;
	SerialOptions options_;
	mutable std::mutex mutex_;
	Status status_;
	std::string lcdText_;
	std::string lcdAttributes_;
	Clock::time_point lastStatus_{};
	Clock::time_point lastCommand_{};
	std::string error_ = "Waiting for amplifier status";
	unsigned parserErrors_ = 0;
	bool simPower_ = true;
	bool busy_ = false;
	bool serialOpen_ = false;
	bool tuningMonitoring_ = false;
	std::shared_ptr<Job> queued_;
	std::atomic<bool> stop_{false};
	std::thread worker_;
};
}
