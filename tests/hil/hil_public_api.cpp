// Hardware-in-the-loop: the public API, black-box.
//
// Only the library's public headers are used here (plus the shared HIL harness, which itself
// exposes only public types).  Every test runs twice, once under protocol v1 and once under v2,
// and must behave the same under both: protocol v2 must be invisible to applications.
//
// Everything here only reads from the system (or writes registers that the library rewrites
// anyway when a module object is constructed).  Nothing changes the RF output or persistent
// storage.

#include "HilConfig.h"
#include "HilEvents.h"
#include "HilSystem.h"

#include "Auxiliary.h"
#include "Diagnostics.h"
#include "FileSystem.h"
#include "ImageOps.h"
#include "SignalPath.h"
#include "SystemFunc.h"
#include "VCO.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cmath>
#include <set>
#include <thread>

namespace iMS::hil {

	using namespace std::chrono_literals;

	// Long enough for a synthesiser round trip under either protocol, with margin for the
	// controller's relay timeout (1 s) and the host's 1.5 s synth timeout on v2
	constexpr auto EventTimeout = 5000ms;

	class PublicApi : public ConnectedTest {};

	// Synthesiser models with no RF amplifier ADCs (forward/reflected power, DC current) and no
	// external analogue inputs: the firmware answers those commands with UNKNOWN_CMD
	bool HasAnalogueAdcs(const std::string& synthModel)
	{
		return synthModel != "iCSA";
	}

	// --- Identity and connection ---------------------------------------------------------------

	TEST_P(PublicApi, IdentityMatchesDiscovery)
	{
		ASSERT_TRUE(ims->Ctlr().IsValid());
		EXPECT_FALSE(ims->Ctlr().Model().empty());
		ASSERT_TRUE(ims->Synth().IsValid()) << "the HIL suite expects a synthesiser behind the controller";
		EXPECT_FALSE(ims->Synth().Model().empty());

		// Re-identify over this connection's protocol and compare with what the scan found (v1)
		const std::string ctlrModel = ims->Ctlr().Model();
		const std::string synthModel = ims->Synth().Model();
		std::ostringstream ctlrVer, synthVer;
		ctlrVer << ims->Ctlr().GetVersion();
		synthVer << ims->Synth().GetVersion();
		const int fstEntries = FileSystemTableViewer(ims).Entries();
		const int images = ImageTableViewer(ims).Entries();

		ASSERT_TRUE(ims->Initialise());
		EXPECT_EQ(ims->Ctlr().Model(), ctlrModel);
		EXPECT_EQ(ims->Synth().Model(), synthModel);
		std::ostringstream ctlrVer2, synthVer2;
		ctlrVer2 << ims->Ctlr().GetVersion();
		synthVer2 << ims->Synth().GetVersion();
		EXPECT_EQ(ctlrVer2.str(), ctlrVer.str());
		EXPECT_EQ(synthVer2.str(), synthVer.str());
		EXPECT_EQ(FileSystemTableViewer(ims).Entries(), fstEntries);
		EXPECT_EQ(ImageTableViewer(ims).Entries(), images);
	}

	TEST_P(PublicApi, RepeatedConnectAndDisconnect)
	{
		SystemFunc sf(ims);
		for (int i = 0; i < 10; i++) {
			SCOPED_TRACE(i);
			std::string why;
			ASSERT_TRUE(HilSystem::Get().Connect(GetParam(), why)) << why;
			EventLog log;
			auto sub = Subscribe(sf, SystemFuncEvents::Count, log, &SystemFunc::SystemFuncEventSubscribe, &SystemFunc::SystemFuncEventUnsubscribe);
			ASSERT_TRUE(sf.GetClockReferenceMode());
			ASSERT_TRUE(log.WaitFor(SystemFuncEvents::MASTER_CLOCK_REF_MODE, 1, EventTimeout));
			HilSystem::Get().Disconnect();
			EXPECT_FALSE(ims->Open());
		}
	}

	// --- SystemFunc ----------------------------------------------------------------------------

	TEST_P(PublicApi, ClockReferenceQueries)
	{
		SystemFunc sf(ims);
		EventLog log;
		auto sub = Subscribe(sf, SystemFuncEvents::Count, log, &SystemFunc::SystemFuncEventSubscribe, &SystemFunc::SystemFuncEventUnsubscribe);

		ASSERT_TRUE(sf.GetClockReferenceStatus());
		ASSERT_TRUE(sf.GetClockReferenceMode());
		ASSERT_TRUE(sf.GetClockReferenceFrequency());
		ASSERT_TRUE(log.WaitFor(SystemFuncEvents::MASTER_CLOCK_REF_STATUS, 1, EventTimeout));
		ASSERT_TRUE(log.WaitFor(SystemFuncEvents::MASTER_CLOCK_REF_MODE, 1, EventTimeout));
		ASSERT_TRUE(log.WaitForDouble(SystemFuncEvents::MASTER_CLOCK_REF_FREQ, 1, EventTimeout));

		// The status is reported as read (an iMS4d with no reference reads 1, which isn't one of
		// the PLLLockStatus values), so only the reply is checked
		EXPECT_GE(log.Doubles(SystemFuncEvents::MASTER_CLOCK_REF_FREQ).at(0), 0.0);
		std::cout << "  clock reference: status " << log.Ints(SystemFuncEvents::MASTER_CLOCK_REF_STATUS).at(0)
			<< ", mode " << log.Ints(SystemFuncEvents::MASTER_CLOCK_REF_MODE).at(0)
			<< ", frequency " << log.Doubles(SystemFuncEvents::MASTER_CLOCK_REF_FREQ).at(0) << " Hz\n";
	}

	TEST_P(PublicApi, SynthTemperatures)
	{
		SystemFunc sf(ims);
		EventLog log;
		auto sub = Subscribe(sf, SystemFuncEvents::Count, log, &SystemFunc::SystemFuncEventSubscribe, &SystemFunc::SystemFuncEventUnsubscribe);

		ASSERT_TRUE(sf.ReadSystemTemperature(SystemFunc::TemperatureSensor::TEMP_SENSOR_1));
		ASSERT_TRUE(sf.ReadSystemTemperature(SystemFunc::TemperatureSensor::TEMP_SENSOR_2));
		ASSERT_TRUE(log.WaitForDouble(SystemFuncEvents::SYNTH_TEMPERATURE_1, 1, EventTimeout));
		ASSERT_TRUE(log.WaitForDouble(SystemFuncEvents::SYNTH_TEMPERATURE_2, 1, EventTimeout));
		for (int e : { SystemFuncEvents::SYNTH_TEMPERATURE_1, SystemFuncEvents::SYNTH_TEMPERATURE_2 }) {
			const double t = log.Doubles(e).at(0);
			EXPECT_GT(t, -20.0);
			EXPECT_LT(t, 100.0);
			std::cout << "  synth temperature sensor " << (e == SystemFuncEvents::SYNTH_TEMPERATURE_1 ? 1 : 2) << ": " << t << " C\n";
		}
	}

	TEST_P(PublicApi, HeartbeatWhileQuerying)
	{
		SystemFunc sf(ims);
		EventLog log;
		auto sub = Subscribe(sf, SystemFuncEvents::Count, log, &SystemFunc::SystemFuncEventSubscribe, &SystemFunc::SystemFuncEventUnsubscribe);

		sf.StartHeartbeat(50);
		// Each query waits for its answer: SystemFunc keeps only the latest request of each kind,
		// so on a slow link (serial: about 15 ms a round trip) a query sent before the previous
		// one is answered replaces it
		constexpr int N = 40;
		for (int i = 0; i < N; i++) {
			ASSERT_TRUE(sf.GetClockReferenceMode());
			ASSERT_TRUE(log.WaitFor(SystemFuncEvents::MASTER_CLOCK_REF_MODE, i + 1, EventTimeout))
				<< log.Count(SystemFuncEvents::MASTER_CLOCK_REF_MODE) << " of " << (i + 1);
		}
		sf.StopHeartbeat();
		EXPECT_TRUE(sf.SendHeartbeat());
	}

	// Repeated queries: every one answered, all agreeing.  SystemFunc keeps only the latest request
	// of each kind (a new one replaces an unanswered one), so each query waits for its answer.
	TEST_P(PublicApi, RepeatedQueriesAllAnswered)
	{
		SystemFunc sf(ims);
		EventLog log;
		auto sub = Subscribe(sf, SystemFuncEvents::Count, log, &SystemFunc::SystemFuncEventSubscribe, &SystemFunc::SystemFuncEventUnsubscribe);

		constexpr int N = 100;
		const auto start = std::chrono::steady_clock::now();
		for (int i = 0; i < N; i++) {
			ASSERT_TRUE(sf.GetClockReferenceMode());
			ASSERT_TRUE(sf.GetClockReferenceStatus());
			ASSERT_TRUE(log.WaitFor(SystemFuncEvents::MASTER_CLOCK_REF_MODE, i + 1, EventTimeout)) << "query " << i;
			ASSERT_TRUE(log.WaitFor(SystemFuncEvents::MASTER_CLOCK_REF_STATUS, i + 1, EventTimeout)) << "query " << i;
		}
		const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
		std::cout << "  " << 2 * N << " synth queries in " << ms << " ms (pairs in flight together)\n";

		// The same register read 100 times gives the same value every time
		const auto modes = log.Ints(SystemFuncEvents::MASTER_CLOCK_REF_MODE);
		EXPECT_EQ(std::set<int>(modes.begin(), modes.end()).size(), 1u);
		std::this_thread::sleep_for(300ms);
		EXPECT_EQ(log.Count(SystemFuncEvents::MASTER_CLOCK_REF_MODE), N) << "more answers than requests";
	}

	// Several application threads using different modules at once
	TEST_P(PublicApi, ConcurrentModulesFromSeveralThreads)
	{
		SystemFunc sf(ims);
		Diagnostics diag(ims);
		SignalPath sp(ims);
		EventLog sfLog, diagLog;
		auto sub1 = Subscribe(sf, SystemFuncEvents::Count, sfLog, &SystemFunc::SystemFuncEventSubscribe, &SystemFunc::SystemFuncEventUnsubscribe);
		auto sub2 = Subscribe(diag, DiagnosticsEvents::Count, diagLog, &Diagnostics::DiagnosticsEventSubscribe, &Diagnostics::DiagnosticsEventUnsubscribe);

		const auto scope = sp.QueryCompensationScope();
		constexpr int N = 30;
		std::atomic<int> scopeMismatches{ 0 };
		// Each module keeps one request of a kind outstanding, so each thread waits for its answers
		std::thread t1([&] { for (int i = 0; i < N; i++) { sf.GetClockReferenceMode(); sfLog.WaitFor(SystemFuncEvents::MASTER_CLOCK_REF_MODE, i + 1, EventTimeout); } });
		std::thread t2([&] { for (int i = 0; i < N; i++) { diag.GetLoggedHours(Diagnostics::TARGET::SYNTH); diagLog.WaitForDouble(DiagnosticsEvents::SYN_LOGGED_HOURS, i + 1, EventTimeout); } });
		std::thread t3([&] { for (int i = 0; i < N / 3; i++) if (sp.QueryCompensationScope() != scope) scopeMismatches++; });
		t1.join(); t2.join(); t3.join();

		EXPECT_TRUE(sfLog.WaitFor(SystemFuncEvents::MASTER_CLOCK_REF_MODE, N, 60s)) << sfLog.Count(SystemFuncEvents::MASTER_CLOCK_REF_MODE);
		EXPECT_TRUE(diagLog.WaitForDouble(DiagnosticsEvents::SYN_LOGGED_HOURS, N, 60s)) << diagLog.DoubleCount(DiagnosticsEvents::SYN_LOGGED_HOURS);
		EXPECT_EQ(scopeMismatches.load(), 0);
		const auto hours = diagLog.Doubles(DiagnosticsEvents::SYN_LOGGED_HOURS);
		if (!hours.empty()) {
			// Logged hours only go up, and not by much during a test
			EXPECT_LE(*std::max_element(hours.begin(), hours.end()) - *std::min_element(hours.begin(), hours.end()), 1.0);
		}
	}

	// --- Diagnostics, auxiliary, VCO, signal path ---------------------------------------------

	TEST_P(PublicApi, LoggedHours)
	{
		Diagnostics diag(ims);
		EventLog log;
		auto sub = Subscribe(diag, DiagnosticsEvents::Count, log, &Diagnostics::DiagnosticsEventSubscribe, &Diagnostics::DiagnosticsEventUnsubscribe);

		ASSERT_TRUE(diag.GetLoggedHours(Diagnostics::TARGET::SYNTH));
		ASSERT_TRUE(log.WaitForDouble(DiagnosticsEvents::SYN_LOGGED_HOURS, 1, EventTimeout));
		EXPECT_GE(log.Doubles(DiagnosticsEvents::SYN_LOGGED_HOURS).at(0), 0.0);
		std::cout << "  synth logged hours: " << log.Doubles(DiagnosticsEvents::SYN_LOGGED_HOURS).at(0) << "\n";
	}

	TEST_P(PublicApi, DeviceTemperatures)
	{
		Diagnostics diag(ims);
		EventLog log;
		auto sub = Subscribe(diag, DiagnosticsEvents::Count, log, &Diagnostics::DiagnosticsEventSubscribe, &Diagnostics::DiagnosticsEventUnsubscribe);

		// The AO device and RF amplifier sensors read back through the synthesiser.  Without an
		// amplifier the read still answers (with a meaningless value), so only the answer is checked
		ASSERT_TRUE(diag.GetTemperature(Diagnostics::TARGET::AO_DEVICE));
		ASSERT_TRUE(diag.GetTemperature(Diagnostics::TARGET::RF_AMPLIFIER));
		EXPECT_TRUE(log.WaitForDouble(DiagnosticsEvents::AOD_TEMP_UPDATE, 1, EventTimeout));
		EXPECT_TRUE(log.WaitForDouble(DiagnosticsEvents::RFA_TEMP_UPDATE, 1, EventTimeout));
	}

	TEST_P(PublicApi, DiagnosticsUpdate)
	{
		if (!HasAnalogueAdcs(ims->Synth().Model())) GTEST_SKIP() << ims->Synth().Model() << " has no RF amplifier ADCs";
		Diagnostics diag(ims);
		EventLog log;
		auto sub = Subscribe(diag, DiagnosticsEvents::Count, log, &Diagnostics::DiagnosticsEventSubscribe, &Diagnostics::DiagnosticsEventUnsubscribe);

		ASSERT_TRUE(diag.UpdateDiagnostics());
		const int e = log.WaitForAny({ DiagnosticsEvents::DIAGNOSTICS_UPDATE_AVAILABLE, DiagnosticsEvents::DIAG_READ_FAILED }, 10s);
		ASSERT_NE(e, -1) << "no diagnostics event in 10 s";
		EXPECT_EQ(e, DiagnosticsEvents::DIAGNOSTICS_UPDATE_AVAILABLE);
		if (e == DiagnosticsEvents::DIAGNOSTICS_UPDATE_AVAILABLE) EXPECT_FALSE(diag.GetDiagnosticsData().empty());
	}

	TEST_P(PublicApi, AnalogInputs)
	{
		if (!HasAnalogueAdcs(ims->Synth().Model())) GTEST_SKIP() << ims->Synth().Model() << " has no external analogue inputs";
		Auxiliary aux(ims);
		EventLog log;
		auto sub = Subscribe(aux, AuxiliaryEvents::Count, log, &Auxiliary::AuxiliaryEventSubscribe, &Auxiliary::AuxiliaryEventUnsubscribe);

		ASSERT_TRUE(aux.UpdateAnalogIn());
		const int e = log.WaitForAny({ AuxiliaryEvents::EXT_ANLG_UPDATE_AVAILABLE, AuxiliaryEvents::EXT_ANLG_READ_FAILED }, 10s);
		ASSERT_NE(e, -1) << "no analogue input event in 10 s";
		EXPECT_EQ(e, AuxiliaryEvents::EXT_ANLG_UPDATE_AVAILABLE);
		if (e == AuxiliaryEvents::EXT_ANLG_UPDATE_AVAILABLE) EXPECT_EQ(aux.GetAnalogData().size(), 2u);
	}

	TEST_P(PublicApi, VcoVoltageInputs)
	{
		VCO vco(ims);
		EventLog log;
		auto sub = Subscribe(vco, VCOEvents::Count, log, &VCO::VCOEventSubscribe, &VCO::VCOEventUnsubscribe);

		ASSERT_TRUE(vco.ReadVoltageInput());
		const int e = log.WaitForAny({ VCOEvents::VCO_UPDATE_AVAILABLE, VCOEvents::VCO_READ_FAILED }, EventTimeout);
		ASSERT_NE(e, -1) << "no VCO event";
		EXPECT_EQ(e, VCOEvents::VCO_UPDATE_AVAILABLE);
	}

	TEST_P(PublicApi, CompensationScopeIsStable)
	{
		SignalPath sp(ims);
		const auto first = sp.QueryCompensationScope();
		for (int i = 0; i < 20; i++) EXPECT_EQ(sp.QueryCompensationScope(), first);
	}

	INSTANTIATE_TEST_SUITE_P(Hil, PublicApi, ::testing::Values(Protocol::V1, Protocol::V2), ProtocolParamName);

	// --- The two protocols give the same answers -----------------------------------------------

	namespace {
		struct Snapshot
		{
			int clockMode{ -1 }, clockStatus{ -1 };
			double clockFreq{ -1 };
			double synthHours{ -1 };
			int compScope{ -1 };
			std::string ctlrVersion, synthVersion;
		};

		Snapshot Take(std::shared_ptr<IMSSystem> ims)
		{
			Snapshot s;
			SystemFunc sf(ims);
			Diagnostics diag(ims);
			SignalPath sp(ims);
			EventLog sfLog, dLog;
			auto a = Subscribe(sf, SystemFuncEvents::Count, sfLog, &SystemFunc::SystemFuncEventSubscribe, &SystemFunc::SystemFuncEventUnsubscribe);
			auto b = Subscribe(diag, DiagnosticsEvents::Count, dLog, &Diagnostics::DiagnosticsEventSubscribe, &Diagnostics::DiagnosticsEventUnsubscribe);
			sf.GetClockReferenceMode();
			sf.GetClockReferenceStatus();
			sf.GetClockReferenceFrequency();
			diag.GetLoggedHours(Diagnostics::TARGET::SYNTH);
			if (sfLog.WaitFor(SystemFuncEvents::MASTER_CLOCK_REF_MODE, 1, EventTimeout)) s.clockMode = sfLog.Ints(SystemFuncEvents::MASTER_CLOCK_REF_MODE)[0];
			if (sfLog.WaitFor(SystemFuncEvents::MASTER_CLOCK_REF_STATUS, 1, EventTimeout)) s.clockStatus = sfLog.Ints(SystemFuncEvents::MASTER_CLOCK_REF_STATUS)[0];
			if (sfLog.WaitForDouble(SystemFuncEvents::MASTER_CLOCK_REF_FREQ, 1, EventTimeout)) s.clockFreq = sfLog.Doubles(SystemFuncEvents::MASTER_CLOCK_REF_FREQ)[0];
			if (dLog.WaitForDouble(DiagnosticsEvents::SYN_LOGGED_HOURS, 1, EventTimeout)) s.synthHours = dLog.Doubles(DiagnosticsEvents::SYN_LOGGED_HOURS)[0];
			s.compScope = static_cast<int>(sp.QueryCompensationScope());
			std::ostringstream cv, sv;
			cv << ims->Ctlr().GetVersion();
			sv << ims->Synth().GetVersion();
			s.ctlrVersion = cv.str();
			s.synthVersion = sv.str();
			return s;
		}
	}

	TEST(PublicApiCrossProtocol, SameAnswersUnderV1AndV2)
	{
		HIL_REQUIRE_V2();
		std::string why;
		ASSERT_TRUE(HilSystem::Get().Connect(Protocol::V1, why)) << why;
		ASSERT_TRUE(HilSystem::Get().System()->Initialise());
		const Snapshot v1 = Take(HilSystem::Get().System());
		ASSERT_TRUE(HilSystem::Get().Connect(Protocol::V2, why)) << why;
		ASSERT_TRUE(HilSystem::Get().System()->Initialise());
		const Snapshot v2 = Take(HilSystem::Get().System());
		HilSystem::Get().Disconnect();

		EXPECT_NE(v1.clockMode, -1);
		EXPECT_EQ(v1.clockMode, v2.clockMode);
		// The reference status and frequency are live measurements of the reference input (the
		// frequency varies by tens of kHz between reads, and status bits such as 8 come and go with
		// no reference connected), so they are only reported
		std::cout << "  clock reference status: v1 " << v1.clockStatus << ", v2 " << v2.clockStatus << "\n";
		std::cout << "  clock reference frequency: v1 " << v1.clockFreq << " Hz, v2 " << v2.clockFreq << " Hz\n";
		EXPECT_NE(v2.clockStatus, -1) << "no clock reference status under v2";
		EXPECT_GE(v2.clockFreq, 0.0);
		EXPECT_NEAR(v1.synthHours, v2.synthHours, 1.0);
		EXPECT_EQ(v1.compScope, v2.compScope);
		EXPECT_EQ(v1.ctlrVersion, v2.ctlrVersion);
		EXPECT_EQ(v1.synthVersion, v2.synthVersion);
	}

}
