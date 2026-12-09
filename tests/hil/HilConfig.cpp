#include "HilConfig.h"

#include <cstdlib>
#include <cstring>
#include <iostream>

namespace iMS::hil {

	Config& Settings()
	{
		static Config c;
		return c;
	}

	namespace {
		std::string Env(const char* name)
		{
			const char* v = std::getenv(name);
			return v ? std::string(v) : std::string();
		}

		bool Truthy(const std::string& v)
		{
			return !v.empty() && v != "0" && v != "false" && v != "no" && v != "off";
		}

		// "--name=value" or "--name" (flag).  Returns true if arg is this option.
		bool Option(const char* arg, const char* name, std::string& value, bool& hasValue)
		{
			const std::size_t n = std::strlen(name);
			if (std::strncmp(arg, name, n) != 0) return false;
			if (arg[n] == '\0') { hasValue = false; value.clear(); return true; }
			if (arg[n] == '=') { hasValue = true; value = arg + n + 1; return true; }
			return false;
		}
	}

	bool Config::Parse(int& argc, char** argv)
	{
		if (!Env("IMS_HIL_CM").empty()) module = Env("IMS_HIL_CM");
		serial = Env("IMS_HIL_SERIAL");
		nic = Env("IMS_HIL_NIC");
		port = Env("IMS_HIL_PORT");
		deviceIp = Env("IMS_HIL_IP");
		allowWrites = Truthy(Env("IMS_HIL_ALLOW_WRITES"));
		allowOutput = Truthy(Env("IMS_HIL_ALLOW_OUTPUT"));
		interactive = Truthy(Env("IMS_HIL_INTERACTIVE"));
		if (!Env("IMS_HIL_SOAK_SECONDS").empty()) soakSeconds = std::atoi(Env("IMS_HIL_SOAK_SECONDS").c_str());

		int out = 1;
		bool ok = true;
		for (int i = 1; i < argc; i++) {
			std::string v;
			bool hasValue = false;
			const char* a = argv[i];
			if (Option(a, "--ims-cm", v, hasValue) && hasValue) module = v;
			else if (Option(a, "--ims-serial", v, hasValue) && hasValue) serial = v;
			else if (Option(a, "--ims-nic", v, hasValue) && hasValue) nic = v;
			else if (Option(a, "--ims-port", v, hasValue) && hasValue) port = v;
			else if (Option(a, "--ims-ip", v, hasValue) && hasValue) deviceIp = v;
			else if (Option(a, "--ims-allow-writes", v, hasValue)) allowWrites = !hasValue || Truthy(v);
			else if (Option(a, "--ims-allow-output", v, hasValue)) allowOutput = !hasValue || Truthy(v);
			else if (Option(a, "--ims-interactive", v, hasValue)) interactive = !hasValue || Truthy(v);
			else if (Option(a, "--ims-soak", v, hasValue) && hasValue) soakSeconds = std::atoi(v.c_str());
			else if (std::strcmp(a, "--ims-help") == 0) { Usage(); ok = false; }
			else if (std::strncmp(a, "--ims-", 6) == 0) {
				std::cerr << "Unknown or incomplete option: " << a << "\n";
				Usage();
				ok = false;
			}
			else { argv[out++] = argv[i]; continue; }
		}
		argc = out;
		argv[argc] = nullptr;
		if (soakSeconds < 1) soakSeconds = 1;
		return ok;
	}

	void Config::Usage()
	{
		std::cerr <<
			"iMS hardware-in-the-loop tests\n"
			"  --ims-cm=MODULE        connection: CM_ETH (default), CM_USBSS, CM_SERIAL... [IMS_HIL_CM]\n"
			"                         Ethernet-only tests are skipped on other modules\n"
			"  --ims-serial=SN        system to test (default: first found)               [IMS_HIL_SERIAL]\n"
			"  --ims-nic=A.B.C.D      host interface to scan from (default: all)          [IMS_HIL_NIC]\n"
			"  --ims-port=PORT        port to scan on other modules, e.g. COM7 (default: all) [IMS_HIL_PORT]\n"
			"  --ims-ip=A.B.C.D       device address for wire tests (default: discovered) [IMS_HIL_IP]\n"
			"  --ims-allow-writes     allow tests that load volatile device memory        [IMS_HIL_ALLOW_WRITES=1]\n"
			"  --ims-allow-output     allow tests that change the RF output               [IMS_HIL_ALLOW_OUTPUT=1]\n"
			"  --ims-interactive      run tests that unplug the network cable             [IMS_HIL_INTERACTIVE=1]\n"
			"  --ims-soak=SECONDS     length of each soak test (default 10)               [IMS_HIL_SOAK_SECONDS]\n"
			"  --ims-help             this text\n"
			"GoogleTest options (--gtest_filter=..., --gtest_repeat=...) work as usual.\n";
	}

	void Config::Print() const
	{
		std::cout << "[ HIL      ] connection " << module
			<< ", system " << (serial.empty() ? "(first found)" : serial)
			<< ", interface " << (nic.empty() ? "(all)" : nic)
			<< ", port " << (port.empty() ? "(all)" : port)
			<< ", memory-write tests " << (allowWrites ? "ON" : "off")
			<< ", RF output tests " << (allowOutput ? "ON" : "off")
			<< ", interactive tests " << (interactive ? "ON" : "off")
			<< ", soak " << soakSeconds << " s\n";
	}

}
