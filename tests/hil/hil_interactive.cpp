// Hardware-in-the-loop: tests that need the operator to unplug and reconnect the system's network
// cable.  Run with --ims-interactive (IMS_HIL_INTERACTIVE=1), normally on their own:
//     --ims-interactive --gtest_filter=Hil/Interactive*
//
// The controller and synthesiser can't be separated on current hardware (they share a PCB
// header or an FPGA), so the relay's synth-removal handling (spec section 10: NO_TARGET, RELAY_*
// in PINFO) can't be exercised here.  What the operator can do is take the system off the
// network, and that is what these tests check: no reply is ever credited to the wrong request
// while the link is down, and the system can be used again once it is back.

#include "HilConfig.h"
#include "HilEvents.h"
#include "HilInternals.h"
#include "HilSystem.h"
#include "MessageEvent.h"

#include <gtest/gtest.h>

#include <atomic>
#include <iostream>
#include <string>
#include <thread>

namespace iMS::hil {

	using namespace std::chrono_literals;

	namespace {
		void Prompt(const std::string& what)
		{
			std::cout << "\n  >>> " << what << "\n  >>> Press Enter when done: " << std::flush;
			std::string line;
			std::getline(std::cin, line);
		}

		struct Known { HostReport::Actions action; std::uint16_t reg; std::uint16_t value; };
	}

	class Interactive : public ConnectedTest
	{
	protected:
		void SetUp() override
		{
			if (!Settings().interactive) GTEST_SKIP() << "needs an operator; run with --ims-interactive";
			HIL_REQUIRE_ETHERNET();
			ConnectedTest::SetUp();
		}

		// Magic numbers of controller and synthesiser: fixed values to check every reply against
		std::vector<Known> ReadKnown()
		{
			std::vector<Known> k;
			for (auto a : { HostReport::Actions::CTRLR_REG, HostReport::Actions::SYNTH_REG }) {
				const DeviceReport r = Conn()->SendMsgBlocking(RegRead(a, 0));
				if (ReplyOk(r)) k.push_back({ a, 0, r.Payload<std::vector<std::uint16_t>>().at(0) });
			}
			return k;
		}
	};

	// Unplug the network cable during traffic, then plug it back in
	TEST_P(Interactive, NetworkCableUnpluggedDuringTraffic)
	{
		const auto known = ReadKnown();
		ASSERT_EQ(known.size(), 2u);
		EventLog lostLog;
		Conn()->MessageEventSubscribe(MessageEvents::CONNECTION_LOST, &lostLog);

		std::atomic<bool> stop{ false };
		std::atomic<int> ok{ 0 }, failed{ 0 }, wrong{ 0 };
		std::thread traffic([&] {
			int i = 0;
			while (!stop) {
				const Known& k = known[i++ % known.size()];
				const DeviceReport r = Conn()->SendMsgBlocking(RegRead(k.action, k.reg));
				if (!ReplyOk(r)) { failed++; std::this_thread::sleep_for(20ms); continue; }
				const auto v = r.Payload<std::vector<std::uint16_t>>();
				if (v.size() != 1 || v[0] != k.value) wrong++;
				else ok++;
			}
		});

		Prompt("Traffic is running. Unplug the controller's network cable, wait about 5 seconds, then plug it back in");
		const int okAtReplug = ok.load();
		// TCP normally survives a short break: traffic resumes on the same connection
		const auto end = std::chrono::steady_clock::now() + 20s;
		while (ok.load() == okAtReplug && std::chrono::steady_clock::now() < end) std::this_thread::sleep_for(100ms);
		const bool resumed = ok.load() > okAtReplug;
		// If the connection didn't survive, the host's TCP gives it up within about 20 s of the
		// unplug (Windows: 5 retransmissions), and the library must say so
		const bool lost = resumed ? (lostLog.Count(MessageEvents::CONNECTION_LOST) > 0)
			: lostLog.WaitFor(MessageEvents::CONNECTION_LOST, 1, 30s);
		stop = true;
		traffic.join();
		Conn()->MessageEventUnsubscribe(MessageEvents::CONNECTION_LOST, &lostLog);

		std::cout << "  " << ok << " OK, " << failed << " failed, " << wrong << " wrong value; traffic "
			<< (resumed ? "resumed on the same connection" : "did not resume on the same connection")
			<< "; connection " << (lost ? "reported lost" : "not reported lost") << "\n";
		EXPECT_EQ(wrong.load(), 0) << "a reply was credited to the wrong request";
		EXPECT_GT(failed.load(), 0) << "no request failed: was the cable unplugged?";
		EXPECT_NE(resumed, lost) << (resumed ? "traffic resumed, but the connection was reported lost"
			: "traffic stopped, but the library never reported the connection lost");
		EXPECT_LE(lostLog.Count(MessageEvents::CONNECTION_LOST), 1) << "reported more than once";

		// Whatever happened to the old connection, a new one works
		std::string why;
		ASSERT_TRUE(HilSystem::Get().Connect(GetParam(), why)) << why;
		for (const auto& k : known) {
			const DeviceReport r = Conn()->SendMsgBlocking(RegRead(k.action, k.reg));
			ASSERT_TRUE(ReplyOk(r));
			EXPECT_EQ(r.Payload<std::vector<std::uint16_t>>().at(0), k.value);
		}
	}

	// Unplug the cable while disconnected: connecting fails cleanly, then works once it's back
	TEST_P(Interactive, ConnectWhileUnplugged)
	{
		HilSystem::Get().Disconnect();
		Prompt("Unplug the controller's network cable");
		std::string why;
		const auto t0 = std::chrono::steady_clock::now();
		bool connected = HilSystem::Get().Connect(GetParam(), why);
		const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0);
		std::cout << "  connect with the cable unplugged: " << (connected ? "succeeded?!" : why) << " after " << took.count() << " ms\n";
		EXPECT_FALSE(connected);
		EXPECT_LT(took, 30s) << "connecting took too long to give up";

		Prompt("Plug the network cable back in (wait for the link light)");
		const auto end = std::chrono::steady_clock::now() + 30s;
		while (!(connected = HilSystem::Get().Connect(GetParam(), why)) && std::chrono::steady_clock::now() < end)
			std::this_thread::sleep_for(1s);
		ASSERT_TRUE(HilSystem::Get().Connected()) << why;
		EXPECT_TRUE(ReplyOk(Conn()->SendMsgBlocking(RegRead(HostReport::Actions::SYNTH_REG, 0))));
	}

	INSTANTIATE_TEST_SUITE_P(Hil, Interactive, ::testing::Values(Protocol::V1, Protocol::V2), ProtocolParamName);

}
