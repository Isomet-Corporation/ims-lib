#include "RawLink.h"

#include <boost/asio.hpp>

#include <array>
#include <cstdlib>
#include <sstream>
#include <thread>

namespace iMS::hil {

	namespace asio = boost::asio;
	using asio::ip::tcp;

	struct RawLink::Impl
	{
		asio::io_context io;
		tcp::socket sock{ io };
		// The device connects back to the host's port 28245 (the v1 interrupt channel) when a
		// message connection opens.  Firmware before the connect-back change doesn't answer
		// messages until that connection is made.
		tcp::acceptor acceptor{ io };
		tcp::socket intr{ io };
	};

	RawLink::RawLink() : p(std::make_unique<Impl>()) {}
	RawLink::~RawLink() { Close(); }

	bool RawLink::Connect(const std::string& ip, std::chrono::milliseconds timeout, std::uint16_t port, bool connectBack)
	{
		Close();
		boost::system::error_code ec;
		const auto addr = asio::ip::make_address(ip, ec);
		if (ec) { m_error = "bad address " + ip; return false; }

		if (!connectBack) {
			bool done = false;
			p->io.restart();
			p->sock.async_connect(tcp::endpoint(addr, port), [&](const boost::system::error_code& e) { ec = e; done = true; });
			const auto end = std::chrono::steady_clock::now() + timeout;
			while (!done && std::chrono::steady_clock::now() < end)
				p->io.run_one_for(std::chrono::duration_cast<std::chrono::milliseconds>(end - std::chrono::steady_clock::now()));
			if (!done) { boost::system::error_code e2; p->sock.close(e2); p->io.restart(); p->io.poll(); }
			if (!done || ec) { m_error = done ? "connect: " + ec.message() : std::string("connect: timed out"); boost::system::error_code e2; p->sock.close(e2); return false; }
			p->sock.set_option(tcp::no_delay(true), ec);
			m_rx.clear();
			return true;
		}

		// Listen for the device's connect-back before connecting
		if (!p->acceptor.is_open()) {
			p->acceptor.open(tcp::v4(), ec);
			if (!ec) p->acceptor.set_option(tcp::acceptor::reuse_address(true), ec);
			if (!ec) p->acceptor.bind(tcp::endpoint(tcp::v4(), InterruptPort), ec);
			if (!ec) p->acceptor.listen(1, ec);
			if (ec) { m_error = "listen on port 28245: " + ec.message(); boost::system::error_code e2; p->acceptor.close(e2); return false; }
		}

		bool done = false, accepted = false;
		boost::system::error_code acceptEc;
		p->io.restart();
		p->acceptor.async_accept(p->intr, [&](const boost::system::error_code& e) { acceptEc = e; accepted = true; });
		p->sock.async_connect(tcp::endpoint(addr, port), [&](const boost::system::error_code& e) { ec = e; done = true; });
		const auto end = std::chrono::steady_clock::now() + timeout;
		while (!(done && accepted) && std::chrono::steady_clock::now() < end && !(done && ec))
			p->io.run_one_for(std::chrono::duration_cast<std::chrono::milliseconds>(end - std::chrono::steady_clock::now()));
		if (!accepted) p->acceptor.cancel(acceptEc);
		if (!done) { boost::system::error_code e2; p->sock.close(e2); }
		p->io.restart();
		p->io.poll();
		if (!done || ec) { m_error = done ? "connect: " + ec.message() : std::string("connect: timed out"); boost::system::error_code e2; p->sock.close(e2); p->intr.close(e2); return false; }
		if (!accepted || acceptEc) { m_error = accepted ? "interrupt connect-back: " + acceptEc.message() : std::string("the device did not connect back to port 28245"); boost::system::error_code e2; p->sock.close(e2); return false; }
		p->sock.set_option(tcp::no_delay(true), ec);
		m_rx.clear();
		return true;
	}

	void RawLink::Close()
	{
		if (!p) return;
		boost::system::error_code ec;
		if (p->sock.is_open()) {
			p->sock.shutdown(tcp::socket::shutdown_both, ec);
			p->sock.close(ec);
		}
		if (p->intr.is_open()) p->intr.close(ec);
		// Free port 28245 for the library's own connections
		if (p->acceptor.is_open()) p->acceptor.close(ec);
		m_rx.clear();
	}

	bool RawLink::IsOpen() const { return p->sock.is_open(); }

	bool RawLink::Send(const Bytes& bytes)
	{
		boost::system::error_code ec;
		asio::write(p->sock, asio::buffer(bytes), ec);
		return !ec;
	}

	bool RawLink::SendInPieces(const Bytes& bytes, std::size_t chunk, std::chrono::milliseconds gap)
	{
		for (std::size_t i = 0; i < bytes.size(); i += chunk) {
			const std::size_t n = std::min(chunk, bytes.size() - i);
			if (!Send(Bytes(bytes.begin() + i, bytes.begin() + i + n))) return false;
			std::this_thread::sleep_for(gap);
		}
		return true;
	}

	// Wait up to 'timeout' for more bytes; false if none came (or the link failed)
	bool RawLink::ReadMore(std::chrono::milliseconds timeout)
	{
		if (!p->sock.is_open()) return false;
		std::array<std::uint8_t, 4096> buf;
		boost::system::error_code ec;
		std::size_t n = 0;
		bool done = false;
		p->io.restart();
		p->sock.async_read_some(asio::buffer(buf), [&](const boost::system::error_code& e, std::size_t len) {
			ec = e; n = len; done = true;
		});
		p->io.run_for(timeout);
		if (!done) {
			p->sock.cancel(ec);
			p->io.restart();
			p->io.run();
			// The cancelled read may still have completed with data
			if (n == 0) return false;
		}
		if (ec && n == 0) return false;
		m_rx.insert(m_rx.end(), buf.begin(), buf.begin() + n);
		return n > 0;
	}

	// Take one complete frame from the receive buffer, if there is one
	bool RawLink::TakeFrame(RxFrame& f)
	{
		while (!m_rx.empty()) {
			if (m_rx.front() == ProtocolV2::Delimiter) {
				// v2: skip empty frames, then everything up to the closing delimiter
				std::size_t start = 0;
				while (start < m_rx.size() && m_rx[start] == ProtocolV2::Delimiter) start++;
				if (start == m_rx.size()) return false;
				std::size_t end = start;
				while (end < m_rx.size() && m_rx[end] != ProtocolV2::Delimiter) end++;
				if (end == m_rx.size()) return false;
				f = RxFrame();
				f.v2 = true;
				f.raw.assign(m_rx.begin() + start, m_rx.begin() + end);
				f.result = ProtocolV2::DecodeFrame(f.raw.data(), f.raw.size(), f.hdr, f.payload);
				// The device sends 0x00 before and after every frame (spec section 3), so the closing
				// delimiter is consumed: a v1 frame may follow it directly
				m_rx.erase(m_rx.begin(), m_rx.begin() + end + 1);
				return true;
			}
			// v1: feed the parser until it completes
			f = RxFrame();
			f.v2 = false;
			std::size_t i = 0;
			for (; i < m_rx.size(); i++) {
				f.v1.Parse(m_rx[i]);
				f.raw.push_back(m_rx[i]);
				if (f.v1.Done()) break;
				if (f.v1.UnexpectedChar()) break;
			}
			if (i == m_rx.size()) return false;    // incomplete
			m_rx.erase(m_rx.begin(), m_rx.begin() + i + 1);
			if (f.v1.UnexpectedChar()) continue;   // junk byte between frames: drop it
			return true;
		}
		return false;
	}

	bool RawLink::Receive(RxFrame& f, std::chrono::milliseconds timeout)
	{
		const auto deadline = std::chrono::steady_clock::now() + timeout;
		for (;;) {
			if (TakeFrame(f)) return true;
			const auto now = std::chrono::steady_clock::now();
			if (now >= deadline) return false;
			ReadMore(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now) + 1ms);
		}
	}

	std::size_t RawLink::Drain(std::chrono::milliseconds quiet)
	{
		std::size_t n = m_rx.size();
		m_rx.clear();
		while (ReadMore(quiet)) { n += m_rx.size(); m_rx.clear(); }
		return n;
	}

	bool RawLink::Silent(std::chrono::milliseconds wait)
	{
		// A lone delimiter left over from the last frame isn't traffic
		while (!m_rx.empty() && m_rx.front() == ProtocolV2::Delimiter) m_rx.pop_front();
		if (!m_rx.empty()) return false;
		const auto deadline = std::chrono::steady_clock::now() + wait;
		for (;;) {
			const auto now = std::chrono::steady_clock::now();
			if (now >= deadline) return true;
			if (ReadMore(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now))) {
				while (!m_rx.empty() && m_rx.front() == ProtocolV2::Delimiter) m_rx.pop_front();
				if (!m_rx.empty()) return false;
			}
		}
	}

	bool RawLink::TransactV2(const ProtocolV2::Header& req, const Bytes& payload, RxFrame& rsp, std::chrono::milliseconds timeout)
	{
		if (!Send(ProtocolV2::BuildFrame(req, payload))) return false;
		return Receive(rsp, timeout) && rsp.v2;
	}

	bool RawLink::TransactV1(HostReport req, RxFrame& rsp, std::chrono::milliseconds timeout)
	{
		if (!Send(req.SerialStream())) return false;
		return Receive(rsp, timeout) && !rsp.v2;
	}

	std::string RxFrame::Describe() const
	{
		std::ostringstream os;
		if (v2) {
			if (result == ProtocolV2::DecodeResult::OK || result == ProtocolV2::DecodeResult::BAD_LEN)
				os << "v2 " << ProtocolV2::Describe(hdr, payload);
			else
				os << "v2 undecodable (" << ProtocolV2::DecodeResultName(result) << "): " << ProtocolV2::Hex(raw);
		}
		else {
			os << "v1 frame: " << ProtocolV2::Hex(raw);
		}
		return os.str();
	}

	// --- builders ------------------------------------------------------------------------------

	ProtocolV2::Header V2Request(std::uint8_t cmd, ProtocolV2::Target target, std::uint16_t seq,
		bool read, std::uint32_t addr, std::uint16_t rdlen, std::uint8_t subcmd)
	{
		ProtocolV2::Header h;
		h.pver = ProtocolV2::Version;
		h.type = ProtocolV2::Header::MakeType(ProtocolV2::Kind::REQUEST, target);
		h.seq = seq;
		h.cmd = cmd;
		h.subcmd = subcmd;
		h.flags = read ? ProtocolV2::FlagRead : 0;
		h.status = 0;
		h.addr = addr;
		h.rdlen = read ? rdlen : 0;
		return h;
	}

	ProtocolV2::Header CtrlrRegReadV2(std::uint16_t seq, std::uint16_t reg, std::uint16_t bytes)
	{
		return V2Request(CMD_CTRLR_REG, ProtocolV2::Target::CONTROLLER, seq, true, reg, bytes);
	}

	ProtocolV2::Header SynthRegReadV2(std::uint16_t seq, std::uint16_t reg, std::uint16_t bytes)
	{
		return V2Request(CMD_SYNTH_REG, ProtocolV2::Target::SYNTH, seq, true, reg, bytes);
	}

	Bytes RawFrame(const ProtocolV2::Header& hdr, const Bytes& payload)
	{
		// BuildFrame gives the wire form; decode its COBS body to get header | payload | CRC
		const Bytes wire = ProtocolV2::BuildFrame(hdr, payload);
		Bytes raw;
		ProtocolV2::CobsDecode(wire.data() + 1, wire.size() - 2, raw);
		return raw;
	}

	Bytes Wire(const Bytes& raw)
	{
		Bytes w{ ProtocolV2::Delimiter };
		const Bytes enc = ProtocolV2::CobsEncode(raw);
		w.insert(w.end(), enc.begin(), enc.end());
		w.push_back(ProtocolV2::Delimiter);
		return w;
	}

	HostReport V1RegRead(HostReport::Actions action, std::uint16_t addr, std::uint16_t bytes)
	{
		HostReport r(action, HostReport::Dir::READ, addr);
		ReportFields f = r.Fields();
		f.len = bytes;
		r.Fields(f);
		return r;
	}

	std::string DiscoveryReply(const std::string& ip, std::string& why, std::chrono::milliseconds wait)
	{
		using asio::ip::udp;
		boost::system::error_code ec;
		const auto addr = asio::ip::make_address(ip, ec);
		if (ec) { why = "bad address " + ip; return {}; }

		asio::io_context io;
		udp::socket s{ io };
		s.open(udp::v4(), ec);
		if (!ec) s.set_option(udp::socket::reuse_address(true), ec);
		if (!ec) s.set_option(asio::socket_base::broadcast(true), ec);
		// The device answers to port 28243, as the library's discovery does
		if (!ec) s.bind(udp::endpoint(udp::v4(), 28243), ec);
		if (ec) { why = "UDP socket on port 28243: " + ec.message(); return {}; }
		const std::string req = "Discovery: Who is out there?\n";
		s.send_to(asio::buffer(req), udp::endpoint(addr, 28242), 0, ec);
		if (ec) { why = "send: " + ec.message(); return {}; }

		std::array<char, 1600> buf{};
		udp::endpoint from;
		std::size_t n = 0;
		bool done = false;
		s.async_receive_from(asio::buffer(buf), from, [&](const boost::system::error_code& e, std::size_t len) {
			ec = e; n = len; done = true;
		});
		const auto end = std::chrono::steady_clock::now() + wait;
		while (!done && std::chrono::steady_clock::now() < end)
			io.run_one_for(std::chrono::duration_cast<std::chrono::milliseconds>(end - std::chrono::steady_clock::now()));
		if (!done) { why = "no discovery reply from " + ip; return {}; }
		if (ec) { why = "receive: " + ec.message(); return {}; }
		return std::string(buf.data(), n);
	}

	std::shared_ptr<void> HoldTcpPort(std::uint16_t port, std::string& why)
	{
		struct Holder { asio::io_context io; tcp::acceptor a{ io }; };
		auto h = std::make_shared<Holder>();
		boost::system::error_code ec;
		h->a.open(tcp::v4(), ec);
#ifdef _WIN32
		// Without this, Windows lets a socket with SO_REUSEADDR (as the library's) bind the port too
		if (!ec) h->a.set_option(asio::detail::socket_option::boolean<SOL_SOCKET, SO_EXCLUSIVEADDRUSE>(true), ec);
#endif
		if (!ec) h->a.bind(tcp::endpoint(tcp::v4(), port), ec);
		if (ec) { why = "bind port " + std::to_string(port) + ": " + ec.message(); return nullptr; }
		return h;
	}

	long DiscoveryField(const std::string& reply, const std::string& name)
	{
		const std::string key = name + ": ";
		std::size_t pos = 0;
		while (pos < reply.size()) {
			const std::size_t eol = reply.find('\n', pos);
			const std::string line = reply.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
			if (line.compare(0, key.size(), key) == 0) return std::strtol(line.c_str() + key.size(), nullptr, 10);
			if (eol == std::string::npos) break;
			pos = eol + 1;
		}
		return -1;
	}

}
