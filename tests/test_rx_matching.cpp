// Request/response matching before, during and after communication errors.
//
// Every test checks the same two things:
//	1. No message ever completes with another message's reply.  Each read goes to its own address
//	   and the simulated device answers with a value derived from that address, so a reply given
//	   to the wrong message shows up as a wrong value.
//	2. Communication recovers.  Requests made after the error get their own replies.
//
// Protocol v1 replies carry no sequence number.  The host matches each reply to the oldest
// outstanding request with the same report type, action and (where echoed) address.  When two
// outstanding requests are identical, only their order can tell their replies apart; the
// IdenticalRequests tests show what that means after an error.
//
// Protocol v2 (09-26-015-SPEC-001) puts a sequence number in every request and its reply.  The
// fault suites and the randomised tests run under both protocols, and the v1 limitations have
// v2 counterparts that pass (see "Fixed by protocol v2" below).  Tests of v1-only matching rules
// (address checks, oldest-outstanding order) run under v1 only.  test_protocol_v2.cpp has the
// v2-specific tests.
#include "TestHelpers.h"

#include <deque>
#include <mutex>
#include <ostream>
#include <random>
#include <set>
#include <thread>
#include <tuple>
#include <vector>

using namespace iMS;
using namespace iMS::test;
using namespace std::chrono_literals;

namespace {

	// The faults the simulated device (or link) can apply to one request
	enum class Fault {
		None,            // normal reply
		NoReply,         // reply lost
		LateReply,       // reply held back and delivered just before the next request's reply
		BadCrc,          // reply corrupted in transit
		DeviceError,     // device reports an error (DATA_OK clear, address not echoed)
		NoiseBefore,     // line noise in front of the reply
		SplitReply,      // reply arrives in two pieces with a gap between them
		Truncated,       // a frame header that never completes, then nothing
		InterruptBefore, // an unsolicited interrupt in front of the reply
		StrayBefore,     // a reply to a request nobody made, in front of the real reply
		DuplicateReply,  // reply sent twice
		SendFailure,     // request never leaves the host
	};

	const char* Name(Fault f)
	{
		switch (f) {
		case Fault::None: return "None";
		case Fault::NoReply: return "NoReply";
		case Fault::LateReply: return "LateReply";
		case Fault::BadCrc: return "BadCrc";
		case Fault::DeviceError: return "DeviceError";
		case Fault::NoiseBefore: return "NoiseBefore";
		case Fault::SplitReply: return "SplitReply";
		case Fault::Truncated: return "Truncated";
		case Fault::InterruptBefore: return "InterruptBefore";
		case Fault::StrayBefore: return "StrayBefore";
		case Fault::DuplicateReply: return "DuplicateReply";
		case Fault::SendFailure: return "SendFailure";
		}
		return "?";
	}

	// gtest prints parameters with this
	[[maybe_unused]] std::ostream& operator<<(std::ostream& os, Fault f) { return os << Name(f); }

	// The status the faulted message itself should end with when requests are sent one at a time.
	//	v1 hands a reply with a bad CRC to the oldest outstanding request as an error; v2 can't
	//	trust the SEQ in a damaged frame, so it discards the frame and the request times out.
	Message::Status ExpectedStatus(Fault f, Protocol p = Protocol::V1)
	{
		switch (f) {
		case Fault::NoReply:
		case Fault::LateReply:
		case Fault::Truncated:   return Message::Status::TIMEOUT_ON_RXCV;
		case Fault::BadCrc:      return (p == Protocol::V2) ? Message::Status::TIMEOUT_ON_RXCV : Message::Status::RX_ERROR_INVALID;
		case Fault::DeviceError: return Message::Status::RX_ERROR_VALID;
		case Fault::SendFailure: return Message::Status::SEND_ERROR;
		default:                 return Message::Status::RX_OK;
		}
	}

	// The value the device returns for a read of this address
	std::uint16_t ValueFor(std::uint16_t addr)
	{
		return static_cast<std::uint16_t>(addr ^ 0xA5A5);
	}

	// Never used by any request, so a reply to it matches nothing
	constexpr std::uint16_t UnusedAddr = 0xFFF0;

	// A request nobody made, of the same kind as req: v1 with an unused address, v2 also with a
	//	SEQ that isn't in use.  A reply to it must match nothing.
	Bytes StrayRequest(const Bytes& req)
	{
		if (CM_TEST::IsV2Frame(req)) {
			ProtocolV2::Header h = CM_TEST::ParseRequest(req).hdr;
			h.seq = static_cast<std::uint16_t>(h.seq + 0x8000);
			h.addr = UnusedAddr;
			return ProtocolV2::BuildFrame(h, {});
		}
		Bytes stray = req;
		stray[5] = UnusedAddr & 0xFF;
		stray[6] = UnusedAddr >> 8;
		return stray;
	}

	// A device that answers synth register reads, applying a planned fault to each request in turn.
	//	It answers in the protocol of each request.
	class ScriptedDevice
	{
	public:
		explicit ScriptedDevice(CM_TEST& conn) : m_conn(conn) {}

		// Plan the fault for the next request the device receives (default: none)
		void Plan(Fault f)
		{
			std::scoped_lock l(m_mtx);
			m_plan.push_back(f);
		}

		Bytes operator()(const Bytes& req)
		{
			Fault f = Fault::None;
			Bytes held;
			{
				std::scoped_lock l(m_mtx);
				if (!m_plan.empty()) { f = m_plan.front(); m_plan.pop_front(); }
				std::swap(held, m_held);
			}

			const CM_TEST::Request r = CM_TEST::ParseRequest(req);
			const auto addr = static_cast<std::uint16_t>(r.addr);
			const Bytes reply = r.read ? CM_TEST::OkResponse(req, Value16(ValueFor(addr))) : CM_TEST::OkResponse(req);

			switch (f) {
			case Fault::NoReply:
				return held;
			case Fault::LateReply: {
				std::scoped_lock l(m_mtx);
				m_held = reply;
				return held;
			}
			case Fault::BadCrc:
				return held + CM_TEST::Corrupt(reply);
			case Fault::DeviceError:
				return held + CM_TEST::ErrorResponse(req);
			case Fault::NoiseBefore:
				return held + Bytes{ 0xAA, 0x55, 0x00, 0xFF, 0x7E } + reply;
			case Fault::SplitReply:
				m_conn.InjectRx(held + Bytes(reply.begin(), reply.begin() + 5));
				std::this_thread::sleep_for(30ms);
				return Bytes(reply.begin() + 5, reply.end());
			case Fault::Truncated:
				// v1: a synth reply header announcing 255 data bytes that never arrive.
				//	v2: the start of the reply frame, never closed.
				if (r.v2) return held + Bytes(reply.begin(), reply.begin() + 6);
				return held + Bytes{ 0x02, 0x47, 0x00, 0xFF, 0x00 };
			case Fault::InterruptBefore:
				if (r.v2) {
					std::scoped_lock l(m_mtx);
					return held + CM_TEST::InterruptFrameV2(m_intrSeq++, 0x0005, { 0x01, 0x00 }) + reply;
				}
				return held + CM_TEST::InterruptFrame(0x0005, { 0x01, 0x00 }) + reply;
			case Fault::StrayBefore:
				return held + CM_TEST::OkResponse(StrayRequest(req), Value16(0xDEAD)) + reply;
			case Fault::DuplicateReply:
				return held + reply + reply;
			default:
				return held + reply;
			}
		}

	private:
		CM_TEST& m_conn;
		std::mutex m_mtx;
		std::deque<Fault> m_plan;
		Bytes m_held;
		std::uint16_t m_intrSeq = 0;
	};

	class RxMatching : public CmTest
	{
	protected:
		ScriptedDevice device{ conn };
		std::uint16_t nextAddr = 0x0100;
		// Set by a derived fixture before SetUp() runs
		Protocol protocol = Protocol::V1;

		std::mutex failMutex;
		std::set<std::uint16_t> failAddrs;

		void SetUp() override
		{
			CmTest::SetUp();
			UseProtocol(protocol);
			conn.SetResponder([this](const Bytes& req) { return device(req); });
			conn.FailSendsWhere([this](const Bytes& req) {
				std::scoped_lock l(failMutex);
				return failAddrs.count(static_cast<std::uint16_t>(CM_TEST::ParseRequest(req).addr)) > 0;
			});
		}

		// For requests sent one at a time: the status the next request should end with, given
		//	its fault and what came before.
		//
		//	A request that timed out with no reply stays first in line for a late reply (up to 5 s).
		//	A reply with a bad CRC goes to the oldest outstanding request, and an error reply
		//	doesn't echo the address.  So if one of these follows a request still waiting for its
		//	reply, the earlier request takes it as its late reply, and the new request times out
		//	(and is then the one waiting).  No data is misattributed either way.
		//
		//	Under v2 every reply carries its request's SEQ, so earlier faults make no difference.
		Message::Status ExpectSequential(Fault f)
		{
			Message::Status s = ExpectedStatus(f, protocol);
			if (protocol == Protocol::V2) return s;
			switch (f) {
			case Fault::NoReply:
			case Fault::Truncated:
				waitingForLateReply = true;
				break;
			case Fault::BadCrc:
			case Fault::DeviceError:
				if (waitingForLateReply) s = Message::Status::TIMEOUT_ON_RXCV;
				break;
			case Fault::SendFailure:
				break;
			default:
				// A reply that matches by address shows the earlier reply was lost; a late reply
				//	(LateReply) is delivered just before the next request's reply and absorbed
				waitingForLateReply = false;
				break;
			}
			return s;
		}
		bool waitingForLateReply = false;

		struct Sent {
			MessageHandle handle;
			std::uint16_t addr;
			Fault fault;
		};

		// Send a read of a new address with the given fault applied
		Sent Read(Fault f = Fault::None)
		{
			const std::uint16_t addr = nextAddr++;
			if (f == Fault::SendFailure) {
				std::scoped_lock l(failMutex);
				failAddrs.insert(addr);
			}
			else device.Plan(f);
			return { conn.SendMsg(SynthRegRead(addr)), addr, f };
		}

		// Send a read and wait for it to complete
		Sent ReadAndWait(Fault f = Fault::None)
		{
			Sent s = Read(f);
			conn.WaitForStatus(s.handle, 2s);
			return s;
		}

		// Never: a message completing with a reply meant for another
		void ExpectNotMisattributed(const Sent& s)
		{
			auto m = conn.FindMessage(s.handle);
			ASSERT_NE(m, nullptr);
			if (m->getStatus() == Message::Status::RX_OK) {
				EXPECT_EQ(m->Response().Fields().addr, s.addr) << "message " << s.handle << " got another request's reply";
				EXPECT_EQ(ValueOf(s.handle), ValueFor(s.addr)) << "message " << s.handle << " got another request's data";
			}
		}

		// The read completed normally, with its own data
		void ExpectGood(const Sent& s)
		{
			EXPECT_EQ(conn.WaitForStatus(s.handle, 2s), Message::Status::RX_OK) << "read of 0x" << std::hex << s.addr;
			ExpectNotMisattributed(s);
		}
	};

}

namespace {

	// Fault tests run under both protocols
	using ProtocolAndFault = std::tuple<Protocol, Fault>;

	std::string ProtocolAndFaultName(const ::testing::TestParamInfo<ProtocolAndFault>& info)
	{
		return std::string(Name(std::get<0>(info.param))) + "_" + Name(std::get<1>(info.param));
	}

	const auto AllFaultValues = ::testing::Values(Fault::None, Fault::NoReply, Fault::LateReply, Fault::BadCrc,
		Fault::DeviceError, Fault::NoiseBefore, Fault::SplitReply, Fault::Truncated, Fault::InterruptBefore,
		Fault::StrayBefore, Fault::DuplicateReply, Fault::SendFailure);

	class RxMatchingFault : public RxMatching, public ::testing::WithParamInterface<ProtocolAndFault>
	{
	protected:
		void SetUp() override
		{
			protocol = std::get<0>(GetParam());
			RxMatching::SetUp();
		}
		Fault fault() const { return std::get<1>(GetParam()); }
	};

	// Tests that run under either protocol
	class RxMatchingEither : public RxMatching, public ::testing::WithParamInterface<Protocol>
	{
	protected:
		void SetUp() override
		{
			protocol = GetParam();
			RxMatching::SetUp();
		}
	};

	std::string ProtocolName(const ::testing::TestParamInfo<Protocol>& info)
	{
		return Name(info.param);
	}

}

// ---------------------------------------------------------------------------------------------
// One fault in a sequence of requests sent one at a time: good before, the expected outcome for
// the faulted request, good after.
// ---------------------------------------------------------------------------------------------

class RxMatchingSequential : public RxMatchingFault {};

TEST_P(RxMatchingSequential, RecoversAfterFault)
{
	const Fault fault = this->fault();

	for (int i = 0; i < 3; i++) ExpectGood(ReadAndWait());

	Sent faulted = ReadAndWait(fault);
	EXPECT_EQ(conn.FindMessage(faulted.handle)->getStatus(), ExpectedStatus(fault, protocol));
	ExpectNotMisattributed(faulted);

	// The next request is the one most at risk: a late or stray reply could be taken for its own
	for (int i = 0; i < 3; i++) ExpectGood(ReadAndWait());

	if (fault == Fault::InterruptBefore) EXPECT_TRUE(events.WaitFor(MessageEvents::INTERRUPT_RECEIVED, 1));
}

INSTANTIATE_TEST_SUITE_P(AllFaults, RxMatchingSequential,
	::testing::Combine(::testing::Values(Protocol::V1, Protocol::V2), AllFaultValues), ProtocolAndFaultName);

// ---------------------------------------------------------------------------------------------
// One fault in the middle of a burst of requests sent without waiting (several outstanding at
// once).  Requests before the fault complete normally, nothing is misattributed, and a second
// burst afterwards is entirely good.
// ---------------------------------------------------------------------------------------------

class RxMatchingPipelined : public RxMatchingFault {};

TEST_P(RxMatchingPipelined, RecoversAfterFault)
{
	const Fault fault = this->fault();
	constexpr int BurstSize = 16;
	constexpr int FaultAt = 8;

	std::vector<Sent> burst1;
	for (int i = 0; i < BurstSize; i++) burst1.push_back(Read(i == FaultAt ? fault : Fault::None));
	for (auto& s : burst1) conn.WaitForStatus(s.handle, 2s);

	for (int i = 0; i < FaultAt; i++) ExpectGood(burst1[i]);
	for (auto& s : burst1) ExpectNotMisattributed(s);

	// Let any stalled partial frame be cleared before the next burst
	std::this_thread::sleep_for(std::chrono::milliseconds(2 * RxTimeoutMs));

	std::vector<Sent> burst2;
	for (int i = 0; i < BurstSize; i++) burst2.push_back(Read());
	for (auto& s : burst2) ExpectGood(s);
}

INSTANTIATE_TEST_SUITE_P(AllFaults, RxMatchingPipelined,
	::testing::Combine(::testing::Values(Protocol::V1, Protocol::V2), AllFaultValues), ProtocolAndFaultName);

// ---------------------------------------------------------------------------------------------
// Specific situations
// ---------------------------------------------------------------------------------------------

// A lost reply is detected as soon as the next request's reply arrives, without waiting for the
// timeout, and the following requests are unaffected
TEST_F(RxMatching, LostReplyDetectedByNextReply)
{
	ExpectGood(ReadAndWait());

	Sent lost = Read(Fault::NoReply);
	Sent next = Read();
	ExpectGood(next);
	EXPECT_EQ(conn.WaitForStatus(lost.handle, 50ms), Message::Status::TIMEOUT_ON_RXCV);

	ExpectGood(ReadAndWait());
}

// A bad-CRC or device-error reply that follows a timed-out request (still waiting for its late
// reply) is taken by that earlier request, so the new request times out instead of reporting
// the error.  Neither request gets wrong data, and the next request is good.
TEST_F(RxMatching, ErrorReplyAfterTimeoutGoesToTimedOutRequest)
{
	for (Fault f : { Fault::BadCrc, Fault::DeviceError })
	{
		ExpectGood(ReadAndWait());

		Sent lost = ReadAndWait(Fault::NoReply);
		EXPECT_EQ(conn.FindMessage(lost.handle)->getStatus(), Message::Status::TIMEOUT_ON_RXCV);

		Sent err = ReadAndWait(f);
		EXPECT_EQ(conn.FindMessage(err.handle)->getStatus(), Message::Status::TIMEOUT_ON_RXCV) << Name(f);
		ExpectNotMisattributed(err);

		ExpectGood(ReadAndWait());
		ExpectGood(ReadAndWait());
	}
}

// Several errors in a row, then normal traffic
TEST_P(RxMatchingEither, RecoversAfterConsecutiveFaults)
{
	ExpectGood(ReadAndWait());

	for (Fault f : { Fault::NoReply, Fault::BadCrc, Fault::LateReply, Fault::Truncated, Fault::DeviceError, Fault::LateReply })
	{
		const auto expected = ExpectSequential(f);
		Sent s = ReadAndWait(f);
		EXPECT_EQ(conn.FindMessage(s.handle)->getStatus(), expected) << Name(f);
		ExpectNotMisattributed(s);
	}

	for (int i = 0; i < 5; i++) ExpectGood(ReadAndWait());
}

// The pattern seen in Ethernet captures: a burst of writes whose last replies stall past the
// timeout, then arrive together with the replies to the next burst.  The second burst must be
// matched to its own replies.
TEST_F(RxMatching, StalledBurstTailThenNextBurst)
{
	conn.SetResponder([](const Bytes&) { return Bytes{}; });

	std::vector<MessageHandle> burst1, burst2;
	std::vector<Bytes> sent;
	for (int i = 0; i < 64; i++) burst1.push_back(conn.SendMsg(LutWrite(static_cast<std::uint16_t>(8 * i))));
	ASSERT_TRUE(conn.WaitForSent(64, 1s));
	sent = conn.SentFrames();

	// The first 36 replies arrive on time; the rest stall
	Bytes first;
	for (int i = 0; i < 36; i++) first = first + CM_TEST::OkResponse(sent[i]);
	conn.InjectRx(first);
	std::this_thread::sleep_for(std::chrono::milliseconds(RxTimeoutMs + 150));

	for (int i = 0; i < 64; i++) burst2.push_back(conn.SendMsg(LutWrite(static_cast<std::uint16_t>(8 * (64 + i)))));
	ASSERT_TRUE(conn.WaitForSent(128, 1s));
	sent = conn.SentFrames();

	// The stalled replies, then the second burst's replies, in one block
	Bytes rest;
	for (int i = 36; i < 128; i++) rest = rest + CM_TEST::OkResponse(sent[i]);
	conn.InjectRx(rest);

	for (int i = 0; i < 36; i++) EXPECT_EQ(conn.WaitForStatus(burst1[i], 1s), Message::Status::RX_OK) << i;
	for (int i = 36; i < 64; i++) EXPECT_EQ(conn.WaitForStatus(burst1[i], 1s), Message::Status::TIMEOUT_ON_RXCV) << i;
	for (int i = 0; i < 64; i++) {
		ASSERT_EQ(conn.WaitForStatus(burst2[i], 1s), Message::Status::RX_OK) << i;
		EXPECT_EQ(conn.Response(burst2[i]).Fields().addr, 8 * (64 + i)) << i;
	}
}

// With message serialisation on (one request in flight, as used for older iMSP firmware), a
// timeout in the middle doesn't hold up or confuse the requests after it
TEST_F(RxMatching, SerialisedRecoversAfterFaults)
{
	conn.SetMessageSerialisation(true);

	ExpectGood(ReadAndWait());
	for (Fault f : { Fault::NoReply, Fault::LateReply, Fault::BadCrc, Fault::Truncated })
	{
		Sent s = Read(f);
		Sent next = Read();
		EXPECT_EQ(conn.WaitForStatus(s.handle, 2s), ExpectedStatus(f)) << Name(f);
		ExpectNotMisattributed(s);
		ExpectGood(next);
	}
}

// Controller register replies echo the address and are checked.  Other controller replies
// don't, so only their action is checked.
TEST_F(RxMatching, ControllerRepliesAfterWrongAddress)
{
	conn.SetResponder([](const Bytes&) { return Bytes{}; });

	auto reg = conn.SendMsg(CtrlrWrite(HostReport::Actions::CTRLR_REG, 0x10));
	ASSERT_TRUE(conn.WaitForSent(1, 1s));
	const Bytes req = conn.SentFrames()[0];

	Bytes wrongAddr = req;
	wrongAddr[5] = 0x11;
	conn.InjectRx(CM_TEST::OkResponse(wrongAddr));
	std::this_thread::sleep_for(50ms);
	EXPECT_EQ(conn.FindMessage(reg)->getStatus(), Message::Status::SENT) << "reply for another register accepted";

	conn.InjectRx(CM_TEST::OkResponse(req));
	EXPECT_EQ(conn.WaitForStatus(reg, 1s), Message::Status::RX_OK);
}

// Randomised faults over a long sequence.  Fixed seed, so any failure is reproducible.
TEST_P(RxMatchingEither, RandomFaultsSequential)
{
	std::mt19937 rng(20261120);
	const Fault faults[] = { Fault::NoReply, Fault::LateReply, Fault::BadCrc, Fault::DeviceError,
		Fault::NoiseBefore, Fault::SplitReply, Fault::Truncated, Fault::InterruptBefore,
		Fault::StrayBefore, Fault::DuplicateReply, Fault::SendFailure };
	std::uniform_int_distribution<int> pick(0, 3 * static_cast<int>(std::size(faults)) - 1);

	int faulted = 0;
	for (int i = 0; i < 150; i++) {
		const int p = pick(rng);
		const Fault f = (p < static_cast<int>(std::size(faults))) ? faults[p] : Fault::None;   // about 1 in 3 faulted
		if (f != Fault::None) faulted++;

		const auto expected = ExpectSequential(f);
		Sent s = ReadAndWait(f);
		EXPECT_EQ(conn.FindMessage(s.handle)->getStatus(), expected) << "request " << i << " (" << Name(f) << ")";
		ExpectNotMisattributed(s);
	}
	EXPECT_GT(faulted, 30);

	for (int i = 0; i < 5; i++) ExpectGood(ReadAndWait());
}

// Randomised faults in bursts of outstanding requests.  Outcomes of individual faulted requests
// depend on what else is in flight, so only the two invariants are checked: nothing is
// misattributed, and a clean burst afterwards is entirely good.
TEST_P(RxMatchingEither, RandomFaultsPipelined)
{
	std::mt19937 rng(1120);
	const Fault faults[] = { Fault::NoReply, Fault::LateReply, Fault::BadCrc, Fault::DeviceError,
		Fault::NoiseBefore, Fault::SplitReply, Fault::Truncated, Fault::InterruptBefore,
		Fault::StrayBefore, Fault::DuplicateReply, Fault::SendFailure };
	std::uniform_int_distribution<int> pick(0, 4 * static_cast<int>(std::size(faults)) - 1);

	for (int b = 0; b < 6; b++) {
		std::vector<Sent> burst;
		for (int i = 0; i < 24; i++) {
			const int p = pick(rng);
			burst.push_back(Read((p < static_cast<int>(std::size(faults))) ? faults[p] : Fault::None));
		}
		for (auto& s : burst) {
			conn.WaitForStatus(s.handle, 2s);
			ExpectNotMisattributed(s);
		}
	}

	std::this_thread::sleep_for(std::chrono::milliseconds(2 * RxTimeoutMs));
	std::vector<Sent> clean;
	for (int i = 0; i < 24; i++) clean.push_back(Read());
	for (auto& s : clean) ExpectGood(s);
}

INSTANTIATE_TEST_SUITE_P(Protocols, RxMatchingEither, ::testing::Values(Protocol::V1, Protocol::V2), ProtocolName);

// ---------------------------------------------------------------------------------------------
// Identical requests: the same read sent twice can only be told apart by order
// ---------------------------------------------------------------------------------------------

// A late reply to the first request arrives just before the reply to the second.  The second
// request gets its own data, not the late reply (the misalignment fixed in 2.0.10).
TEST_F(RxMatching, IdenticalRequestsLateReplyGoesToItsOwnRequest)
{
	conn.SetResponder([](const Bytes&) { return Bytes{}; });

	auto first = conn.SendMsg(SynthRegRead(0x40));
	ASSERT_TRUE(conn.WaitForSent(1, 1s));
	const Bytes req = conn.SentFrames()[0];
	EXPECT_EQ(conn.WaitForStatus(first, 2s), Message::Status::TIMEOUT_ON_RXCV);

	auto second = conn.SendMsg(SynthRegRead(0x40));
	ASSERT_TRUE(conn.WaitForSent(2, 1s));
	conn.InjectRx(CM_TEST::OkResponse(req, Value16(0xAAAA)) + CM_TEST::OkResponse(req, Value16(0xBBBB)));

	ASSERT_EQ(conn.WaitForStatus(second, 1s), Message::Status::RX_OK);
	EXPECT_EQ(ValueOf(second), 0xBBBB);
	EXPECT_TRUE(events.WaitFor(MessageEvents::RESPONSE_TIMED_OUT, 1));
	EXPECT_EQ(events.Count(MessageEvents::RESPONSE_TIMED_OUT), 1);
}

namespace {

	// A device answering reads of one register: request n (counting from 0) gets the value
	//	0x1000 + n, so each reply identifies the request it was sent for.  The first request's
	//	reply is lost.
	struct PollingDevice {
		int n = 0;
		Bytes operator()(const Bytes& req)
		{
			const int k = n++;
			if (k == 0) return {};
			return CM_TEST::OkResponse(req, Value16(static_cast<std::uint16_t>(0x1000 + k)));
		}
	};

}

// CURRENT BEHAVIOUR (protocol v1 limitation).  A polling loop reads the same register, one
// request at a time, and one reply is lost.  Each later reply can't be told apart from a late
// reply to the request before it, so it is taken as that late reply, and every request in the
// loop times out.  No data is misattributed, but the loop doesn't recover until a different
// request is made, or polling pauses for longer than the late-reply window (about 5 s).
// Protocol v2 sequence numbers remove the ambiguity: see RxMatchingFixedByV2.
TEST_F(RxMatching, IdenticalRequestsAfterLostReplyAllTimeOut)
{
	conn.SetResponder(PollingDevice{});

	for (int k = 0; k < 6; k++) {
		auto h = conn.SendMsg(SynthRegRead(0x40));
		const auto status = conn.WaitForStatus(h, 2s);
		EXPECT_EQ(status, Message::Status::TIMEOUT_ON_RXCV) << "request " << k << ": v1 behaviour changed, review this test";
		if (status == Message::Status::RX_OK) EXPECT_EQ(ValueOf(h), 0x1000 + k) << "request " << k << " got another request's data";
	}

	// A different request breaks the chain: its reply shows the earlier one was lost
	conn.SetResponder([](const Bytes& req) { return CM_TEST::OkResponse(req, Value16(0x2222)); });
	auto other = conn.SendMsg(SynthRegRead(0x41));
	ASSERT_EQ(conn.WaitForStatus(other, 2s), Message::Status::RX_OK);
	EXPECT_EQ(ValueOf(other), 0x2222);

	auto again = conn.SendMsg(SynthRegRead(0x40));
	ASSERT_EQ(conn.WaitForStatus(again, 2s), Message::Status::RX_OK);
	EXPECT_EQ(ValueOf(again), 0x2222);
}

// ---------------------------------------------------------------------------------------------
// Fixed by protocol v2.  These tests describe the behaviour wanted.  They pass under v2 and FAIL
// under v1, so the v1 instances are disabled (prefix DISABLED_V1); run them with
// --gtest_also_run_disabled_tests to see the v1 failures.  Each has a v1 test above or below
// recording what v1 does today.
// ---------------------------------------------------------------------------------------------

class RxMatchingFixedByV2 : public RxMatchingEither {};

// After one lost reply, a polling loop of identical requests recovers at the next request, and
// each request gets its own reply.  (v1: IdenticalRequestsAfterLostReplyAllTimeOut.)
TEST_P(RxMatchingFixedByV2, IdenticalRequestsRecoverAfterLostReply)
{
	conn.SetResponder(PollingDevice{});

	auto first = conn.SendMsg(SynthRegRead(0x40));
	EXPECT_EQ(conn.WaitForStatus(first, 2s), Message::Status::TIMEOUT_ON_RXCV);

	for (int k = 1; k < 6; k++) {
		auto h = conn.SendMsg(SynthRegRead(0x40));
		ASSERT_EQ(conn.WaitForStatus(h, 2s), Message::Status::RX_OK) << "request " << k;
		EXPECT_EQ(ValueOf(h), 0x1000 + k) << "request " << k;
	}
}

// ---------------------------------------------------------------------------------------------
// Replies that must not be matched, device error kinds, alarms and interrupts
// ---------------------------------------------------------------------------------------------

// Replies of the wrong report type, the wrong action, or (where the address is echoed) the wrong
// address are ignored; the request still gets its own reply afterwards
TEST_F(RxMatching, RepliesOfWrongTypeActionOrAddressAreIgnored)
{
	conn.SetResponder([](const Bytes&) { return Bytes{}; });

	// Synth register read
	auto synth = conn.SendMsg(SynthRegRead(0x40));
	ASSERT_TRUE(conn.WaitForSent(1, 1s));
	const Bytes synthReq = conn.SentFrames()[0];

	conn.InjectRx(CM_TEST::MakeFrame(ReportTypes::DEVICE_REPORT_ID_CTRLR, 0x47, 0, 0x40, Value16(0xDEAD)));  // controller reply
	conn.InjectRx(CM_TEST::MakeFrame(ReportTypes::DEVICE_REPORT_ID_SYNTH, 0x46, 0, 0x40, Value16(0xDEAD)));  // wrong action
	conn.InjectRx(CM_TEST::MakeFrame(ReportTypes::DEVICE_REPORT_ID_SYNTH, 0x47, 0, 0x41, Value16(0xDEAD)));  // wrong address
	std::this_thread::sleep_for(50ms);
	EXPECT_EQ(conn.FindMessage(synth)->getStatus(), Message::Status::SENT);

	conn.InjectRx(CM_TEST::OkResponse(synthReq, Value16(0x1234)));
	ASSERT_EQ(conn.WaitForStatus(synth, 1s), Message::Status::RX_OK);
	EXPECT_EQ(ValueOf(synth), 0x1234);

	// Controller register write: a synth reply is ignored
	auto reg = conn.SendMsg(CtrlrWrite(HostReport::Actions::CTRLR_REG, 0x10));
	ASSERT_TRUE(conn.WaitForSent(2, 1s));
	const Bytes regReq = conn.SentFrames()[1];
	conn.InjectRx(CM_TEST::MakeFrame(ReportTypes::DEVICE_REPORT_ID_SYNTH, 0x41, 0, 0x10));
	std::this_thread::sleep_for(50ms);
	EXPECT_EQ(conn.FindMessage(reg)->getStatus(), Message::Status::SENT);
	conn.InjectRx(CM_TEST::OkResponse(regReq));
	EXPECT_EQ(conn.WaitForStatus(reg, 1s), Message::Status::RX_OK);

	// Controller settings: the reply doesn't echo the address, so any address is accepted
	auto settings = conn.SendMsg(CtrlrWrite(HostReport::Actions::CTRLR_SETTINGS, 0x10));
	ASSERT_TRUE(conn.WaitForSent(3, 1s));
	const Bytes settingsReply = CM_TEST::OkResponse(conn.SentFrames()[2]);
	conn.InjectRx(CM_TEST::MakeFrame(ReportTypes::DEVICE_REPORT_ID_CTRLR, settingsReply[1], 0, 0x77));
	EXPECT_EQ(conn.WaitForStatus(settings, 1s), Message::Status::RX_OK);
}

// The device's error replies (general error, its own CRC check failed, no header found in time)
// are reported against the right request, and the next requests are good
class RxMatchingDeviceErrors : public RxMatching, public ::testing::WithParamInterface<std::uint8_t> {};

TEST_P(RxMatchingDeviceErrors, ReportedAndRecovered)
{
	const std::uint8_t errorBits = GetParam();

	ExpectGood(ReadAndWait());

	conn.SetResponder([errorBits](const Bytes& req) {
		// Error replies don't echo the address
		return CM_TEST::MakeFrame(ReportTypes::DEVICE_REPORT_ID_SYNTH, static_cast<std::uint8_t>(errorBits | (req[1] & 0x0F)), req[2], 0);
	});
	auto h = conn.SendMsg(SynthRegRead(nextAddr++));
	EXPECT_EQ(conn.WaitForStatus(h, 1s), Message::Status::RX_ERROR_VALID);
	EXPECT_TRUE(events.WaitFor(MessageEvents::RESPONSE_ERROR_VALID, 1));

	conn.SetResponder([this](const Bytes& req) { return device(req); });
	ExpectGood(ReadAndWait());
	ExpectGood(ReadAndWait());
}

INSTANTIATE_TEST_SUITE_P(ErrorKinds, RxMatchingDeviceErrors,
	::testing::Values(std::uint8_t{ 0x20 }, std::uint8_t{ 0x00 }, std::uint8_t{ 0x50 }),
	[](const ::testing::TestParamInfo<std::uint8_t>& info) {
		switch (info.param) {
		case 0x20: return std::string("GeneralError");
		case 0x00: return std::string("DeviceCrcError");
		default:   return std::string("NoHeaderTimeout");
		}
	});

// A reply carrying the interlock alarm flag is still matched to its request, with its data, and
// raises the alarm event
TEST_F(RxMatching, InterlockAlarmFlagOnReply)
{
	ExpectGood(ReadAndWait());

	conn.SetResponder([](const Bytes& req) {
		const std::uint16_t addr = static_cast<std::uint16_t>(req[5] | (req[6] << 8));
		return CM_TEST::MakeFrame(ReportTypes::DEVICE_REPORT_ID_SYNTH,
			static_cast<std::uint8_t>(0x80 | 0x40 | (req[1] & 0x0F)), req[2], addr, Value16(ValueFor(addr)));
	});
	ExpectGood(ReadAndWait());
	EXPECT_TRUE(events.WaitFor(MessageEvents::INTERLOCK_ALARM_SET, 1));

	conn.SetResponder([this](const Bytes& req) { return device(req); });
	ExpectGood(ReadAndWait());
}

// Interrupts with 0, 2 and 4 data bytes, in the reply stream between replies, raise their
// events without disturbing the matching of the replies around them
TEST_F(RxMatching, InterruptsInReplyStream)
{
	const std::vector<Bytes> interrupts = { {}, { 0x01, 0x00 }, { 0x01, 0x00, 0x02, 0x00 } };
	std::size_t next = 0;
	std::mutex mtx;
	conn.SetResponder([&](const Bytes& req) {
		std::scoped_lock l(mtx);
		Bytes before = (next < interrupts.size()) ? CM_TEST::InterruptFrame(0x0005, interrupts[next++]) : Bytes{};
		return before + device(req);
	});

	std::vector<Sent> sent;
	for (int i = 0; i < 6; i++) sent.push_back(Read());
	for (auto& s : sent) ExpectGood(s);
	EXPECT_TRUE(events.WaitFor(MessageEvents::INTERRUPT_RECEIVED, 3));
}

// Interrupts on their own channel (as CM_ENET receives them) don't disturb the matching of
// replies outstanding at the same time.  Junk in front of an interrupt is skipped; a buffer of
// nothing but junk is reported as unexpected characters.
TEST_F(RxMatching, InterruptChannelDoesNotDisturbReplies)
{
	conn.HoldTransmit(true);
	std::vector<Sent> sent;
	for (int i = 0; i < 8; i++) sent.push_back(Read());

	conn.InjectInterruptChannel(CM_TEST::InterruptFrame(0x0005, { 0x01, 0x00 }));
	conn.InjectInterruptChannel(Bytes{ 0xAA, 0xBB } + CM_TEST::InterruptFrame(0x0006, { 0x02, 0x00 }));
	conn.InjectInterruptChannel(Bytes{ 0xAA, 0xBB });
	conn.HoldTransmit(false);

	for (auto& s : sent) ExpectGood(s);
	EXPECT_TRUE(events.WaitFor(MessageEvents::INTERRUPT_RECEIVED, 2));
	EXPECT_TRUE(events.WaitFor(MessageEvents::UNEXPECTED_RX_CHAR, 1));
}

// Replies padded with zeros to a multiple of 4 bytes (as CYUSB delivers them) are matched as
// usual, and the padding isn't reported as unexpected characters
TEST_F(RxMatching, ZeroPaddedRepliesMatched)
{
	conn.SetResponder([this](const Bytes& req) {
		Bytes reply = device(req);
		reply.resize((reply.size() + 3) / 4 * 4 + 4, 0x00);
		return reply;
	});
	conn.HoldTransmit(true);
	std::vector<Sent> sent;
	for (int i = 0; i < 8; i++) sent.push_back(Read());
	conn.HoldTransmit(false);

	for (auto& s : sent) ExpectGood(s);
	EXPECT_EQ(events.Count(MessageEvents::UNEXPECTED_RX_CHAR), 0);
}

// A transport that carries each frame in its own transfer (CYUSB): a malformed v1 frame, whose LEN
// promises more data than its transfer holds, is discarded at the end of its transfer instead of
// swallowing the start of the next reply
TEST_F(RxMatching, MalformedFrameDiscardedAtEndOfTransfer)
{
	conn.SetResponder([](const Bytes&) { return Bytes{}; });   // replies injected below
	conn.ClearSentFrames();
	const Sent a = Read(), b = Read();
	ASSERT_TRUE(conn.WaitForSent(2, 1s));
	const std::vector<Bytes> reqs = conn.SentFrames();

	Bytes bad = CM_TEST::OkResponse(reqs[0], Value16(ValueFor(a.addr)));
	bad[3] = 40;                                   // LEN: 40 data bytes, but only 2 follow
	bad.resize((bad.size() + 3) / 4 * 4, 0x00);    // padded, as USB transfers are
	conn.InjectRxTransfer(bad);
	conn.InjectRxTransfer(CM_TEST::OkResponse(reqs[1], Value16(ValueFor(b.addr))));

	ExpectGood(b);
	EXPECT_TRUE(events.WaitFor(MessageEvents::UNEXPECTED_RX_CHAR, 1));
	EXPECT_EQ(conn.WaitForStatus(a.handle, 2s), Message::Status::TIMEOUT_ON_RXCV);
	ExpectNotMisattributed(a);

	conn.SetResponder([this](const Bytes& req) { return device(req); });
	ExpectGood(ReadAndWait());
}

// A byte that looks like a frame ID but whose LEN is longer than any v1 reply (here 0x49, as
// inside the data of a damaged frame, then LEN 0x300; the other bytes are not frame IDs) is
// dropped at once: the following reply matches straight away, rather than being swallowed as its
// data until the stale-frame timeout.
TEST_F(RxMatching, ImpossibleLengthDroppedAndNextReplyMatched)
{
	conn.SetResponder([](const Bytes&) { return Bytes{}; });
	conn.ClearSentFrames();
	const Sent a = Read();
	ASSERT_TRUE(conn.WaitForSent(1, 1s));
	const std::vector<Bytes> reqs = conn.SentFrames();

	const auto t0 = std::chrono::steady_clock::now();
	conn.InjectRx(Bytes{ 0x49, 0x11, 0x22, 0x00, 0x03, 0x33, 0x44 } + CM_TEST::OkResponse(reqs[0], Value16(ValueFor(a.addr))));
	ExpectGood(a);
	EXPECT_LT(std::chrono::steady_clock::now() - t0, 100ms);   // without the check: ~210 ms (the stale-frame timeout)
	EXPECT_TRUE(events.WaitFor(MessageEvents::UNEXPECTED_RX_CHAR, 1));

	conn.SetResponder([this](const Bytes& req) { return device(req); });
	ExpectGood(ReadAndWait());
}

// Complete frames split over transfers are not discarded when the stream is v1 (each transfer is
// processed in turn, and only a frame left incomplete at the end of a transfer is dropped)
TEST_F(RxMatching, CompleteFramesInTransfersMatched)
{
	conn.SetResponder([](const Bytes&) { return Bytes{}; });
	conn.ClearSentFrames();
	const Sent a = Read(), b = Read();
	ASSERT_TRUE(conn.WaitForSent(2, 1s));
	const std::vector<Bytes> reqs = conn.SentFrames();

	// Two replies in one transfer, then padding on its own
	conn.InjectRxTransfer(CM_TEST::OkResponse(reqs[0], Value16(ValueFor(a.addr)))
		+ CM_TEST::OkResponse(reqs[1], Value16(ValueFor(b.addr))));
	conn.InjectRxTransfer(Bytes(4, 0x00));
	ExpectGood(a);
	ExpectGood(b);
	EXPECT_EQ(events.Count(MessageEvents::UNEXPECTED_RX_CHAR), 0);
}

// ---------------------------------------------------------------------------------------------
// Limits: the late-reply window, freeing completed messages, and the match window
// ---------------------------------------------------------------------------------------------

// A request whose reply was lost waits about 5 s (after its own timeout) for a late reply, then
// gives up its place.  After that, an identical request is matched normally: the polling loop in
// IdenticalRequestsAfterLostReplyAllTimeOut recovers once it pauses for this long.
TEST_F(RxMatching, LateReplyWaitEndsAfterWindow)
{
	conn.SetResponder(PollingDevice{});

	auto lost = conn.SendMsg(SynthRegRead(0x40));
	EXPECT_EQ(conn.WaitForStatus(lost, 2s), Message::Status::TIMEOUT_ON_RXCV);

	std::this_thread::sleep_for(std::chrono::milliseconds(RxTimeoutMs + 5000 + 300));

	auto next = conn.SendMsg(SynthRegRead(0x40));
	ASSERT_EQ(conn.WaitForStatus(next, 2s), Message::Status::RX_OK);
	EXPECT_EQ(ValueOf(next), 0x1001);
}

// Completed messages are freed after the auto-free time; matching carries on normally
TEST_F(RxMatching, CompletedMessagesAreFreed)
{
	conn.SetTimeouts(500, RxTimeoutMs, 300, 0);

	Sent old = ReadAndWait();
	ExpectGood(old);
	std::this_thread::sleep_for(700ms);
	EXPECT_EQ(conn.FindMessage(old.handle), nullptr);

	for (int i = 0; i < 3; i++) ExpectGood(ReadAndWait());
}

// CURRENT BEHAVIOUR (known defect).  The host looks for a reply's request among the 16 oldest
// outstanding requests, and requests that timed out keep their place at the front for about 5 s
// in case their reply is late.  If 16 or more replies are lost while requests are pipelined,
// that window holds only timed-out requests: every new reply is discarded as matching nothing,
// so new requests time out too and take their place.  Nothing is misattributed, but traffic
// only recovers after a pause long enough for the timed-out requests to stop waiting.
// See RxMatchingFixedByV2.RecoversStraightAfterMoreLostRepliesThanMatchWindow for the behaviour
// wanted, which protocol v2 provides.
TEST_F(RxMatching, MoreLostRepliesThanMatchWindowRecoversAfterPause)
{
	// A burst of pipelined requests whose first 18 replies are lost
	std::vector<Sent> burst;
	for (int i = 0; i < 22; i++) burst.push_back(Read(i < 18 ? Fault::NoReply : Fault::None));
	for (auto& s : burst) {
		EXPECT_EQ(conn.WaitForStatus(s.handle, 2s), Message::Status::TIMEOUT_ON_RXCV)
			<< "v1 behaviour changed, review this test";
		ExpectNotMisattributed(s);
	}

	// Requests made straight afterwards also time out
	std::vector<Sent> during;
	for (int i = 0; i < 4; i++) during.push_back(Read());
	for (auto& s : during) {
		EXPECT_EQ(conn.WaitForStatus(s.handle, 2s), Message::Status::TIMEOUT_ON_RXCV)
			<< "v1 behaviour changed, review this test";
		ExpectNotMisattributed(s);
	}

	// After a pause longer than the late-reply wait, traffic is good again
	std::this_thread::sleep_for(std::chrono::milliseconds(RxTimeoutMs + 5000 + 300));
	std::vector<Sent> after;
	for (int i = 0; i < 8; i++) after.push_back(Read());
	for (auto& s : after) ExpectGood(s);
}

// After 16 or more lost replies, the next requests are matched to their own replies straight
// away.  (v1: MoreLostRepliesThanMatchWindowRecoversAfterPause.)
TEST_P(RxMatchingFixedByV2, RecoversStraightAfterMoreLostRepliesThanMatchWindow)
{
	// A burst of pipelined requests whose first 18 replies are lost
	std::vector<Sent> burst;
	for (int i = 0; i < 22; i++) burst.push_back(Read(i < 18 ? Fault::NoReply : Fault::None));
	for (std::size_t i = 0; i < burst.size(); i++) {
		conn.WaitForStatus(burst[i].handle, 2s);
		ExpectNotMisattributed(burst[i]);
		if (i >= 18) ExpectGood(burst[i]);
	}

	std::vector<Sent> after;
	for (int i = 0; i < 8; i++) after.push_back(Read());
	for (auto& s : after) ExpectGood(s);
}

INSTANTIATE_TEST_SUITE_P(V2, RxMatchingFixedByV2, ::testing::Values(Protocol::V2), ProtocolName);
INSTANTIATE_TEST_SUITE_P(DISABLED_V1, RxMatchingFixedByV2, ::testing::Values(Protocol::V1), ProtocolName);

// A reply that arrives when no request is outstanding (for example a late duplicate after
// everything has completed) is discarded, and the next request gets its own reply
TEST_F(RxMatching, ReplyWithNothingOutstandingIsDiscarded)
{
	Sent done = ReadAndWait();
	ExpectGood(done);
	const Bytes copy = conn.SentFrames().back();

	conn.InjectRx(CM_TEST::OkResponse(copy, Value16(0xDEAD)));
	std::this_thread::sleep_for(50ms);

	ExpectGood(ReadAndWait());
	EXPECT_EQ(ValueOf(done.handle), ValueFor(done.addr));
}

// An interrupt with more than 4 data bytes in the reply stream doesn't disturb the matching of
// the replies around it.  (Its event isn't raised: see DISABLED_LongInterruptRaisesEvent.)
TEST_F(RxMatching, LongInterruptInReplyStream)
{
	bool first = true;
	conn.SetResponder([&](const Bytes& req) {
		Bytes before = first ? CM_TEST::InterruptFrame(0x0005, { 1, 2, 3, 4, 5, 6, 7, 8 }) : Bytes{};
		first = false;
		return before + device(req);
	});

	std::vector<Sent> sent;
	for (int i = 0; i < 4; i++) sent.push_back(Read());
	for (auto& s : sent) ExpectGood(s);
}
