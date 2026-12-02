// White-box access to the connection under test (library internals).  Not for the public-API
// tests.
#ifndef IMS_HIL_INTERNALS_H__
#define IMS_HIL_INTERNALS_H__

#include "HilSystem.h"

#include "CM_Common.h"
#include "HostReport.h"
#include "DeviceReport.h"

#include <cstdint>
#include <vector>

namespace iMS::hil {

	// The connection manager of the system under test
	inline CM_Common* Conn()
	{
		auto sys = HilSystem::Get().System();
		return sys ? dynamic_cast<CM_Common*>(sys->Connection().get()) : nullptr;
	}

	// v1 request builders (the library converts them to v2 when v2 is in use)
	inline HostReport RegRead(HostReport::Actions action, std::uint16_t addr, std::uint16_t bytes = 2)
	{
		HostReport r(action, HostReport::Dir::READ, addr);
		ReportFields f = r.Fields();
		f.len = bytes;
		r.Fields(f);
		return r;
	}

	inline HostReport RegWrite(HostReport::Actions action, std::uint16_t addr, const std::vector<std::uint16_t>& words)
	{
		HostReport r(action, HostReport::Dir::WRITE, addr);
		r.Payload<std::vector<std::uint16_t>>(words);
		return r;
	}

	// True if a completed reply is free of errors
	inline bool ReplyOk(const DeviceReport& r)
	{
		return r.Done() && !r.RxCRC() && !r.TxCRC() && !r.TxTimeout() && !r.GeneralError();
	}

}

#endif
