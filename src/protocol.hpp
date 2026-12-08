#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

using Bytes = std::vector<std::uint8_t>;

struct Status
{
	bool operating = false;
	bool tx = false;
	unsigned input = 1;
	unsigned band = 5;
	unsigned antenna = 1;
	unsigned rxAntenna = 0;
	char atu = 'a';
	char powerLevel = 'H';
	unsigned forwardWatts = 0;
	double swrAtu = 0;
	double swrAntenna = 0;
	double volts = 0;
	double amps = 0;
	unsigned temperature = 21;
	unsigned temperatureLower = 21;
	unsigned temperatureCombiner = 21;
	char warning = 'N';
	char alarm = 'N';
	bool operate() const { return operating; }
	bool transmitting() const { return tx; }
};

Bytes frame(const Bytes& payload, std::uint8_t sync = 0x55);
std::optional<std::uint8_t> keyCode(const std::string& name);
Status decodeStatus(const Bytes& payload);
Bytes encodeStatus(const Status& status);
std::string statusJson(const Status& status);
std::string jsonString(const std::string& value);

class PacketParser
{
	public:
		std::vector<Bytes> feed(const std::uint8_t* data, std::size_t count);
		unsigned errors() const
		{
			return errors_;
		}
		void reset()
		{
			buffer_.clear();
		}
	private:
		Bytes buffer_;
		unsigned errors_ = 0;
};

