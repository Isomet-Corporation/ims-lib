// The iMS system under test, discovered once per run and shared by every test.
//
// This header uses only the library's public headers, so the public-API tests that include it
// stay black-box.  Choosing the protocol needs the connection manager (a private interface);
// that is done inside HilSystem.cpp.
#ifndef IMS_HIL_SYSTEM_H__
#define IMS_HIL_SYSTEM_H__

#include "ConnectionList.h"
#include "IMSSystem.h"

#include <gtest/gtest.h>

#include <memory>
#include <ostream>
#include <string>

namespace iMS::hil {

	// The message protocol a test runs under
	enum class Protocol { V1, V2 };
	inline const char* Name(Protocol p) { return p == Protocol::V1 ? "V1" : "V2"; }
	inline std::ostream& operator<<(std::ostream& os, Protocol p) { return os << Name(p); }

	class HilSystem
	{
	public:
		static HilSystem& Get();

		// Scan the configured connection module for the system named in the settings, then find
		// out whether the connection can use protocol v2.  Returns false, with the reason, if the
		// system isn't found.  The system is left disconnected.
		bool Discover(std::string& why);
		void Release();

		std::shared_ptr<IMSSystem> System() const { return m_system; }
		// Device IP address (from --ims-ip, else from the discovered port "serial:ip")
		std::string DeviceIp() const;
		std::string Serial() const;
		// The system was found over Ethernet (CM_ETH); the wire tests need it
		bool IsEthernet() const { return m_ethernet; }
		// The connection negotiates protocol v2 (false on CYUSB, or with v1 firmware)
		bool V2Available() const { return m_v2Available; }

		// (Re)connect under the given protocol.  Returns false, with the reason, if the
		// connection failed or the protocol negotiated isn't the one asked for.
		bool Connect(Protocol p, std::string& why);
		void Disconnect();
		bool Connected() const;

	private:
		std::unique_ptr<ConnectionList> m_list;
		std::shared_ptr<IMSSystem> m_system;
		bool m_ethernet{ false };
		bool m_v2Available{ false };
	};

	// Skip the current test unless the system is on Ethernet / the connection can use v2
#define HIL_REQUIRE_ETHERNET() \
	do { if (!::iMS::hil::HilSystem::Get().IsEthernet()) GTEST_SKIP() << "Ethernet only (testing over another connection)"; } while (0)
#define HIL_REQUIRE_V2() \
	do { if (!::iMS::hil::HilSystem::Get().V2Available()) GTEST_SKIP() << "the connection doesn't negotiate protocol v2"; } while (0)

	// Fixture base: the system connected under protocol GetParam() for each test
	class ConnectedTest : public ::testing::TestWithParam<Protocol>
	{
	protected:
		std::shared_ptr<IMSSystem> ims;

		void SetUp() override
		{
			if (GetParam() == Protocol::V2) HIL_REQUIRE_V2();
			std::string why;
			ASSERT_TRUE(HilSystem::Get().Connect(GetParam(), why)) << why;
			ims = HilSystem::Get().System();
		}
		void TearDown() override
		{
			ims.reset();
			HilSystem::Get().Disconnect();
		}
	};

	inline std::string ProtocolParamName(const ::testing::TestParamInfo<Protocol>& info)
	{
		return Name(info.param);
	}

}

#endif
