#include "protocol.hpp"

#include <algorithm>
#include <iomanip>
#include <locale>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace expert {
namespace {
double decimal(const std::string& text, unsigned decimals) {
	const auto first = text.find_first_not_of(' ');
	if (first == std::string::npos) throw std::invalid_argument("Empty STATUS number");
	const auto value = text.substr(first);
	const auto dot = value.find('.');
	if ((decimals == 0 && dot != std::string::npos) || (decimals > 0 &&
		(dot == std::string::npos || dot == 0 || value.size() - dot - 1 != decimals)) ||
		value.find_first_not_of("0123456789.") != std::string::npos ||
		(dot != std::string::npos && value.find('.', dot + 1) != std::string::npos))
		throw std::invalid_argument("Invalid numeric STATUS field: " + text);
	std::istringstream input(value);
	input.imbue(std::locale::classic());
	double result;
	if (!(input >> result) || !input.eof()) throw std::invalid_argument("Invalid STATUS number");
	return result;
}
}

Bytes frame(const Bytes& payload, std::uint8_t sync) {
	if (payload.empty() || payload.size() > 255) throw std::invalid_argument("Packet payload must contain 1..255 bytes");
	Bytes packet{sync, sync, sync, static_cast<std::uint8_t>(payload.size())};
	unsigned checksum = 0;
	for (auto byte : payload) { packet.push_back(byte); checksum += byte; }
	packet.push_back(static_cast<std::uint8_t>(checksum));
	if (sync == 0xaa && payload.size() == 67) {
		packet.push_back(static_cast<std::uint8_t>(checksum >> 8));
		packet.push_back('\r'); packet.push_back('\n');
	}
	return packet;
}

std::optional<std::uint8_t> keyCode(const std::string& name) {
	static const std::pair<const char*, std::uint8_t> keys[] = {
		{"input", 0x01},
		{"band-down", 0x02},
		{"band-up", 0x03},
		{"antenna", 0x04},
		{"l-down", 0x05},
		{"l-up", 0x06},
		{"c-down", 0x07},
		{"c-up", 0x08},
		{"tune", 0x09},
		{"off", 0x0a},
		{"power", 0x0b},
		{"display", 0x0c},
		{"operate", 0x0d},
		{"cat", 0x0e},
		{"left", 0x0f},
		{"right", 0x10},
		{"set", 0x11}
	};
	for (const auto& key : keys)
	{
		if (name == key.first)
		{
			return key.second;
		}
	}
	return std::nullopt;
}

Status decodeStatus(const Bytes& p) {

	if (p.size() != 67) throw std::invalid_argument("Expected a 67-byte Expert STATUS string");
	const bool commaDelimited = p.front() == ',' && p.back() == ',';
	const bool marked = p[0] == 'C' && p[1] == ',';
	if (!commaDelimited && !marked) throw std::invalid_argument("Invalid Expert STATUS marker");
	std::vector<std::string> f;
	std::istringstream csv(std::string(p.begin() + (marked ? 2 : 1), p.end()));
	std::string value;
	while (std::getline(csv, value, ',')) f.push_back(value);
	constexpr std::array<unsigned, 19> widths{3, 1, 1, 1, 1, 2, 2, 2, 1, 4, 5, 5, 4, 4, 3, 3, 3, 1, 1};
	if (f.size() != widths.size()) throw std::invalid_argument("Invalid Expert STATUS field count");
	for (std::size_t i = 0; i < widths.size(); ++i)
		if (f[i].size() != widths[i]) throw std::invalid_argument("Invalid Expert STATUS field width");
	if (f[0] != "13K" && f[0] != "15K" && f[0] != "20K")
		throw std::invalid_argument("Unsupported Expert amplifier model: " + f[0]);
	if ((f[1] != "S" && f[1] != "O") || (f[2] != "R" && f[2] != "T") ||
		(f[0] == "20K" ? f[3] != "x" : (f[3] != "A" && f[3] != "B" && f[3] != "x")) ||
		(f[4] != "1" && f[4] != "2") || f[6][0] < '0' || f[6][0] > '6' ||
		std::string("tba").find(f[6][1]) == std::string::npos || f[7][0] < '0' || f[7][0] > '6' || f[7][1] != 'r' ||
		std::string("LMH").find(f[8][0]) == std::string::npos ||
		f[17][0] < 'A' || f[17][0] > 'Z' || f[18][0] < 'A' || f[18][0] > 'Z')
		throw std::invalid_argument("Invalid Expert STATUS enumeration");
	Status s;
	s.model = f[0] == "13K" ? Model::Expert13K : f[0] == "15K" ? Model::Expert15K : Model::Expert20K;
	s.memoryBank = f[3][0];
	s.operating = f[1] == "O"; s.tx = f[2] == "T"; s.input = static_cast<unsigned>(decimal(f[4], 0));
	s.band = static_cast<unsigned>(decimal(f[5], 0));
	if (s.band > 11) throw std::invalid_argument("Invalid Expert band index");
	s.antenna = static_cast<unsigned>(f[6][0] - '0'); s.atu = f[6][1];
	s.rxAntenna = static_cast<unsigned>(f[7][0] - '0'); s.powerLevel = f[8][0];
	s.forwardWatts = static_cast<unsigned>(decimal(f[9], 0));
	s.swrAtu = decimal(f[10], 2); s.swrAntenna = decimal(f[11], 2);
	s.volts = decimal(f[12], 1); s.amps = decimal(f[13], 1);
	s.temperature = static_cast<unsigned>(decimal(f[14], 0));
	s.temperatureLower = static_cast<unsigned>(decimal(f[15], 0));
	s.temperatureCombiner = static_cast<unsigned>(decimal(f[16], 0));
	s.warning = f[17][0]; s.alarm = f[18][0];
	return s;
}

Bytes encodeStatus(const Status& s) {
	std::ostringstream out;
	out.imbue(std::locale::classic());
	const char* model = s.model == Model::Expert13K ? "13K" : s.model == Model::Expert15K ? "15K" : "20K";
	out << ',' << model << ',' << (s.operating ? 'O' : 'S') << ',' << (s.tx ? 'T' : 'R') << ',' << s.memoryBank << ',' << s.input
		<< ',' << std::setfill('0') << std::setw(2) << s.band << ',' << s.antenna << s.atu << ',' << s.rxAntenna
		<< "r," << s.powerLevel << ',' << std::setw(4) << s.forwardWatts << ',' << std::setfill(' ') << std::fixed
		<< std::setprecision(2) << std::setw(5) << s.swrAtu << ',' << std::setw(5) << s.swrAntenna << ','
		<< std::setprecision(1) << std::setw(4) << s.volts << ',' << std::setw(4) << s.amps << ','
		<< std::setw(3) << s.temperature << ',' << std::setw(3) << s.temperatureLower << ',' << std::setw(3) << s.temperatureCombiner
		<< ',' << s.warning << ',' << s.alarm << ',';
	const auto text = out.str();
	Bytes payload(text.begin(), text.end());
	decodeStatus(payload);
	return payload;
}

std::string jsonString(const std::string& value) {
	std::ostringstream out;
	out << '"';
	for (unsigned char ch : value) {
		switch (ch) {
		case '"': out << "\\\""; break;
		case '\\': out << "\\\\"; break;
		case '\n': out << "\\n"; break;
		case '\r': out << "\\r"; break;
		case '\t': out << "\\t"; break;
		default:
			if (ch < 32) out << "\\u" << std::hex << std::setw(4) << std::setfill('0') << unsigned(ch) << std::dec;
			else out << ch;
		}
	}
	out << '"';
	return out.str();
}

std::string statusJson(const Status& s) {
	std::ostringstream out;
	out.imbue(std::locale::classic());
	const char* model = s.model == Model::Expert13K ? "13K" : s.model == Model::Expert15K ? "15K" : "20K";
	out << std::boolalpha << "{\"model\":" << jsonString(model) << ",\"memoryBank\":" << jsonString(std::string(1, s.memoryBank))
		<< ",\"operating\":" << s.operating << ",\"transmitting\":" << s.tx
		<< ",\"input\":" << s.input << ",\"band\":" << s.band << ",\"antenna\":" << s.antenna
		<< ",\"rxAntenna\":" << s.rxAntenna << ",\"atu\":" << jsonString(std::string(1, s.atu))
		<< ",\"powerLevel\":" << jsonString(std::string(1, s.powerLevel))
		<< ",\"forwardWatts\":" << s.forwardWatts << ",\"swrAtu\":" << s.swrAtu << ",\"swrAntenna\":" << s.swrAntenna
		<< ",\"volts\":" << s.volts << ",\"amps\":" << s.amps << ",\"temperature\":" << s.temperature
		<< ",\"temperatureLower\":" << s.temperatureLower << ",\"temperatureCombiner\":" << s.temperatureCombiner
		<< ",\"warning\":" << jsonString(std::string(1, s.warning)) << ",\"alarm\":" << jsonString(std::string(1, s.alarm)) << '}';
	return out.str();
}

std::string decodeLcdText(const Bytes& cells) {
	if (cells.size() != 360) throw std::invalid_argument("Expected 360 LCD bytes");
	std::string text;
	for (std::size_t i = 0; i < 320; ++i) {
		if (i && i % 40 == 0) text += '\n';
		const auto c = cells[i];
		if (c <= 0x3d || (c >= 0x41 && c <= 0x5a)) text += static_cast<char>(c + 0x20);
		else if (c == 0x8d || c == 0x93 || c == 0x9f) text += "\xe2\x94\x80";
		else if (c == 0x97 || c == 0xa5) text += "\xe2\x94\x8c";
		else if (c == 0x94 || c == 0xa2) text += "\xe2\x94\x90";
		else if (c == 0xa1 || c == 0xa4) text += "\xe2\x94\x82";
		else if (c == 0xa6) text += "\xe2\x94\x94";
		else if (c == 0xa3) text += "\xe2\x94\x98";
		else if (c == 0x99) text += '<';
		else if (c == 0x9c) text += '>';
		else if (c == 0x9a || c == 0x9b) text += ' ';
		else if (c == 0xa0 || c == 0xae) text += "\xe2\x96\x88";
		else if (c == 0xaa) text += "\xc2\xb0";
		else text += '?';
	}
	return text;
}

std::vector<Bytes> PacketParser::feed(const std::uint8_t* data, std::size_t count) {
	std::vector<Bytes> packets;
	for (std::size_t i = 0; i < count; ++i) {
		buffer_.push_back(data[i]);
		for (;;) {
			if (buffer_.size() < 3) break;
			if (buffer_[0] != 0xaa || buffer_[1] != 0xaa || buffer_[2] != 0xaa) {
				buffer_.erase(buffer_.begin());
				continue;
			}
			if (buffer_.size() < 4) break;
			const std::size_t length = buffer_[3];
			if (length == 0x6a) {
				if (buffer_.size() < 8) break;
				if (buffer_[4] != 0x01 || buffer_[5] != 0x95 || buffer_[6] != 0xfe || buffer_[7] != 0x01) {
					++errors_; buffer_.erase(buffer_.begin()); continue;
				}
				// Observed capture: 9 header bytes, 360 cells and 2 unverified trailer bytes.
				constexpr std::size_t lcdPacketSize = 371;
				if (buffer_.size() < lcdPacketSize) break;
				packets.emplace_back(buffer_.begin() + 9, buffer_.begin() + 369);
				buffer_.erase(buffer_.begin(), buffer_.begin() + lcdPacketSize);
				continue;
			}
			if (length != 1 && length != 67) {
				++errors_; buffer_.erase(buffer_.begin()); continue;
			}
			std::size_t packetSize = length + (length == 67 ? 8 : 5);
			if (buffer_.size() < packetSize) break;
			// The OH2GEK reader expects a comma separating the checksum field from CR/LF.
			if (length == 67 && buffer_[length + 6] == ',') ++packetSize;
			if (buffer_.size() < packetSize) break;
			unsigned checksum = 0;
			for (std::size_t j = 4; j < length + 4; ++j) checksum += buffer_[j];
			const bool extendedInvalid = length == 67 && (buffer_[length + 5] != (checksum >> 8) ||
				buffer_[packetSize - 2] != '\r' || buffer_[packetSize - 1] != '\n');
			if (static_cast<std::uint8_t>(checksum) != buffer_[length + 4] || extendedInvalid) {
				++errors_; buffer_.erase(buffer_.begin()); continue;
			}
			packets.emplace_back(buffer_.begin() + 4, buffer_.begin() + 4 + length);
			buffer_.erase(buffer_.begin(), buffer_.begin() + packetSize);
		}
	}
	return packets;
}
}
