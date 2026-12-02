#include "HilSystem.h"
#include "HilConfig.h"

#include "CM_Common.h"
#include "IConnectionManager.h"

#include <algorithm>
#include <iostream>
#include <sstream>

namespace iMS::hil {

	HilSystem& HilSystem::Get()
	{
		static HilSystem s;
		return s;
	}

	bool HilSystem::Discover(std::string& why)
	{
		const Config& cfg = Settings();
		m_list = std::make_unique<ConnectionList>();

		// Ethernet only: the other modules would probe serial ports and USB for nothing
		const auto& modules = m_list->Modules();
		if (std::find(modules.begin(), modules.end(), "CM_ETH") == modules.end()) {
			why = "the library has no Ethernet connection module (CM_ETH) on this platform";
			return false;
		}
		for (const auto& m : modules) m_list->Config(m).IncludeInScan = (m == "CM_ETH");
		if (!cfg.nic.empty()) m_list->Config("CM_ETH").PortMask.push_back(cfg.nic);

		const auto found = m_list->Scan();
		std::ostringstream seen;
		for (const auto& s : found) {
			seen << " " << s->ConnPort();
			const std::string port = s->ConnPort();
			const std::string sn = port.substr(0, port.find(':'));
			if (!m_system && (cfg.serial.empty() || sn == cfg.serial)) m_system = s;
		}
		if (!m_system) {
			why = found.empty()
				? std::string("no iMS system answered the Ethernet discovery broadcast")
				: "system " + cfg.serial + " not found; found:" + seen.str();
			return false;
		}
		// Scan leaves the system disconnected
		std::cout << "[ HIL      ] testing " << m_system->ConnPort()
			<< ": controller " << (m_system->Ctlr().IsValid() ? m_system->Ctlr().Model() : std::string("(none)"))
			<< ", synthesiser " << (m_system->Synth().IsValid() ? m_system->Synth().Model() : std::string("(none)")) << "\n";
		return true;
	}

	void HilSystem::Release()
	{
		if (m_system && m_system->Open()) m_system->Disconnect();
		m_system.reset();
		m_list.reset();
	}

	std::string HilSystem::Serial() const
	{
		if (!m_system) return {};
		const std::string port = m_system->ConnPort();
		return port.substr(0, port.find(':'));
	}

	std::string HilSystem::DeviceIp() const
	{
		if (!Settings().deviceIp.empty()) return Settings().deviceIp;
		if (!m_system) return {};
		// ConnPort is "serial:ip", with "-n" appended if the same port was found more than once
		const std::string port = m_system->ConnPort();
		const auto colon = port.find(':');
		if (colon == std::string::npos) return {};
		std::string ip = port.substr(colon + 1);
		const auto dash = ip.find('-');
		if (dash != std::string::npos) ip.resize(dash);
		return ip;
	}

	bool HilSystem::Connect(Protocol p, std::string& why)
	{
		if (!m_system) { why = "no system (discovery failed)"; return false; }
		if (m_system->Open()) m_system->Disconnect();

		auto conn = m_system->Connection();
		conn->SetProtocolPreference(p == Protocol::V2
			? IConnectionManager::ProtocolPreference::AUTO
			: IConnectionManager::ProtocolPreference::V1);
		m_system->Connect();
		if (!m_system->Open()) { why = "connection to " + m_system->ConnPort() + " failed"; return false; }

		auto* cm = dynamic_cast<CM_Common*>(conn.get());
		const bool v2 = cm && cm->ProtocolV2Active();
		if (v2 != (p == Protocol::V2)) {
			why = std::string("asked for ") + Name(p) + " but the connection negotiated " + (v2 ? "V2" : "V1");
			m_system->Disconnect();
			return false;
		}
		return true;
	}

	void HilSystem::Disconnect()
	{
		if (m_system && m_system->Open()) m_system->Disconnect();
	}

	bool HilSystem::Connected() const
	{
		return m_system && m_system->Open();
	}

}
