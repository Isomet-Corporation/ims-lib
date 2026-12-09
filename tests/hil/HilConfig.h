// Settings for the hardware-in-the-loop tests, from the command line or environment variables.
#ifndef IMS_HIL_CONFIG_H__
#define IMS_HIL_CONFIG_H__

#include <string>

namespace iMS::hil {

	struct Config
	{
		// Connection module to scan and test over: CM_ETH (Ethernet, the default), CM_USBSS (CYUSB),
		// or another name from ConnectionList::Modules()
		std::string module{ "CM_ETH" };
		// Serial number of the system to test ("" = the first system found)
		std::string serial;
		// Host network interface address to scan from ("" = all interfaces)
		std::string nic;
		// Port to scan on a non-Ethernet module, such as COM7 for CM_SERIAL ("" = every port)
		std::string port;
		// Device IP address for the wire-level tests ("" = taken from the discovered system)
		std::string deviceIp;
		// Allow tests that write volatile device memory (image, compensation and tone buffer
		// downloads; lost at power-off, but they replace what the system had loaded)
		bool allowWrites{ false };
		// Allow tests that change the RF output (tones, amplifier, RF channel enables)
		bool allowOutput{ false };
		// Run tests that ask the operator to do something (unplug the network cable)
		bool interactive{ false };
		// How long each soak test runs
		int soakSeconds{ 10 };

		// Parse "--ims-..." options, removing them from argv; anything not given comes from the
		// environment (IMS_HIL_CM, IMS_HIL_SERIAL, IMS_HIL_NIC, IMS_HIL_PORT, IMS_HIL_IP, IMS_HIL_ALLOW_WRITES, IMS_HIL_ALLOW_OUTPUT,
		// IMS_HIL_INTERACTIVE, IMS_HIL_SOAK_SECONDS).  Returns false after printing usage if an
		// option is malformed or --ims-help was given.
		bool Parse(int& argc, char** argv);
		void Print() const;
		static void Usage();
	};

	Config& Settings();

}

#endif
