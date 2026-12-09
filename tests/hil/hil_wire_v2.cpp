// Hardware-in-the-loop: protocol v2 at the wire, white-box.
//
// These tests open their own TCP connection to the controller's message port and send
// hand-built frames, bypassing the library's connection code, to check the firmware against
// 09-26-015-SPEC-001 (section numbers in the comments).  They use the library's v2 codec and
// v1 report classes to build and decode frames.
//
// Only reads, plus writes to the PINFO registers (which the firmware ignores), are sent.

#include "HilConfig.h"
#include "HilSystem.h"
#include "RawLink.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <random>
#include <set>
#include <thread>

namespace iMS::hil {

	using namespace std::chrono_literals;
	using ProtocolV2::Header;
	using ProtocolV2::Kind;
	using ProtocolV2::Status;
	using ProtocolV2::Target;

	namespace {
		// Header | payload | CRC exactly as given (LEN not taken from the payload), for frames
		// whose fields deliberately disagree
		Bytes Pack(const Header& h, const Bytes& payload)
		{
			Bytes b{ h.pver, h.type,
				static_cast<std::uint8_t>(h.seq & 0xFF), static_cast<std::uint8_t>(h.seq >> 8),
				h.cmd, h.subcmd, h.flags, h.status,
				static_cast<std::uint8_t>(h.addr & 0xFF), static_cast<std::uint8_t>((h.addr >> 8) & 0xFF),
				static_cast<std::uint8_t>((h.addr >> 16) & 0xFF), static_cast<std::uint8_t>(h.addr >> 24),
				static_cast<std::uint8_t>(h.len & 0xFF), static_cast<std::uint8_t>(h.len >> 8),
				static_cast<std::uint8_t>(h.rdlen & 0xFF), static_cast<std::uint8_t>(h.rdlen >> 8) };
			b.insert(b.end(), payload.begin(), payload.end());
			const std::uint32_t crc = ProtocolV2::Crc32c(b.data(), b.size());
			for (int i = 0; i < 4; i++) b.push_back(static_cast<std::uint8_t>(crc >> (8 * i)));
			return b;
		}

		Bytes Words(const std::vector<std::uint16_t>& w)
		{
			Bytes b;
			for (auto v : w) { b.push_back(static_cast<std::uint8_t>(v & 0xFF)); b.push_back(static_cast<std::uint8_t>(v >> 8)); }
			return b;
		}
	}

	class FirmwareV2 : public ::testing::Test
	{
	protected:
		RawLink link;

		// Read with v1 at the start of each test
		std::vector<std::uint16_t> pinfo;            // controller registers 176-185
		std::map<std::uint16_t, std::uint16_t> ctrlrRegs, synthRegs;   // registers that don't change

		std::uint16_t MaxPayload() const { return pinfo.at(4); }
		std::uint16_t MaxInflight() const { return pinfo.at(5); }
		bool SynthPresent() const { return pinfo.at(8) > 0; }

		void SetUp() override
		{
			HIL_REQUIRE_ETHERNET();
			HilSystem::Get().Disconnect();
			const std::string ip = HilSystem::Get().DeviceIp();
			ASSERT_FALSE(ip.empty()) << "device IP unknown; pass --ims-ip";
			ASSERT_TRUE(link.Connect(ip)) << "can't connect to " << ip << ":" << RawLink::MessagePort << ": " << link.Error();
			// Flush any partial frame in the device's receiver (section 3)
			ASSERT_TRUE(link.Send(Bytes{ 0x00 }));
			link.Drain(100ms);

			pinfo = ReadV1(HostReport::Actions::CTRLR_REG, ProtocolV2::InfoBase, 20);
			ASSERT_EQ(pinfo.size(), 10u) << "controller didn't answer the v1 PINFO read";
			ASSERT_EQ(pinfo[0], ProtocolV2::InfoMagic) << "controller doesn't advertise protocol v2: is the v2 firmware loaded?";

			// Magic number and FPGA version/build registers (0, 5-8): fixed while running
			for (std::uint16_t r : { 0, 5, 6, 7, 8 }) {
				auto v = ReadV1(HostReport::Actions::CTRLR_REG, r, 2);
				ASSERT_EQ(v.size(), 1u);
				ctrlrRegs[r] = v[0];
				if (SynthPresent()) {
					auto s = ReadV1(HostReport::Actions::SYNTH_REG, r, 2);
					ASSERT_EQ(s.size(), 1u);
					synthRegs[r] = s[0];
				}
			}
		}

		void TearDown() override
		{
			link.Close();
			// Let the firmware see the close before the next connection
			std::this_thread::sleep_for(100ms);
		}

		std::vector<std::uint16_t> ReadV1(HostReport::Actions a, std::uint16_t addr, std::uint16_t bytes)
		{
			RxFrame f;
			if (!link.TransactV1(V1RegRead(a, addr, bytes), f)) return {};
			if (!f.v1.Done() || f.v1.RxCRC() || f.v1.GeneralError()) return {};
			return f.v1.Payload<std::vector<std::uint16_t>>();
		}

		// v2 request; fails the test if no v2 reply arrives
		RxFrame Transact(const Header& h, const Bytes& payload = {}, std::chrono::milliseconds timeout = 2000ms)
		{
			RxFrame f;
			EXPECT_TRUE(link.TransactV2(h, payload, f, timeout)) << "no v2 reply to " << ProtocolV2::Describe(h, payload);
			return f;
		}

		// A reply to the given SEQ, in response form, with this status
		void ExpectReply(const RxFrame& f, std::uint16_t seq, Status st)
		{
			ASSERT_TRUE(f.v2) << f.Describe();
			ASSERT_EQ(f.result, ProtocolV2::DecodeResult::OK) << f.Describe();
			EXPECT_EQ(f.hdr.kind(), Kind::RESPONSE) << f.Describe();
			EXPECT_EQ(f.hdr.seq, seq) << f.Describe();
			EXPECT_EQ(ProtocolV2::StatusName(f.hdr.status), ProtocolV2::StatusName(static_cast<std::uint8_t>(st))) << f.Describe();
			if (st != Status::OK) EXPECT_EQ(f.hdr.len, 0) << "error replies carry no payload: " << f.Describe();
		}

		// After a frame the device must ignore: nothing comes back, and the link still works
		void ExpectIgnoredThenRecovers(const Bytes& wire, const char* what)
		{
			ASSERT_TRUE(link.Send(wire));
			EXPECT_TRUE(link.Silent(500ms)) << what << " got a reply";
			link.Drain(50ms);
			const RxFrame f = Transact(CtrlrRegReadV2(0x5A5A, 0));
			ExpectReply(f, 0x5A5A, Status::OK);
			if (f.hdr.len == 2) EXPECT_EQ(f.Word(0), ctrlrRegs[0]);
		}
	};

	// --- Capability discovery (section 7) -----------------------------------------------------

	TEST_F(FirmwareV2, ProtocolInfoBlock)
	{
		std::cout << "  PINFO: magic 0x" << std::hex << pinfo[0] << std::dec << ", PVER_MAX " << pinfo[1]
			<< ", features 0x" << std::hex << (pinfo[2] | (pinfo[3] << 16)) << std::dec
			<< ", MAX_PAYLOAD " << pinfo[4] << ", MAX_INFLIGHT " << pinfo[5] << ", REPLAY_DEPTH " << pinfo[6]
			<< ", RELAY_MAX_PAYLOAD " << pinfo[7] << ", RELAY_MAX_INFLIGHT " << pinfo[8] << "\n";
		EXPECT_GE(pinfo[1], 2);
		EXPECT_GE(pinfo[4], 64);
		EXPECT_GE(pinfo[5], 1);
		EXPECT_EQ(pinfo[9], 0) << "reserved word";
		EXPECT_EQ(pinfo[3], 0) << "no feature bits above 15 are defined";
		EXPECT_EQ(pinfo[2] & ~0x000Fu, 0u) << "undefined feature bits set";
		// Relay limits: both zero (no synth) or both set
		EXPECT_EQ(pinfo[7] == 0, pinfo[8] == 0);
		if (SynthPresent()) EXPECT_GE(pinfo[7], 64);
		EXPECT_TRUE(SynthPresent()) << "no synthesiser reachable: synth relay tests will be skipped";
	}

	TEST_F(FirmwareV2, ProtocolInfoSameOverV2)
	{
		const RxFrame f = Transact(CtrlrRegReadV2(100, ProtocolV2::InfoBase, 20));
		ExpectReply(f, 100, Status::OK);
		ASSERT_EQ(f.hdr.len, 20);
		for (std::size_t i = 0; i < 10; i++) EXPECT_EQ(f.Word(i), pinfo[i]) << "word " << i;
	}

	TEST_F(FirmwareV2, ProtocolInfoWritesIgnored)
	{
		const Header w = V2Request(CMD_CTRLR_REG, Target::CONTROLLER, 101, false, ProtocolV2::InfoBase);
		ExpectReply(Transact(w, Words({ 0x1234 })), 101, Status::OK);
		const RxFrame r = Transact(CtrlrRegReadV2(102, ProtocolV2::InfoBase, 2));
		ExpectReply(r, 102, Status::OK);
		EXPECT_EQ(r.Word(0), ProtocolV2::InfoMagic);
	}

	// --- Framing and header (sections 3, 4, 12) -----------------------------------------------

	TEST_F(FirmwareV2, SpecTestVector)
	{
		// Section 12: read controller register 0 (2 bytes), SEQ 1, byte for byte
		const Bytes vec{ 0x00, 0xA5, 0x02, 0x02, 0x02, 0x01, 0x02, 0x11, 0x02, 0x80, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x02, 0x02, 0x05, 0x48, 0xF5, 0x81, 0x82, 0x00 };
		ASSERT_EQ(vec, ProtocolV2::BuildFrame(CtrlrRegReadV2(1, 0), {})) << "library codec disagrees with the spec vector";
		ASSERT_TRUE(link.Send(vec));
		RxFrame f;
		ASSERT_TRUE(link.Receive(f));
		ExpectReply(f, 1, Status::OK);
		EXPECT_EQ(f.hdr.pver, 2);
		EXPECT_EQ(f.hdr.cmd, CMD_CTRLR_REG);
		EXPECT_EQ(f.hdr.target(), Target::CONTROLLER);
		EXPECT_EQ(f.hdr.flags & ProtocolV2::FlagRead, ProtocolV2::FlagRead);
		EXPECT_EQ(f.hdr.addr, 0u);
		EXPECT_EQ(f.hdr.rdlen, 0);
		ASSERT_EQ(f.hdr.len, 2);
		EXPECT_EQ(f.Word(0), ctrlrRegs[0]) << "v2 and v1 reads of the magic number differ";
	}

	TEST_F(FirmwareV2, SeqEchoedUnchanged)
	{
		std::vector<std::uint16_t> seqs{ 0, 1, 2, 0x00FF, 0x0100, 0x7FFF, 0x8000, 0xFF00, 0xFFFE, 0xFFFF };
		std::mt19937 rng(1234);
		for (int i = 0; i < 20; i++) seqs.push_back(static_cast<std::uint16_t>(rng()));
		for (auto s : seqs) {
			SCOPED_TRACE(s);
			ExpectReply(Transact(CtrlrRegReadV2(s, 0)), s, Status::OK);
		}
	}

	TEST_F(FirmwareV2, ResponseEchoesRequestFields)
	{
		for (std::uint16_t reg : { 0, 5, 6, 7, 8 }) {
			SCOPED_TRACE(reg);
			const RxFrame f = Transact(CtrlrRegReadV2(200 + reg, reg));
			ExpectReply(f, 200 + reg, Status::OK);
			EXPECT_EQ(f.hdr.addr, reg);
			EXPECT_EQ(f.hdr.cmd, CMD_CTRLR_REG);
			EXPECT_EQ(f.hdr.subcmd, 0);
			ASSERT_EQ(f.hdr.len, 2);
			EXPECT_EQ(f.Word(0), ctrlrRegs[reg]);
		}
	}

	TEST_F(FirmwareV2, ReservedFlagBitsIgnored)
	{
		Header h = CtrlrRegReadV2(300, 0);
		h.flags |= 0x7E;
		h.type |= 0xF0;    // TYPE bits 7:4 reserved too (section 4.2)
		const RxFrame f = Transact(h);
		ExpectReply(f, 300, Status::OK);
		if (f.hdr.len == 2) EXPECT_EQ(f.Word(0), ctrlrRegs[0]);
	}

	TEST_F(FirmwareV2, FrameSplitAcrossManySegments)
	{
		ASSERT_TRUE(link.SendInPieces(ProtocolV2::BuildFrame(CtrlrRegReadV2(301, 0), {}), 1, 3ms));
		RxFrame f;
		ASSERT_TRUE(link.Receive(f));
		ExpectReply(f, 301, Status::OK);
	}

	TEST_F(FirmwareV2, SeveralFramesInOneSegment)
	{
		const int n = std::min<int>(MaxInflight(), 4);
		Bytes all;
		for (int i = 0; i < n; i++) {
			// Each frame as 0x00, SOF, COBS, 0x00 (section 3); the device returns to its idle state
			// after each closing delimiter (section 2)
			const Bytes fr = ProtocolV2::BuildFrame(CtrlrRegReadV2(static_cast<std::uint16_t>(310 + i), 0), {});
			all.insert(all.end(), fr.begin(), fr.end());
		}
		ASSERT_TRUE(link.Send(all));
		for (int i = 0; i < n; i++) {
			RxFrame f;
			ASSERT_TRUE(link.Receive(f)) << "reply " << i;
			ExpectReply(f, static_cast<std::uint16_t>(310 + i), Status::OK);
		}
	}

	TEST_F(FirmwareV2, EmptyFramesIgnored)
	{
		ASSERT_TRUE(link.Send(Bytes(16, 0x00)));
		EXPECT_TRUE(link.Silent(300ms));
		ExpectReply(Transact(CtrlrRegReadV2(320, 0)), 320, Status::OK);
	}

	TEST_F(FirmwareV2, BadCrcIgnored)
	{
		Bytes raw = RawFrame(CtrlrRegReadV2(330, 0), {});
		raw.back() ^= 0x01;
		ExpectIgnoredThenRecovers(Wire(raw), "a frame with a bad CRC");
	}

	TEST_F(FirmwareV2, CorruptedHeaderByteIgnored)
	{
		// One bit flipped in the header: the CRC catches it
		Bytes raw = RawFrame(CtrlrRegReadV2(331, 0), {});
		raw[4] ^= 0x40;
		ExpectIgnoredThenRecovers(Wire(raw), "a frame with a corrupted header");
	}

	TEST_F(FirmwareV2, InvalidCobsIgnored)
	{
		// The code byte points past the end of the frame
		ExpectIgnoredThenRecovers(Bytes{ 0x00, ProtocolV2::Sof, 0x30, 0x02, 0x01, 0x00 }, "an invalid COBS frame");
	}

	TEST_F(FirmwareV2, ShortFrameIgnored)
	{
		ExpectIgnoredThenRecovers(Wire(Bytes(10, 0x11)), "a 10-byte frame");
	}

	TEST_F(FirmwareV2, StraySofIgnored)
	{
		// SOF followed at once by the delimiter (section 3)
		ExpectIgnoredThenRecovers(Bytes{ 0x00, ProtocolV2::Sof, 0x00 }, "a stray SOF");
	}

	TEST_F(FirmwareV2, OversizedFrameIgnored)
	{
		// More than 16 + MAX_PAYLOAD + 4 decoded bytes before the closing delimiter
		const std::size_t n = 16 + MaxPayload() + 4 + 600;
		ExpectIgnoredThenRecovers(Wire(Bytes(n, 0x22)), "an oversized frame");
	}

	TEST_F(FirmwareV2, GarbageBetweenFramesIgnored)
	{
		// Section 2: in the idle state anything but 0x00, SOF, 0x01 or 0x04 is discarded
		ExpectIgnoredThenRecovers(Bytes{ 0x55, 0xAA, 0x7F, 0xFF, 0x33 }, "garbage bytes");
	}

	// --- Status codes (sections 4.1, 4.4, 4.6, 6) ----------------------------------------------

	TEST_F(FirmwareV2, UnknownVersion)
	{
		for (std::uint8_t pver : { 0x03, 0x7F, 0xFF, 0x01, 0x00 }) {
			SCOPED_TRACE(static_cast<int>(pver));
			Header h = CtrlrRegReadV2(400 + pver, 0);
			h.pver = pver;
			h.len = 0;
			ASSERT_TRUE(link.Send(Wire(Pack(h, {}))));
			RxFrame f;
			ASSERT_TRUE(link.Receive(f)) << "no reply";
			ASSERT_TRUE(f.v2);
			EXPECT_EQ(f.hdr.kind(), Kind::RESPONSE);
			EXPECT_EQ(f.hdr.seq, 400 + pver);
			EXPECT_EQ(f.hdr.pver, 2) << "reply PVER is the device's highest version";
			EXPECT_EQ(f.hdr.status, static_cast<std::uint8_t>(Status::BAD_VERSION)) << f.Describe();
			EXPECT_EQ(f.hdr.cmd, 0);
			EXPECT_EQ(f.hdr.addr, 0u);
			EXPECT_EQ(f.hdr.len, 0);
		}
	}

	TEST_F(FirmwareV2, ReservedKindOrTarget)
	{
		Header h = CtrlrRegReadV2(500, 0);
		h.type = static_cast<std::uint8_t>(3);    // kind 3, reserved
		ExpectReply(Transact(h), 500, Status::BAD_TYPE);
		h = CtrlrRegReadV2(501, 0);
		h.type = static_cast<std::uint8_t>(2 << 2);    // target 2, reserved
		ExpectReply(Transact(h), 501, Status::BAD_TYPE);
	}

	TEST_F(FirmwareV2, TargetMustAgreeWithCommand)
	{
		Header h = CtrlrRegReadV2(510, 0);
		h.type = Header::MakeType(Kind::REQUEST, Target::SYNTH);
		ExpectReply(Transact(h), 510, Status::BAD_TYPE);
		h = SynthRegReadV2(511, 0);
		h.type = Header::MakeType(Kind::REQUEST, Target::CONTROLLER);
		ExpectReply(Transact(h), 511, Status::BAD_TYPE);
	}

	TEST_F(FirmwareV2, UnknownCommands)
	{
		// Unused controller command, and CMD bits 7:6 set
		ExpectReply(Transact(V2Request(0x1F, Target::CONTROLLER, 520, true, 0, 2)), 520, Status::UNKNOWN_CMD);
		ExpectReply(Transact(V2Request(0x51, Target::CONTROLLER, 521, true, 0, 2)), 521, Status::UNKNOWN_CMD);
		// SUBCMD is only for IMGIDX and SEQQUEUE (section 4.4)
		ExpectReply(Transact(V2Request(CMD_CTRLR_REG, Target::CONTROLLER, 522, true, 0, 2, 1)), 522, Status::UNKNOWN_CMD);
	}

	TEST_F(FirmwareV2, LenFieldDisagreesWithPayload)
	{
		// CRC good, but LEN says 4 with 2 bytes present (section 3): the header is trusted
		Header h = V2Request(CMD_CTRLR_REG, Target::CONTROLLER, 530, false, ProtocolV2::InfoBase);
		h.len = 4;
		ASSERT_TRUE(link.Send(Wire(Pack(h, Bytes{ 0x34, 0x12 }))));
		RxFrame f;
		ASSERT_TRUE(link.Receive(f));
		ExpectReply(f, 530, Status::BAD_LEN);
	}

	TEST_F(FirmwareV2, ReadLengthLimits)
	{
		// Odd CTRLR_REG length, and more than MAX_PAYLOAD
		ExpectReply(Transact(CtrlrRegReadV2(540, 0, 3)), 540, Status::BAD_LEN);
		ExpectReply(Transact(CtrlrRegReadV2(541, 0, static_cast<std::uint16_t>(MaxPayload() + 2))), 541, Status::BAD_LEN);
		// Range past register 255 (section 4.6)
		ExpectReply(Transact(CtrlrRegReadV2(542, 250, 20)), 542, Status::BAD_ADDR);
		ExpectReply(Transact(CtrlrRegReadV2(543, 256, 2)), 543, Status::BAD_ADDR);
		// Commands other than REG, IMAGE and firmware upgrade keep the 64-byte limit
		ExpectReply(Transact(V2Request(CMD_CTRLR_SETTINGS, Target::CONTROLLER, 544, true, 0, 66)), 544, Status::BAD_LEN);
	}

	TEST_F(FirmwareV2, MaximumSizeRead)
	{
		// The whole controller register space in one frame: MAX_PAYLOAD bytes (512 on the iMSP)
		const std::uint16_t bytes = std::min<std::uint16_t>(MaxPayload(), 512);
		const RxFrame f = Transact(CtrlrRegReadV2(550, 0, bytes));
		ExpectReply(f, 550, Status::OK);
		ASSERT_EQ(f.hdr.len, bytes);
		EXPECT_EQ(f.Word(0), ctrlrRegs[0]);
		if (bytes >= 2 * (ProtocolV2::InfoBase + 10))
			for (std::size_t i = 0; i < 10; i++) EXPECT_EQ(f.Word(ProtocolV2::InfoBase + i), pinfo[i]) << "PINFO word " << i;
	}

	TEST_F(FirmwareV2, V1AndV2AgreeOnRegisters)
	{
		for (std::uint16_t reg = 0; reg < 16; reg++) {
			SCOPED_TRACE(reg);
			const auto v1 = ReadV1(HostReport::Actions::CTRLR_REG, reg, 2);
			const RxFrame f = Transact(CtrlrRegReadV2(600 + reg, reg));
			ExpectReply(f, 600 + reg, Status::OK);
			ASSERT_EQ(v1.size(), 1u);
			// Registers that change on their own (counters, status) may differ; the fixed ones mustn't
			if (ctrlrRegs.count(reg)) EXPECT_EQ(f.Word(0), v1[0]);
		}
	}

	// --- v1 and v2 on one link (section 2) ----------------------------------------------------

	TEST_F(FirmwareV2, V1AndV2InterleavedOnOneLink)
	{
		HostReport v1 = V1RegRead(HostReport::Actions::CTRLR_REG, 0, 2);
		Bytes all;
		for (int i = 0; i < 4; i++) {
			const Bytes a = v1.SerialStream();
			const Bytes b = ProtocolV2::BuildFrame(CtrlrRegReadV2(static_cast<std::uint16_t>(700 + i), 0), {});
			all.insert(all.end(), a.begin(), a.end());
			all.insert(all.end(), b.begin(), b.end());
		}
		ASSERT_TRUE(link.Send(all));
		for (int i = 0; i < 8; i++) {
			RxFrame f;
			ASSERT_TRUE(link.Receive(f)) << "reply " << i;
			if (i % 2 == 0) {
				ASSERT_FALSE(f.v2) << "reply " << i << " should be v1: " << f.Describe();
				EXPECT_EQ(f.v1.Payload<std::vector<std::uint16_t>>().at(0), ctrlrRegs[0]);
			}
			else {
				ExpectReply(f, static_cast<std::uint16_t>(700 + i / 2), Status::OK);
			}
		}
	}

	// Section 3: zeros between frames are ignored.  CYUSB pads every transfer with 0x00 to a multiple
	// of 4 bytes; with draft 0.11 framing the padding after one request opened a v2 frame that
	// swallowed the next v1 request.
	TEST_F(FirmwareV2, ZeroPaddingBetweenFramesIgnored)
	{
		auto pad = [](Bytes b) { b.resize((b.size() + 3) / 4 * 4 + 4, 0x00); return b; };
		const Bytes v1 = V1RegRead(HostReport::Actions::CTRLR_REG, 0, 2).SerialStream();
		Bytes all;
		for (int i = 0; i < 4; i++) {
			const Bytes a = pad(v1);
			const Bytes b = pad(ProtocolV2::BuildFrame(CtrlrRegReadV2(static_cast<std::uint16_t>(720 + i), 0), {}));
			all.insert(all.end(), a.begin(), a.end());
			all.insert(all.end(), b.begin(), b.end());
		}
		ASSERT_TRUE(link.Send(all));
		for (int i = 0; i < 8; i++) {
			RxFrame f;
			ASSERT_TRUE(link.Receive(f)) << "reply " << i << " (a padded request was swallowed?)";
			if (i % 2 == 0) {
				ASSERT_FALSE(f.v2) << "reply " << i << " should be v1: " << f.Describe();
				EXPECT_EQ(f.v1.Payload<std::vector<std::uint16_t>>().at(0), ctrlrRegs[0]);
			}
			else {
				ExpectReply(f, static_cast<std::uint16_t>(720 + i / 2), Status::OK);
			}
		}
		EXPECT_TRUE(link.Silent(300ms)) << "extra replies after the padded requests";
	}

	// --- Flow control (section 8.2) ------------------------------------------------------------

	TEST_F(FirmwareV2, PipelineUpToMaxInflight)
	{
		const int n = MaxInflight();
		Bytes all;
		for (int i = 0; i < n; i++) {
			const Bytes fr = ProtocolV2::BuildFrame(CtrlrRegReadV2(static_cast<std::uint16_t>(800 + i), static_cast<std::uint16_t>(ProtocolV2::InfoBase + i % 10)), {});
			all.insert(all.end(), fr.begin(), fr.end());
		}
		ASSERT_TRUE(link.Send(all));
		for (int i = 0; i < n; i++) {
			RxFrame f;
			ASSERT_TRUE(link.Receive(f)) << "reply " << i;
			ExpectReply(f, static_cast<std::uint16_t>(800 + i), Status::OK);
			if (f.hdr.len == 2) EXPECT_EQ(f.Word(0), pinfo[i % 10]);
		}
	}

	TEST_F(FirmwareV2, MoreThanMaxInflightIsNeverDropped)
	{
		// A host that ignores MAX_INFLIGHT gets backpressure or BUSY, but exactly one reply each
		const int n = 4 * MaxInflight();
		Bytes all;
		for (int i = 0; i < n; i++) {
			const Bytes fr = ProtocolV2::BuildFrame(CtrlrRegReadV2(static_cast<std::uint16_t>(900 + i), 0), {});
			all.insert(all.end(), fr.begin(), fr.end());
		}
		ASSERT_TRUE(link.Send(all));
		std::multiset<std::uint16_t> seen;
		int busy = 0;
		for (int i = 0; i < n; i++) {
			RxFrame f;
			ASSERT_TRUE(link.Receive(f, 3000ms)) << "only " << i << " of " << n << " replies";
			ASSERT_TRUE(f.v2);
			seen.insert(f.hdr.seq);
			if (f.hdr.status == static_cast<std::uint8_t>(Status::BUSY)) busy++;
			else EXPECT_EQ(f.hdr.status, static_cast<std::uint8_t>(Status::OK)) << f.Describe();
		}
		for (int i = 0; i < n; i++) EXPECT_EQ(seen.count(static_cast<std::uint16_t>(900 + i)), 1u) << "SEQ " << 900 + i;
		EXPECT_TRUE(link.Silent(300ms)) << "extra replies";
		std::cout << "  " << n << " requests at once: " << busy << " answered BUSY\n";
	}

	// --- Synthesiser relay (section 10) -------------------------------------------------------

	class FirmwareV2Synth : public FirmwareV2
	{
	protected:
		void SetUp() override
		{
			FirmwareV2::SetUp();
			if (HasFatalFailure() || IsSkipped()) return;
			if (!SynthPresent()) GTEST_SKIP() << "no synthesiser reachable (RELAY_MAX_INFLIGHT 0)";
		}
	};

	TEST_F(FirmwareV2Synth, RelayedRead)
	{
		for (std::uint16_t reg : { 0, 5, 6, 7, 8 }) {
			SCOPED_TRACE(reg);
			const RxFrame f = Transact(SynthRegReadV2(1000 + reg, reg));
			ExpectReply(f, 1000 + reg, Status::OK);
			EXPECT_EQ(f.hdr.target(), Target::SYNTH) << "reply target echoes the request";
			EXPECT_EQ(f.hdr.cmd, CMD_SYNTH_REG);
			ASSERT_EQ(f.hdr.len, 2);
			EXPECT_EQ(f.Word(0), synthRegs[reg]);
		}
	}

	TEST_F(FirmwareV2Synth, RelayedReadOfSynthProtocolInfo)
	{
		// The synth's own PINFO (section 7.1 step 3, optional): v1 synths return zeros
		const RxFrame f = Transact(SynthRegReadV2(1010, ProtocolV2::InfoBase, 20));
		ExpectReply(f, 1010, Status::OK);
		ASSERT_EQ(f.hdr.len, 20);
		std::cout << "  synth PINFO magic 0x" << std::hex << f.Word(0) << std::dec << "\n";
	}

	TEST_F(FirmwareV2Synth, RelayPayloadLimit)
	{
		// More than can be expressed in v1 on the synth link: refused without forwarding
		const std::uint16_t tooMany = static_cast<std::uint16_t>(std::max<int>(pinfo[7], 64) + 2);
		ExpectReply(Transact(SynthRegReadV2(1020, 0, tooMany)), 1020, Status::BAD_LEN);
		// Then the relay still works
		ExpectReply(Transact(SynthRegReadV2(1021, 0)), 1021, Status::OK);
	}

	TEST_F(FirmwareV2Synth, SynthAndControllerRequestsInterleaved)
	{
		// More synth requests than RELAY_MAX_INFLIGHT, mixed with controller requests: the
		// controller applies backpressure, everything is answered once, and synth replies keep
		// their order (section 8.2)
		std::vector<std::pair<std::uint16_t, bool>> sent;   // SEQ, synth?
		Bytes all;
		for (int i = 0; i < 6; i++) {
			const bool synth = (i % 2) == 0;
			const std::uint16_t seq = static_cast<std::uint16_t>(1100 + i);
			const std::uint16_t reg = static_cast<std::uint16_t>(i % 3 == 0 ? 0 : 5);
			const Bytes fr = ProtocolV2::BuildFrame(synth ? SynthRegReadV2(seq, reg) : CtrlrRegReadV2(seq, reg), {});
			all.insert(all.end(), fr.begin(), fr.end());
			sent.push_back({ seq, synth });
		}
		ASSERT_TRUE(link.Send(all));
		std::vector<std::uint16_t> synthOrder;
		std::set<std::uint16_t> seen;
		for (std::size_t i = 0; i < sent.size(); i++) {
			RxFrame f;
			ASSERT_TRUE(link.Receive(f, 3000ms)) << "reply " << i;
			ASSERT_TRUE(f.v2);
			EXPECT_EQ(f.hdr.status, static_cast<std::uint8_t>(Status::OK)) << f.Describe();
			EXPECT_TRUE(seen.insert(f.hdr.seq).second) << "duplicate reply " << f.Describe();
			if (f.hdr.target() == Target::SYNTH) synthOrder.push_back(f.hdr.seq);
		}
		EXPECT_EQ(synthOrder, (std::vector<std::uint16_t>{ 1100, 1102, 1104 }));
	}

	// v1 has no SEQ, so a v1 host relies on the device answering each request once, with replies
	// it can tell apart.  Pipelined synth and controller requests: all must be answered.
	TEST_F(FirmwareV2Synth, V1PipelinedMixedTargets)
	{
		Bytes all;
		constexpr int N = 8;
		for (int i = 0; i < N; i++) {
			HostReport r = V1RegRead((i % 2 == 0) ? HostReport::Actions::SYNTH_REG : HostReport::Actions::CTRLR_REG, 0);
			const Bytes b = r.SerialStream();
			all.insert(all.end(), b.begin(), b.end());
		}
		ASSERT_TRUE(link.Send(all));
		std::string order;
		int synth = 0, ctrlr = 0;
		for (int i = 0; i < N; i++) {
			RxFrame f;
			if (!link.Receive(f, 3000ms)) break;
			ASSERT_FALSE(f.v2) << f.Describe();
			const bool isSynth = f.raw.at(0) == static_cast<std::uint8_t>(ReportTypes::DEVICE_REPORT_ID_SYNTH);
			order += isSynth ? 'S' : 'C';
			const auto v = f.v1.Payload<std::vector<std::uint16_t>>();
			ASSERT_EQ(v.size(), 1u) << f.Describe();
			EXPECT_EQ(v[0], isSynth ? synthRegs[0] : ctrlrRegs[0]) << f.Describe();
			(isSynth ? synth : ctrlr)++;
		}
		std::cout << "  v1 replies to SCSCSCSC sent back to back: " << order << "\n";
		EXPECT_EQ(synth, N / 2) << "synth replies";
		EXPECT_EQ(ctrlr, N / 2) << "controller replies";
	}

	// --- Connections (sections 2, 9) -----------------------------------------------------------

	TEST_F(FirmwareV2, NewConnectionStartsClean)
	{
		// Leave requests unanswered when the connection closes; the next connection must not see
		// their replies
		Bytes all;
		for (int i = 0; i < 3; i++) {
			const Bytes fr = ProtocolV2::BuildFrame(CtrlrRegReadV2(static_cast<std::uint16_t>(1200 + i), 0), {});
			all.insert(all.end(), fr.begin(), fr.end());
		}
		ASSERT_TRUE(link.Send(all));
		link.Close();
		std::this_thread::sleep_for(200ms);
		ASSERT_TRUE(link.Connect(HilSystem::Get().DeviceIp()));
		RxFrame stale;
		EXPECT_FALSE(link.Receive(stale, 500ms)) << "stale reply from the previous connection: " << stale.Describe();
		link.Drain(100ms);
		// v1 probe first, as a host does (section 7.1)
		EXPECT_EQ(ReadV1(HostReport::Actions::CTRLR_REG, ProtocolV2::InfoBase, 20), pinfo);
		ExpectReply(Transact(CtrlrRegReadV2(1210, 0)), 1210, Status::OK);
	}

	// v1 clients are affected the same way (spec section 9)
	TEST_F(FirmwareV2, NewConnectionStartsCleanV1)
	{
		Bytes all;
		for (std::uint16_t r : { 0, 5, 6 }) {
			const Bytes fr = V1RegRead(HostReport::Actions::CTRLR_REG, r).SerialStream();
			all.insert(all.end(), fr.begin(), fr.end());
		}
		ASSERT_TRUE(link.Send(all));
		link.Close();
		std::this_thread::sleep_for(200ms);
		ASSERT_TRUE(link.Connect(HilSystem::Get().DeviceIp()));
		RxFrame stale;
		EXPECT_FALSE(link.Receive(stale, 500ms)) << "stale reply from the previous connection: " << stale.Describe();
		// The new client's first request is answered with its own register
		EXPECT_EQ(ReadV1(HostReport::Actions::CTRLR_REG, 7, 2), std::vector<std::uint16_t>{ ctrlrRegs[7] });
	}

	// A request half received when the connection closes must not swallow the next client's first
	// request.  The new client's request is v1, so it has no opening delimiter to resync on.
	TEST_F(FirmwareV2, HalfV2RequestAtCloseIsDiscarded)
	{
		const Bytes fr = ProtocolV2::BuildFrame(CtrlrRegReadV2(1220, 0), {});
		ASSERT_TRUE(link.Send(Bytes(fr.begin(), fr.begin() + fr.size() / 2)));
		link.Close();
		std::this_thread::sleep_for(200ms);
		ASSERT_TRUE(link.Connect(HilSystem::Get().DeviceIp()));
		EXPECT_EQ(ReadV1(HostReport::Actions::CTRLR_REG, 0, 2), std::vector<std::uint16_t>{ ctrlrRegs[0] })
			<< "the first request on the new connection went unanswered";
		ExpectReply(Transact(CtrlrRegReadV2(1221, 0)), 1221, Status::OK);
	}

	TEST_F(FirmwareV2, HalfV1RequestAtCloseIsDiscarded)
	{
		const Bytes fr = V1RegRead(HostReport::Actions::CTRLR_REG, 0).SerialStream();
		ASSERT_TRUE(link.Send(Bytes(fr.begin(), fr.begin() + fr.size() / 2)));
		link.Close();
		std::this_thread::sleep_for(200ms);
		ASSERT_TRUE(link.Connect(HilSystem::Get().DeviceIp()));
		EXPECT_EQ(ReadV1(HostReport::Actions::CTRLR_REG, 5, 2), std::vector<std::uint16_t>{ ctrlrRegs[5] })
			<< "the first request on the new connection went unanswered or got the wrong reply";
	}

	// Synthesiser replies that arrive after the close go nowhere, under either protocol
	TEST_F(FirmwareV2Synth, NewConnectionStartsCleanRelayed)
	{
		Bytes all;
		for (int i = 0; i < 2; i++) {
			const Bytes v2 = ProtocolV2::BuildFrame(SynthRegReadV2(static_cast<std::uint16_t>(1230 + i), 0), {});
			const Bytes v1 = V1RegRead(HostReport::Actions::SYNTH_REG, 0).SerialStream();
			all.insert(all.end(), v2.begin(), v2.end());
			all.insert(all.end(), v1.begin(), v1.end());
		}
		ASSERT_TRUE(link.Send(all));
		link.Close();
		ASSERT_TRUE(link.Connect(HilSystem::Get().DeviceIp()));
		RxFrame stale;
		EXPECT_FALSE(link.Receive(stale, 1500ms)) << "stale reply from the previous connection: " << stale.Describe();
		ExpectReply(Transact(SynthRegReadV2(1240, 0)), 1240, Status::OK);
		EXPECT_EQ(ReadV1(HostReport::Actions::SYNTH_REG, 0, 2), std::vector<std::uint16_t>{ synthRegs[0] });
	}

	TEST_F(FirmwareV2, ManyReconnections)
	{
		for (int i = 0; i < 20; i++) {
			SCOPED_TRACE(i);
			link.Close();
			ASSERT_TRUE(link.Connect(HilSystem::Get().DeviceIp()));
			ExpectReply(Transact(CtrlrRegReadV2(static_cast<std::uint16_t>(1300 + i), 0)), static_cast<std::uint16_t>(1300 + i), Status::OK);
		}
	}

	// --- Timing and soak -------------------------------------------------------------------------

	TEST_F(FirmwareV2, RoundTripTimesV1AndV2)
	{
		constexpr int N = 300;
		auto time = [&](auto fn) {
			const auto t0 = std::chrono::steady_clock::now();
			for (int i = 0; i < N; i++) fn(i);
			return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() / N;
		};
		const double v1 = time([&](int) { ASSERT_EQ(ReadV1(HostReport::Actions::CTRLR_REG, 0, 2).size(), 1u); });
		const double v2 = time([&](int i) { RxFrame f; ASSERT_TRUE(link.TransactV2(CtrlrRegReadV2(static_cast<std::uint16_t>(i), 0), {}, f)); });
		std::cout << "  controller register read round trip: v1 " << v1 << " us, v2 " << v2 << " us\n";
		if (SynthPresent()) {
			const double s1 = time([&](int) { ASSERT_EQ(ReadV1(HostReport::Actions::SYNTH_REG, 0, 2).size(), 1u); });
			const double s2 = time([&](int i) { RxFrame f; ASSERT_TRUE(link.TransactV2(SynthRegReadV2(static_cast<std::uint16_t>(i), 0), {}, f)); });
			std::cout << "  synth register read round trip:      v1 " << s1 << " us, v2 " << s2 << " us\n";
		}
		// v2 adds COBS and a CRC-32C; it shouldn't be dramatically slower
		EXPECT_LT(v2, 3 * v1 + 1000);
	}

	TEST_F(FirmwareV2, Soak)
	{
		// Random controller and synth reads of registers with known values, with up to
		// MAX_INFLIGHT outstanding and random SEQs.  Every reply must match its own request.
		struct Req { bool synth; std::uint16_t reg; std::uint16_t expect; };
		std::vector<std::pair<bool, std::uint16_t>> choices;
		for (auto& kv : ctrlrRegs) choices.push_back({ false, kv.first });
		for (std::size_t i = 0; i < 10; i++) choices.push_back({ false, static_cast<std::uint16_t>(ProtocolV2::InfoBase + i) });
		for (auto& kv : synthRegs) choices.push_back({ true, kv.first });
		auto expected = [&](bool synth, std::uint16_t reg) -> std::uint16_t {
			if (synth) return synthRegs[reg];
			if (reg >= ProtocolV2::InfoBase && reg < ProtocolV2::InfoBase + 10) return pinfo[reg - ProtocolV2::InfoBase];
			return ctrlrRegs[reg];
		};

		std::mt19937 rng(std::random_device{}());
		std::map<std::uint16_t, Req> outstanding;
		std::uint16_t seq = static_cast<std::uint16_t>(rng());
		long sent = 0, ok = 0, busy = 0;
		const int window = std::max<int>(1, MaxInflight());
		int synthOut = 0;
		const int relayWindow = std::max<int>(1, pinfo[8]);
		const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(Settings().soakSeconds);
		while (std::chrono::steady_clock::now() < end || !outstanding.empty()) {
			// Keep the windows full until time is up
			while (std::chrono::steady_clock::now() < end && static_cast<int>(outstanding.size()) < window) {
				auto c = choices[rng() % choices.size()];
				if (c.first && synthOut >= relayWindow) c = { false, 0 };
				seq++;
				while (outstanding.count(seq)) seq++;
				const Header h = c.first ? SynthRegReadV2(seq, c.second) : CtrlrRegReadV2(seq, c.second);
				ASSERT_TRUE(link.Send(ProtocolV2::BuildFrame(h, {})));
				outstanding[seq] = { c.first, c.second, expected(c.first, c.second) };
				if (c.first) synthOut++;
				sent++;
			}
			RxFrame f;
			ASSERT_TRUE(link.Receive(f, 3000ms)) << outstanding.size() << " requests unanswered after " << sent << " sent";
			ASSERT_TRUE(f.v2) << f.Describe();
			ASSERT_EQ(f.result, ProtocolV2::DecodeResult::OK) << f.Describe();
			auto it = outstanding.find(f.hdr.seq);
			ASSERT_NE(it, outstanding.end()) << "reply to no outstanding request: " << f.Describe();
			const Req r = it->second;
			outstanding.erase(it);
			if (r.synth) synthOut--;
			EXPECT_EQ(f.hdr.target(), r.synth ? Target::SYNTH : Target::CONTROLLER) << f.Describe();
			if (f.hdr.status == static_cast<std::uint8_t>(Status::BUSY)) { busy++; continue; }
			ASSERT_EQ(f.hdr.status, static_cast<std::uint8_t>(Status::OK)) << f.Describe();
			EXPECT_EQ(f.hdr.addr, r.reg) << f.Describe();
			ASSERT_EQ(f.hdr.len, 2) << f.Describe();
			ASSERT_EQ(f.Word(0), r.expect) << "wrong value for " << (r.synth ? "synth" : "controller") << " register " << r.reg << ": " << f.Describe();
			ok++;
		}
		std::cout << "  soak: " << sent << " requests, " << ok << " OK, " << busy << " BUSY in " << Settings().soakSeconds << " s\n";
		EXPECT_TRUE(link.Silent(300ms)) << "extra replies after the soak";
	}

	// --- Interrupt connect-back (section 9) ----------------------------------------------------
	//
	// A device that advertises protocol v2 in its discovery reply ("PVER: 2") serves the message
	// connection without waiting for the interrupt connect-back to host:28245, so a v2 host needs
	// no listening port (and no firewall rule).  It still connects back, for v1 hosts.

	namespace {
		// The PVER the device advertises in its discovery reply (-1 if none), or fails the test
		long AdvertisedPver()
		{
			std::string why;
			const std::string reply = DiscoveryReply(HilSystem::Get().DeviceIp(), why);
			EXPECT_FALSE(reply.empty()) << why;
			return DiscoveryField(reply, "PVER");
		}
	}

	TEST(FirmwareConnectBack, DiscoveryAdvertisesProtocolVersion)
	{
		HIL_REQUIRE_ETHERNET();
		HilSystem::Get().Disconnect();
		std::string why;
		const std::string reply = DiscoveryReply(HilSystem::Get().DeviceIp(), why);
		ASSERT_FALSE(reply.empty()) << why;
		EXPECT_GE(DiscoveryField(reply, "PVER"), 2) << "no \"PVER: 2\" line in the discovery reply:\n" << reply;
		// The lines the library already reads are still there
		EXPECT_NE(reply.find("SNO: "), std::string::npos) << reply;
	}

	// A host that doesn't listen on 28245 is answered at once, connection after connection
	TEST(FirmwareConnectBack, AnswersWithoutConnectBack)
	{
		HIL_REQUIRE_ETHERNET();
		HilSystem::Get().Disconnect();
		if (AdvertisedPver() < 2) GTEST_SKIP() << "the device doesn't advertise PVER 2 when discovered";
		const std::string ip = HilSystem::Get().DeviceIp();
		for (int i = 0; i < 5; i++) {
			SCOPED_TRACE("connection " + std::to_string(i));
			RawLink link;
			ASSERT_TRUE(link.Connect(ip, 2000ms, RawLink::MessagePort, false)) << link.Error();
			const auto t0 = std::chrono::steady_clock::now();
			RxFrame f;
			ASSERT_TRUE(link.TransactV1(V1RegRead(HostReport::Actions::CTRLR_REG, ProtocolV2::InfoBase, 20), f, 3000ms))
				<< "the v1 probe went unanswered without the connect-back";
			const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
			EXPECT_LT(ms, 250) << "the first reply took " << ms << " ms: is the device waiting for its connect-back?";
			const auto words = f.v1.Payload<std::vector<std::uint16_t>>();
			ASSERT_FALSE(words.empty());
			EXPECT_EQ(words[0], ProtocolV2::InfoMagic);
			RxFrame g;
			ASSERT_TRUE(link.TransactV2(CtrlrRegReadV2(static_cast<std::uint16_t>(1300 + i), 0), {}, g));
			EXPECT_EQ(g.hdr.seq, 1300 + i);
			EXPECT_EQ(g.Status(), Status::OK);
			link.Close();
			std::this_thread::sleep_for(100ms);
		}
	}

	// A v1 host connecting just after a v2 host (whose connect-back went unanswered) still gets
	// its connect-back, and its requests answered
	TEST(FirmwareConnectBack, V1HostAfterV2HostGetsConnectBack)
	{
		HIL_REQUIRE_ETHERNET();
		HilSystem::Get().Disconnect();
		if (AdvertisedPver() < 2) GTEST_SKIP() << "the device doesn't advertise PVER 2 when discovered";
		const std::string ip = HilSystem::Get().DeviceIp();
		for (int i = 0; i < 3; i++) {
			SCOPED_TRACE("round " + std::to_string(i));
			{
				RawLink v2host;
				ASSERT_TRUE(v2host.Connect(ip, 2000ms, RawLink::MessagePort, false)) << v2host.Error();
				RxFrame f;
				ASSERT_TRUE(v2host.TransactV1(V1RegRead(HostReport::Actions::CTRLR_REG, 0), f, 3000ms));
			}
			std::this_thread::sleep_for(100ms);
			RawLink v1host;
			ASSERT_TRUE(v1host.Connect(ip, 4000ms)) << v1host.Error();
			RxFrame f;
			EXPECT_TRUE(v1host.TransactV1(V1RegRead(HostReport::Actions::CTRLR_REG, 0), f, 2000ms));
			v1host.Close();
			std::this_thread::sleep_for(100ms);
		}
	}

}
