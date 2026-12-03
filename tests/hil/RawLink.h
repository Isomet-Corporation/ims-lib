// A raw TCP connection to the device's message port (28244), for wire-level protocol tests that
// bypass the library's connection code.  Frames are built and decoded with the library's v2
// codec (ProtocolV2) and v1 report classes.
//
// The device serves one message connection at a time, so the library must be disconnected while
// a RawLink is open.
#ifndef IMS_HIL_RAW_LINK_H__
#define IMS_HIL_RAW_LINK_H__

#include "ProtocolV2.h"
#include "HostReport.h"
#include "DeviceReport.h"

#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <vector>

namespace iMS::hil {

	using Bytes = std::vector<std::uint8_t>;
	using namespace std::chrono_literals;

	// One frame received from the device
	struct RxFrame
	{
		bool v2{ false };
		// v2: how the frame decoded, its header and payload
		ProtocolV2::DecodeResult result{ ProtocolV2::DecodeResult::OK };
		ProtocolV2::Header hdr;
		Bytes payload;
		// v1: the parsed device report
		DeviceReport v1;
		// The bytes as received (v2 without delimiters)
		Bytes raw;

		std::string Describe() const;
		ProtocolV2::Status Status() const { return static_cast<ProtocolV2::Status>(hdr.status); }
		std::uint16_t Word(std::size_t i) const
		{
			return static_cast<std::uint16_t>(payload.at(2 * i) | (payload.at(2 * i + 1) << 8));
		}
	};

	class RawLink
	{
	public:
		static constexpr std::uint16_t MessagePort = 28244;
		static constexpr std::uint16_t InterruptPort = 28245;

		RawLink();
		~RawLink();
		RawLink(const RawLink&) = delete;
		RawLink& operator=(const RawLink&) = delete;

		// Connect to the message port.  With connectBack (a v1 host), first listen on port 28245
		// and require the device's interrupt connect-back; without it (a v2 host), don't listen.
		bool Connect(const std::string& ip, std::chrono::milliseconds timeout = 2000ms, std::uint16_t port = MessagePort,
			bool connectBack = true);
		void Close();
		bool IsOpen() const;
		// Why the last Connect failed
		const std::string& Error() const { return m_error; }

		// Send bytes as given (one write)
		bool Send(const Bytes& bytes);
		// Send bytes in pieces of 'chunk' bytes with a pause between them (TCP segment splitting)
		bool SendInPieces(const Bytes& bytes, std::size_t chunk, std::chrono::milliseconds gap = 2ms);

		// Next complete frame (v1 or v2), or false if none arrives within the timeout
		bool Receive(RxFrame& f, std::chrono::milliseconds timeout = 1500ms);
		// Discard anything received for 'quiet' and return the number of bytes discarded
		std::size_t Drain(std::chrono::milliseconds quiet = 200ms);
		// True if no byte arrives within the given time
		bool Silent(std::chrono::milliseconds wait);

		// --- convenience ---
		// v2 request and its response (false on timeout or a non-v2 reply)
		bool TransactV2(const ProtocolV2::Header& req, const Bytes& payload, RxFrame& rsp, std::chrono::milliseconds timeout = 1500ms);
		// v1 request (HostReport) and its v1 response
		bool TransactV1(HostReport req, RxFrame& rsp, std::chrono::milliseconds timeout = 1500ms);

	private:
		bool ReadMore(std::chrono::milliseconds timeout);
		bool TakeFrame(RxFrame& f);

		struct Impl;
		std::unique_ptr<Impl> p;
		std::deque<std::uint8_t> m_rx;
		std::string m_error;
	};

	// Send the Ethernet discovery request (UDP, port 28243 -> device:28242) to one device and
	// return its reply text, or an empty string (with the reason) if none arrives in time
	std::string DiscoveryReply(const std::string& ip, std::string& why, std::chrono::milliseconds wait = 1500ms);
	// The number on a discovery reply line "NAME: value", or -1 if the line isn't there
	long DiscoveryField(const std::string& reply, const std::string& name);

	// Bind a TCP port (any address, without listening) so that no other program can bind it while
	// the returned handle is held.  Null, with the reason, if the port can't be bound.
	std::shared_ptr<void> HoldTcpPort(std::uint16_t port, std::string& why);

	// --- v2 frame builders ---------------------------------------------------------------------

	// Request header.  'read' sets FLAGS.READ; rdlen is bytes requested for reads.
	ProtocolV2::Header V2Request(std::uint8_t cmd, ProtocolV2::Target target, std::uint16_t seq,
		bool read, std::uint32_t addr, std::uint16_t rdlen = 0, std::uint8_t subcmd = 0);
	// Register read/write requests (CTRLR_REG 0x11 / SYNTH_REG 0x07)
	ProtocolV2::Header CtrlrRegReadV2(std::uint16_t seq, std::uint16_t reg, std::uint16_t bytes = 2);
	ProtocolV2::Header SynthRegReadV2(std::uint16_t seq, std::uint16_t reg, std::uint16_t bytes = 2);

	// Decoded frame bytes (header | payload | CRC) with a correct CRC
	Bytes RawFrame(const ProtocolV2::Header& hdr, const Bytes& payload);
	// 0x00 | COBS(raw) | 0x00, whatever raw contains (for malformed frames)
	Bytes Wire(const Bytes& raw);

	// v1 request builders
	HostReport V1RegRead(HostReport::Actions action, std::uint16_t addr, std::uint16_t bytes = 2);

	constexpr std::uint8_t CMD_SYNTH_REG = 0x07;
	constexpr std::uint8_t CMD_CTRLR_REG = 0x11;
	constexpr std::uint8_t CMD_CTRLR_SETTINGS = 0x13;
	constexpr std::uint8_t CMD_CTRLR_IMGIDX = 0x15;
	constexpr std::uint8_t CMD_CTRLR_INTREN = 0x19;

}

#endif
