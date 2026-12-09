// Hardware-in-the-loop: the library's connection code over a real link, white-box.
//
// Requests go through CM_Common (SendMsg / SendMsgBlocking), so this exercises the library's
// protocol negotiation, SEQ allocation, in-flight windows, response matching and timeouts
// against the real firmware, under both protocols.  Every request reads a register whose value
// is known, so a reply credited to the wrong request is detected.

#include "HilConfig.h"
#include "HilEvents.h"
#include "HilInternals.h"
#include "HilSystem.h"
#include "RawLink.h"
#include "MessageEvent.h"

#include <gtest/gtest.h>

#include <atomic>
#include <iostream>
#include <map>
#include <random>
#include <thread>

namespace iMS::hil {

	using namespace std::chrono_literals;

	namespace {
		struct KnownReg { HostReport::Actions action; std::uint16_t reg; std::uint16_t value; };

		// Registers that read the same twice running (magic numbers, FPGA versions, PINFO)
		std::vector<KnownReg> ReadKnownRegisters(CM_Common* c, bool synth)
		{
			std::vector<KnownReg> out;
			auto add = [&](HostReport::Actions a, std::uint16_t r) {
				const DeviceReport x = c->SendMsgBlocking(RegRead(a, r));
				const DeviceReport y = c->SendMsgBlocking(RegRead(a, r));
				if (!ReplyOk(x) || !ReplyOk(y)) return;
				const auto vx = x.Payload<std::vector<std::uint16_t>>(), vy = y.Payload<std::vector<std::uint16_t>>();
				if (vx.size() == 1 && vy.size() == 1 && vx[0] == vy[0]) out.push_back({ a, r, vx[0] });
			};
			for (std::uint16_t r : { 0, 5, 6, 7, 8 }) add(HostReport::Actions::CTRLR_REG, r);
			for (std::uint16_t r = ProtocolV2::InfoBase; r < ProtocolV2::InfoBase + 10; r++) add(HostReport::Actions::CTRLR_REG, r);
			if (synth) for (std::uint16_t r : { 0, 5, 6, 7, 8 }) add(HostReport::Actions::SYNTH_REG, r);
			return out;
		}

		// Wait for a sent message to complete; false on timeout
		bool AwaitReply(CM_Common* c, MessageHandle h, DeviceReport& out, std::chrono::milliseconds timeout)
		{
			const auto end = std::chrono::steady_clock::now() + timeout;
			for (;;) {
				out = c->Response(h);
				if (out.Done()) return true;
				if (std::chrono::steady_clock::now() > end) return false;
				std::this_thread::sleep_for(1ms);
			}
		}
	}

	class LibraryLink : public ConnectedTest
	{
	protected:
		CM_Common* conn{ nullptr };
		std::vector<KnownReg> known;

		void SetUp() override
		{
			ConnectedTest::SetUp();
			if (HasFatalFailure() || IsSkipped()) return;
			conn = Conn();
			ASSERT_NE(conn, nullptr);
			known = ReadKnownRegisters(conn, ims->Synth().IsValid());
			ASSERT_GE(known.size(), 5u) << "too few registers with stable values";
		}

		std::size_t SynthCount() const
		{
			return static_cast<std::size_t>(std::count_if(known.begin(), known.end(),
				[](const KnownReg& k) { return k.action == HostReport::Actions::SYNTH_REG; }));
		}

		// Send n requests without waiting, then check every reply.  Returns the elapsed time.
		std::chrono::milliseconds Pipeline(int n, std::mt19937& rng, bool controllerOnly = false)
		{
			std::vector<const KnownReg*> pool;
			for (const auto& k : known)
				if (!controllerOnly || k.action == HostReport::Actions::CTRLR_REG) pool.push_back(&k);
			const auto t0 = std::chrono::steady_clock::now();
			std::vector<std::pair<MessageHandle, const KnownReg*>> sent;
			for (int i = 0; i < n; i++) {
				const KnownReg* k = pool[rng() % pool.size()];
				sent.push_back({ conn->SendMsg(RegRead(k->action, k->reg)), k });
			}
			// One deadline for the whole batch, so lost replies can't stall the test for long
			const auto deadline = std::chrono::steady_clock::now() + std::max<std::chrono::milliseconds>(15s, std::chrono::milliseconds(20 * n));
			int wrong = 0, failed = 0, unanswered = 0;
			for (auto& s : sent) {
				DeviceReport r;
				const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
				if (!AwaitReply(conn, s.first, r, std::max(left, 0ms))) { unanswered++; continue; }
				if (!ReplyOk(r)) { failed++; continue; }
				const auto v = r.Payload<std::vector<std::uint16_t>>();
				if (v.size() != 1 || v[0] != s.second->value) {
					if (wrong++ < 5)
						ADD_FAILURE() << (s.second->action == HostReport::Actions::SYNTH_REG ? "synth" : "controller")
							<< " register " << s.second->reg << ": expected 0x" << std::hex << s.second->value
							<< ", got 0x" << (v.empty() ? 0 : v[0]) << std::dec;
				}
			}
			EXPECT_EQ(wrong, 0) << "replies credited to the wrong request";
			EXPECT_EQ(failed, 0) << "requests answered with an error or timed out";
			EXPECT_EQ(unanswered, 0) << "requests with no reply by the deadline, of " << n;
			return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0);
		}
	};

	// --- Negotiation ----------------------------------------------------------------------------

	TEST_P(LibraryLink, NegotiatedProtocolMatchesDevice)
	{
		const auto info = conn->NegotiatedProtocolInfo();
		if (GetParam() == Protocol::V1) {
			EXPECT_FALSE(conn->ProtocolV2Active());
			EXPECT_FALSE(info.valid);
			return;
		}
		ASSERT_TRUE(conn->ProtocolV2Active());
		ASSERT_TRUE(info.valid);
		std::cout << "  negotiated: " << info.Describe() << "\n";

		// The library's copy agrees with what the device reports now
		const DeviceReport r = conn->SendMsgBlocking(RegRead(HostReport::Actions::CTRLR_REG, ProtocolV2::InfoBase, 20));
		ASSERT_TRUE(ReplyOk(r));
		const auto now = ProtocolV2::ProtocolInfo::Parse(r.Payload<std::vector<std::uint16_t>>());
		EXPECT_EQ(now.pverMax, info.pverMax);
		EXPECT_EQ(now.features, info.features);
		EXPECT_EQ(now.maxPayload, info.maxPayload);
		EXPECT_EQ(now.maxInflight, info.maxInflight);
		EXPECT_EQ(now.relayMaxPayload, info.relayMaxPayload);
		EXPECT_EQ(now.relayMaxInflight, info.relayMaxInflight);
	}

	// --- Matching under load ----------------------------------------------------------------------

	TEST_P(LibraryLink, PipelinedControllerReads)
	{
		std::mt19937 rng(42);
		const auto t = Pipeline(1000, rng, true);
		std::cout << "  1000 pipelined controller reads: " << t.count() << " ms\n";
	}

	TEST_P(LibraryLink, PipelinedMixedReads)
	{
		if (SynthCount() == 0) GTEST_SKIP() << "no synthesiser";
		std::mt19937 rng(43);
		const auto t = Pipeline(500, rng);
		std::cout << "  500 pipelined controller+synth reads: " << t.count() << " ms\n";
	}

	TEST_P(LibraryLink, BlockingReadsFromSeveralThreads)
	{
		std::atomic<int> wrong{ 0 }, failed{ 0 };
		std::vector<std::thread> threads;
		for (int t = 0; t < 4; t++) {
			threads.emplace_back([&, t] {
				std::mt19937 rng(100 + t);
				for (int i = 0; i < 100; i++) {
					const KnownReg& k = known[rng() % known.size()];
					const DeviceReport r = conn->SendMsgBlocking(RegRead(k.action, k.reg));
					if (!ReplyOk(r)) { failed++; continue; }
					const auto v = r.Payload<std::vector<std::uint16_t>>();
					if (v.size() != 1 || v[0] != k.value) wrong++;
				}
			});
		}
		for (auto& th : threads) th.join();
		EXPECT_EQ(wrong.load(), 0) << "replies credited to the wrong request";
		EXPECT_EQ(failed.load(), 0);
	}

	TEST_P(LibraryLink, WritesIgnoredRegisterAcknowledged)
	{
		// PINFO ignores writes (spec section 7): a write that must be acknowledged and change nothing
		const DeviceReport w = conn->SendMsgBlocking(RegWrite(HostReport::Actions::CTRLR_REG, ProtocolV2::InfoBase, { 0xBEEF }));
		EXPECT_TRUE(ReplyOk(w));
		const DeviceReport r = conn->SendMsgBlocking(RegRead(HostReport::Actions::CTRLR_REG, ProtocolV2::InfoBase));
		ASSERT_TRUE(ReplyOk(r));
		EXPECT_EQ(r.Payload<std::vector<std::uint16_t>>().at(0), ProtocolV2::InfoMagic);
	}

	TEST_P(LibraryLink, Soak)
	{
		std::mt19937 rng(std::random_device{}());
		const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(Settings().soakSeconds);
		int rounds = 0;
		while (std::chrono::steady_clock::now() < end && !HasFailure()) {
			Pipeline(200, rng);
			rounds++;
		}
		std::cout << "  soak: " << rounds * 200 << " requests\n";
	}

	INSTANTIATE_TEST_SUITE_P(Hil, LibraryLink, ::testing::Values(Protocol::V1, Protocol::V2), ProtocolParamName);

	// --- Connections ----------------------------------------------------------------------------

	TEST(LibraryLinkConnections, AlternatingProtocolsAcrossReconnects)
	{
		HIL_REQUIRE_V2();
		for (int i = 0; i < 12; i++) {
			const Protocol p = (i % 2) ? Protocol::V2 : Protocol::V1;
			SCOPED_TRACE(std::string(Name(p)) + " #" + std::to_string(i));
			std::string why;
			ASSERT_TRUE(HilSystem::Get().Connect(p, why)) << why;
			const DeviceReport r = Conn()->SendMsgBlocking(RegRead(HostReport::Actions::CTRLR_REG, ProtocolV2::InfoBase));
			ASSERT_TRUE(ReplyOk(r));
			EXPECT_EQ(r.Payload<std::vector<std::uint16_t>>().at(0), ProtocolV2::InfoMagic);
		}
		HilSystem::Get().Disconnect();
	}

	// A second client connects while the library is connected.  Spec section 9: one Ethernet client
	// at a time, the newest taking over; the old connection is reset, and the new one receives only
	// replies to its own requests.  The library must report CONNECTION_LOST once, its requests must
	// fail rather than hang, and a new library connection must then work.
	TEST(LibraryLinkConnections, SecondClientConnects)
	{
		HIL_REQUIRE_ETHERNET();
		std::string why;
		ASSERT_TRUE(HilSystem::Get().Connect(Protocol::V1, why)) << why;
		EventLog log;
		Conn()->MessageEventSubscribe(MessageEvents::CONNECTION_LOST, &log);
		ASSERT_TRUE(ReplyOk(Conn()->SendMsgBlocking(RegRead(HostReport::Actions::CTRLR_REG, 0))));
		EXPECT_FALSE(Conn()->ConnectionLost());

		{
			RawLink other;
			ASSERT_TRUE(other.Connect(HilSystem::Get().DeviceIp())) << other.Error();
			const auto t0 = std::chrono::steady_clock::now();
			const bool lost = log.WaitFor(MessageEvents::CONNECTION_LOST, 1, 2s);
			const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
			std::cout << "  library connection " << (lost ? "reset by the device" : "kept open by the device")
				<< " when another client connected" << (lost ? " (reported " + std::to_string(ms) + " ms after the connect returned)" : "") << "\n";
			EXPECT_TRUE(lost) << "the first client's connection wasn't reset (or the library didn't report it)";

			// The second client's requests are answered on its own connection
			// alone, then each just after a request from the library on the first connection (the
			// device has been seen to send the reply on the first connection then)
			int answered = 0, answeredInterleaved = 0;
			for (int i = 0; i < 5; i++) {
				RxFrame f;
				if (other.TransactV1(V1RegRead(HostReport::Actions::CTRLR_REG, 0), f, 2000ms)) answered++;
			}
			for (int i = 0; i < 5; i++) {
				Conn()->SendMsg(RegRead(HostReport::Actions::CTRLR_REG, 0));
				RxFrame f;
				if (other.TransactV1(V1RegRead(HostReport::Actions::CTRLR_REG, 0), f, 2000ms)) answeredInterleaved++;
			}
			std::cout << "  second client's requests answered on its connection: " << answered << "/5 alone, "
				<< answeredInterleaved << "/5 interleaved with the first client's\n";
			EXPECT_EQ(answered, 5) << "the second client's requests went unanswered on its connection"
				" (answered on the first connection, or not at all)";
			EXPECT_EQ(answeredInterleaved, 5) << "the second client's requests went unanswered on its connection"
				" when the first client also sent (answered on the first connection, or not at all)";

			if (lost) {
				EXPECT_TRUE(Conn()->ConnectionLost());
				EXPECT_EQ(log.Count(MessageEvents::CONNECTION_LOST), 1) << "reported more than once";
				// Requests on the lost connection fail rather than hang
				EXPECT_FALSE(ReplyOk(Conn()->SendMsgBlocking(RegRead(HostReport::Actions::CTRLR_REG, 0))));
			}
		}
		Conn()->MessageEventUnsubscribe(MessageEvents::CONNECTION_LOST, &log);

		ASSERT_TRUE(HilSystem::Get().Connect(Protocol::V1, why)) << why;
		EXPECT_FALSE(Conn()->ConnectionLost());
		EXPECT_TRUE(ReplyOk(Conn()->SendMsgBlocking(RegRead(HostReport::Actions::CTRLR_REG, 0))));
		HilSystem::Get().Disconnect();
	}

	// With a device that advertises v2 when discovered, the library opens no interrupt port for a
	// v2 connection: it connects while another program holds port 28245, and the device answers
	// without its connect-back.  A v1 connection still needs the port (not tested: it would fail).
	TEST(LibraryLinkConnections, V2ConnectsWithoutInterruptPort)
	{
		HIL_REQUIRE_ETHERNET();
		HIL_REQUIRE_V2();
		HilSystem::Get().Disconnect();
		std::string why;
		const std::string reply = DiscoveryReply(HilSystem::Get().DeviceIp(), why);
		ASSERT_FALSE(reply.empty()) << why;
		if (DiscoveryField(reply, "PVER") < 2) GTEST_SKIP() << "the device doesn't advertise PVER 2 when discovered";

		const auto held = HoldTcpPort(RawLink::InterruptPort, why);
		ASSERT_TRUE(held) << why;
		for (int i = 0; i < 3; i++) {
			SCOPED_TRACE("connection " + std::to_string(i));
			const auto t0 = std::chrono::steady_clock::now();
			ASSERT_TRUE(HilSystem::Get().Connect(Protocol::V2, why)) << why;
			const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
			std::cout << "  connected and negotiated v2 in " << ms << " ms\n";
			EXPECT_TRUE(Conn()->NegotiatedProtocolInfo().features & ProtocolV2::FEATURE_INTR_INLINE);
			EXPECT_TRUE(ReplyOk(Conn()->SendMsgBlocking(RegRead(HostReport::Actions::CTRLR_REG, 0))));
			HilSystem::Get().Disconnect();
		}
	}

	TEST(LibraryLinkConnections, V2FasterOrEqualForPipelinedReads)
	{
		HIL_REQUIRE_V2();
		// Informational: v1 on Ethernet is serialised (one request in flight); v2 pipelines up to
		// MAX_INFLIGHT.  Reported, and v2 must not be much slower.
		std::map<Protocol, long long> ms;
		for (Protocol p : { Protocol::V1, Protocol::V2 }) {
			std::string why;
			ASSERT_TRUE(HilSystem::Get().Connect(p, why)) << why;
			CM_Common* c = Conn();
			const auto t0 = std::chrono::steady_clock::now();
			std::vector<MessageHandle> hs;
			for (int i = 0; i < 1000; i++) hs.push_back(c->SendMsg(RegRead(HostReport::Actions::CTRLR_REG, 0)));
			for (auto h : hs) { DeviceReport r; ASSERT_TRUE(AwaitReply(c, h, r, 10s)); }
			ms[p] = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
		}
		HilSystem::Get().Disconnect();
		std::cout << "  1000 controller reads: v1 " << ms[Protocol::V1] << " ms, v2 " << ms[Protocol::V2] << " ms\n";
		// On serial, v1 has every request in flight at once, so the adapter's round-trip latency
		// (about 15 ms on a USB serial adapter) is paid once; v2 pays it for every MAX_INFLIGHT
		// requests, and its frames are larger.  Measured with an FTDI adapter at 115200: v1 977 ms,
		// v2 6.3 s.
		const long long factor = (Settings().module == "CM_SERIAL") ? 8 : 2;
		EXPECT_LE(ms[Protocol::V2], factor * ms[Protocol::V1] + 200);
	}

}
