// CM_Common behaviour exercised through the CM_TEST simulated connection
#include "TestHelpers.h"

#include <mutex>
#include <thread>

using namespace iMS;
using namespace iMS::test;
using namespace std::chrono_literals;

TEST(CmTestLifecycle, SendWhileClosedReturnsNullMessage)
{
	CM_TEST conn;
	EXPECT_FALSE(conn.Open());
	EXPECT_EQ(conn.SendMsg(LutWrite(0)), NullMessage);
}

TEST(CmTestLifecycle, ConnectAndDisconnect)
{
	CM_TEST conn;
	conn.Connect("");
	EXPECT_TRUE(conn.Open());
	conn.Disconnect();
	EXPECT_FALSE(conn.Open());
	// Reconnecting works
	conn.Connect("");
	EXPECT_TRUE(conn.Open());
}

TEST_F(CmTest, RecordsWireBytesOfEachMessage)
{
	HostReport r = LutWrite(0x10, { 1, 2, 3, 4 });
	const Bytes expected = r.SerialStream();

	auto h = conn.SendMsg(r);
	EXPECT_EQ(conn.WaitForStatus(h, 1s), Message::Status::RX_OK);

	auto sent = conn.SentFrames();
	ASSERT_EQ(sent.size(), 1u);
	EXPECT_EQ(sent[0], expected);
}

TEST_F(CmTest, DefaultDeviceReadsBackWrittenRegister)
{
	EXPECT_EQ(conn.WaitForStatus(conn.SendMsg(SynthRegWrite(0x40, 0xBEEF)), 1s), Message::Status::RX_OK);

	DeviceReport resp = conn.SendMsgBlocking(SynthRegRead(0x40));
	EXPECT_TRUE(resp.Done());
	EXPECT_EQ(resp.Fields().addr, 0x40);
	EXPECT_EQ(resp.Payload<std::vector<std::uint16_t>>().at(0), 0xBEEF);
	EXPECT_TRUE(events.WaitFor(MessageEvents::RESPONSE_RECEIVED, 2));
}

TEST_F(CmTest, MissingResponseTimesOut)
{
	conn.SetResponder([](const Bytes&) { return Bytes{}; });

	auto h = conn.SendMsg(LutWrite(0x10));
	EXPECT_EQ(conn.WaitForStatus(h, 2s), Message::Status::TIMEOUT_ON_RXCV);
	EXPECT_TRUE(events.WaitFor(MessageEvents::RESPONSE_TIMED_OUT, 1));
}

TEST_F(CmTest, ErrorResponseIsReported)
{
	conn.SetResponder([](const Bytes& req) { return CM_TEST::ErrorResponse(req); });

	auto h = conn.SendMsg(LutWrite(0x10));
	EXPECT_EQ(conn.WaitForStatus(h, 1s), Message::Status::RX_ERROR_VALID);
	EXPECT_TRUE(events.WaitFor(MessageEvents::RESPONSE_ERROR_VALID, 1));
}

TEST_F(CmTest, SendErrorIsReported)
{
	conn.FailNextSends(1);

	auto h = conn.SendMsg(LutWrite(0x10));
	EXPECT_EQ(conn.WaitForStatus(h, 1s), Message::Status::SEND_ERROR);
	EXPECT_TRUE(events.WaitFor(MessageEvents::SEND_ERROR, 1));

	// The connection carries on afterwards
	EXPECT_EQ(conn.WaitForStatus(conn.SendMsg(LutWrite(0x18)), 1s), Message::Status::RX_OK);
}

TEST_F(CmTest, MergedResponsesMatchTheirMessages)
{
	// Collect the replies and deliver them as one block, as a TCP read might
	std::vector<Bytes> replies;
	std::mutex mtx;
	conn.SetResponder([&](const Bytes& req) {
		std::scoped_lock l(mtx);
		replies.push_back(CM_TEST::OkResponse(req));
		return Bytes{};
	});

	auto a = conn.SendMsg(LutWrite(0x10));
	auto b = conn.SendMsg(LutWrite(0x18));
	auto c = conn.SendMsg(LutWrite(0x20));
	ASSERT_TRUE(conn.WaitForSent(3, 1s));

	Bytes block;
	{
		std::scoped_lock l(mtx);
		for (auto& r : replies) block.insert(block.end(), r.begin(), r.end());
	}
	conn.InjectRx(block);

	EXPECT_EQ(conn.WaitForStatus(a, 1s), Message::Status::RX_OK);
	EXPECT_EQ(conn.WaitForStatus(b, 1s), Message::Status::RX_OK);
	EXPECT_EQ(conn.WaitForStatus(c, 1s), Message::Status::RX_OK);
}

TEST_F(CmTest, SplitResponseWithLeadingGarbage)
{
	Bytes reply;
	conn.SetResponder([&](const Bytes& req) {
		reply = CM_TEST::OkResponse(req, { 0x34, 0x12 });
		return Bytes{};
	});

	auto h = conn.SendMsg(SynthRegRead(0x40));
	ASSERT_TRUE(conn.WaitForSent(1, 1s));

	conn.InjectRx(Bytes{ 0xAA, 0xBB });
	conn.InjectRx(Bytes(reply.begin(), reply.begin() + 4));
	std::this_thread::sleep_for(30ms);
	conn.InjectRx(Bytes(reply.begin() + 4, reply.end()));

	ASSERT_EQ(conn.WaitForStatus(h, 1s), Message::Status::RX_OK);
	EXPECT_EQ(conn.Response(h).Payload<std::vector<std::uint16_t>>().at(0), 0x1234);
}

TEST_F(CmTest, ResponseWithBadCrcIsRejected)
{
	conn.SetResponder([](const Bytes& req) {
		Bytes r = CM_TEST::OkResponse(req);
		r.back() ^= 0xFF;
		return r;
	});

	auto h = conn.SendMsg(LutWrite(0x10));
	EXPECT_EQ(conn.WaitForStatus(h, 2s), Message::Status::RX_ERROR_INVALID);
	EXPECT_TRUE(events.WaitFor(MessageEvents::RESPONSE_ERROR_CRC, 1));
}

TEST_F(CmTest, InterruptRaisesEvent)
{
	conn.InjectRx(CM_TEST::InterruptFrame(0x0003, { 0x01, 0x00 }));

	EXPECT_TRUE(events.WaitFor(MessageEvents::INTERRUPT_RECEIVED, 1));
}

TEST_F(CmTest, HeldMessagesStayUnsentUntilReleased)
{
	conn.HoldTransmit(true);
	auto h = conn.SendMsg(LutWrite(0x10));
	std::this_thread::sleep_for(50ms);
	EXPECT_EQ(conn.SentCount(), 0u);
	EXPECT_EQ(conn.FindMessage(h)->getStatus(), Message::Status::UNSENT);

	conn.HoldTransmit(false);
	EXPECT_EQ(conn.WaitForStatus(h, 1s), Message::Status::RX_OK);
}

TEST_F(CmTest, SerialisedSenderWaitsForEachResponse)
{
	conn.SetMessageSerialisation(true);

	// No replies: with serialisation on, the second message must not go out
	// until the first has completed (here, by timing out)
	conn.SetResponder([](const Bytes&) { return Bytes{}; });
	auto a = conn.SendMsg(LutWrite(0x10));
	auto b = conn.SendMsg(LutWrite(0x18));

	ASSERT_TRUE(conn.WaitForSent(1, 1s));
	std::this_thread::sleep_for(50ms);
	EXPECT_EQ(conn.SentCount(), 1u);

	EXPECT_EQ(conn.WaitForStatus(a, 2s), Message::Status::TIMEOUT_ON_RXCV);
	ASSERT_TRUE(conn.WaitForSent(2, 1s));
	EXPECT_EQ(conn.WaitForStatus(b, 2s), Message::Status::TIMEOUT_ON_RXCV);
}

// KNOWN BUG, disabled until fixed.  An interrupt with more than 4 data bytes is queued as an
// (int, data) event, but CM_Common::TriggerPendingEvents only dispatches a payload of type
// std::vector<std::uint8_t>, not std::pair<int, std::vector<std::uint8_t>>, so the event is
// never raised.
TEST_F(CmTest, DISABLED_LongInterruptRaisesEvent)
{
	conn.InjectRx(CM_TEST::InterruptFrame(0x0003, { 1, 2, 3, 4, 5, 6 }));
	EXPECT_TRUE(events.WaitFor(MessageEvents::INTERRUPT_RECEIVED, 1));
}

// --- Responses reordered across targets ------------------------------------------------------
//
// The controller answers its own requests at once but relays synthesiser requests, so a
// controller reply can overtake earlier synthesiser requests (seen on an iMSP with v1 pipelined
// on Ethernet).  Order holds within each target.  Every request must still get its own reply.

class CrossTargetReorder : public CmTest, public ::testing::WithParamInterface<Protocol>
{
protected:
	// Send the requests, hold every reply, then deliver all controller replies before all
	// synthesiser replies, and check each request got the value for its own address
	void Run(const std::vector<bool>& synth)
	{
		// v2: a window big enough for every request to be sent before any reply arrives
		if (GetParam() == Protocol::V2) conn.UseProtocolV2(64);
		std::vector<Bytes> ctrlrReplies, synthReplies;
		std::mutex mtx;
		conn.SetResponder([&](const Bytes& req) {
			const auto r = CM_TEST::ParseRequest(req);
			const Bytes reply = CM_TEST::OkResponse(req, Value16(static_cast<std::uint16_t>(0x1000 + r.addr)));
			std::scoped_lock l(mtx);
			(IsSynth(r) ? synthReplies : ctrlrReplies).push_back(reply);
			return Bytes{};
		});

		std::vector<std::pair<MessageHandle, std::uint16_t>> sent;
		for (std::size_t i = 0; i < synth.size(); i++) {
			const auto addr = static_cast<std::uint16_t>(0x20 + i);
			sent.push_back({ conn.SendMsg(synth[i] ? SynthRegRead(addr) : CtrlrRegRead(addr)), addr });
		}
		ASSERT_TRUE(conn.WaitForSent(synth.size(), 2s));

		Bytes block;
		{
			std::scoped_lock l(mtx);
			for (auto& r : ctrlrReplies) block.insert(block.end(), r.begin(), r.end());
			for (auto& r : synthReplies) block.insert(block.end(), r.begin(), r.end());
		}
		conn.InjectRx(block);

		for (auto& s : sent) {
			EXPECT_EQ(conn.WaitForStatus(s.first, 2s), Message::Status::RX_OK) << "address " << s.second;
			EXPECT_EQ(ValueOf(s.first), 0x1000 + s.second) << "address " << s.second;
		}
	}

	static bool IsSynth(const CM_TEST::Request& r)
	{
		return r.v2 ? (r.space & 0x7F) == 1 : r.space == static_cast<std::uint8_t>(ReportTypes::HOST_REPORT_ID_SYNTH);
	}
};

TEST_P(CrossTargetReorder, ControllerRepliesOvertakeSynthRequests)
{
	Run({ true, false, true, false, true, false, true, false });
}

// More synthesiser requests ahead of a controller request than the matcher's lookahead
TEST_P(CrossTargetReorder, ControllerReplyBehindLongSynthBacklog)
{
	std::vector<bool> synth(40, true);
	synth.push_back(false);
	synth.push_back(true);
	synth.push_back(false);
	Run(synth);
}

INSTANTIATE_TEST_SUITE_P(, CrossTargetReorder, ::testing::Values(Protocol::V1, Protocol::V2),
	[](const ::testing::TestParamInfo<Protocol>& i) { return std::string(Name(i.param)); });
