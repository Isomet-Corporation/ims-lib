/*-----------------------------------------------------------------------------
/ Title      : Connection Manager Implementation for ENET Connections
/ Project    : Isomet Modular Synthesiser System
/------------------------------------------------------------------------------
/ File       : $URL: http://nutmeg/svn/sw/trunk/09-Isomet/iMS_SDK/API/ConnectionManager/src/CM_ENET.cpp $
/ Author     : $Author: dave $
/ Company    : Isomet (UK) Ltd
/ Created    : 2015-04-09
/ Last update: $Date: 2025-01-17 18:00:31 +0000 (Fri, 17 Jan 2025) $
/ Platform   :
/ Standard   : C++11
/ Revision   : $Rev: 678 $
/------------------------------------------------------------------------------
/ Description:
/------------------------------------------------------------------------------
/ Copyright (c) 2015 Isomet (UK) Ltd. All Rights Reserved.
/------------------------------------------------------------------------------
/ Revisions  :
/ Date        Version  Author  Description
/ 2015-04-09  1.0      dc      Created
/
/----------------------------------------------------------------------------*/

#if defined(_WIN32) || defined(__QNXNTO__) || defined(__linux__)

#include <stdio.h>
#include <stdlib.h>
#include <vector>
#include <list>
#include <string>
#include <iostream>
#include <iomanip>
#include <atomic>

#ifdef WIN32
// Winsock interface
#include "winsock2.h"
#include "ws2tcpip.h"
#pragma comment(lib, "Ws2_32.lib")
#else
#define __EXT_UNIX_MISC /* For u_int type */
// Native BSD Sockets Interface
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/ioctl.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <unistd.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <sys/select.h>
#include <sys/poll.h>
#include <netinet/tcp.h>
#endif

#include "CM_ENET.h"
#include "IMSSystem.h"
#include "tftp_client.h"
#include "PrivateUtil.h"

#include <map>
#include <tuple>

#if defined _WIN32 && defined _DEBUG
#include "crtdbg.h"
#define DEBUG_NEW new( _NORMAL_BLOCK, __FILE__, __LINE__)
#define new DEBUG_NEW
#endif

namespace iMS {

#if !defined (WIN32)

#define SOCKET int
#define SOCKADDR struct sockaddr
#define SOCKADDR_IN struct sockaddr_in
#define IN_ADDR struct in_addr
#define TIMEVAL struct timeval
#define SD_BOTH 2
//#define INVALID_SOCKET -1

typedef struct _INTERFACE_INFO  {
	  unsigned int    iiFlags;
	  struct sockaddr iiAddress;
	  struct sockaddr iiBroadcastAddress;
	  struct sockaddr iiNetmask;
	} INTERFACE_INFO;

#endif

// iMSP controller firmware before 2.5.112 processes only one request frame per received TCP
// segment.  If several pipelined requests are coalesced into one segment, the surplus requests
// aren't processed until further traffic arrives, causing RX timeouts, so those devices need
// one request in flight at a time.  Later firmware and other models handle any number of frames
// per segment.
static bool ControllerNeedsSerialisation(const IMSController& ctlr)
{
	if (ctlr.Model() != "iMSP") return false;
	const FWVersion& v = ctlr.GetVersion();
	return std::make_tuple(v.major, v.minor, v.revision) < std::make_tuple(2, 5, 112);
}

static std::string logErrorString(int err = INT_MAX) {
	static char msgbuf[256];

	memset(msgbuf, '\0', 256 * sizeof(char));

#ifdef WIN32
	DWORD werr = err;
	if (err == INT_MAX) {
		werr = WSAGetLastError();
	}

	FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,   // flags
		NULL,                // lpsource
		werr,                 // message id
		MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),    // languageid
		msgbuf,              // output buffer
		sizeof(msgbuf),     // size of msgbuf, bytes
		NULL);               // va_list of arguments
	if (!*msgbuf) {
		sprintf(msgbuf, "%d", werr);  // provide error # if no string available
	}
#else
	if (err == INT_MAX) {
		err = errno;	
	}
	strncpy(msgbuf, strerror(err), sizeof(msgbuf) );
#endif
		return std::string(msgbuf);
	}


	class CM_ENET::MsgContext
	{
	public:
		static const int MaxPacketSize = 4 * (((IOReport::PAYLOAD_MAX_LENGTH + IOReport::OVERHEAD_MAX_LENGTH) / 4) + 1);
		static const int MaxBufferSize = 1024;

		SOCKET socket;
		std::vector<uint8_t> *Buffer;
#ifdef WIN32
		WSAOVERLAPPED OvLap;
		WSABUF DataBuf;
		DWORD BytesXfer;
		LONG bufLen;
#else
		unsigned int BytesXfer;
		unsigned long bufLen;
#endif
		MessageHandle handle;

		MsgContext();
		~MsgContext();
	};

	CM_ENET::MsgContext::MsgContext()
	{
#ifdef WIN32
		SecureZeroMemory((PVOID)&this->OvLap, sizeof(WSAOVERLAPPED));
		// Create an event handle and setup the overlapped structure.
		this->OvLap.hEvent = WSACreateEvent();
		if (this->OvLap.hEvent == NULL) {
			BOOST_LOG_SEV(lg::get(), sev::error) << "WSACreateEvent failed with error:: " << WSAGetLastError() << std::endl;
		}
#endif
		this->Buffer = new std::vector<uint8_t>(MsgContext::MaxPacketSize, 0);
		this->bufLen = MsgContext::MaxPacketSize;
		this->BytesXfer = 0;
	}

	CM_ENET::MsgContext::~MsgContext()
	{
#ifdef WIN32
		WSACloseEvent(this->OvLap.hEvent);
#endif
		delete this->Buffer;
	}

	// All private data and member functions contained within Impl class
	class CM_ENET::Impl
	{
	public:
		Impl();
		~Impl();

		const std::string Ident = "CM_ETH";
		ListBase<std::string> PortMask;

		struct InterfaceConnectionDetail
		{
			std::string serialNo;
			unsigned char MACAddress[6];
			std::string RemoteIPAddr;
			std::string HostIPAddr;
			// Highest message protocol version in the discovery reply's "PVER:" line; 1 if absent.
			//	A device advertising 2 or more delivers v2 interrupts inline on the message
			//	connection and serves that connection without the interrupt connect-back.
			int pverMax = 1;
		};

		std::list<InterfaceConnectionDetail>* intf_detail;

		// Declare some constants here; see definitions below
		static const int ANNOUNCE_DEST_PORT;
		static const int ANNOUNCE_SRC_PORT;
		static const int IMSMSG_PORT;
		static const int IMSINTR_PORT;
		static const int ANNOUNCE_WAIT;
		static const int MTU_SIZE;

		int discovery_timeout;

		std::vector<std::shared_ptr<IMSSystem>> ListConnectedDevices();

		//std::shared_ptr<CM_ENET::MsgContext> SocketArray[WSA_MAXIMUM_WAIT_EVENTS];
#ifdef WIN32
		WSAEVENT EventArray[WSA_MAXIMUM_WAIT_EVENTS];
		WSADATA wsaData;
#endif
		SOCKET msgSock, intrSock;

		SOCKADDR ConnectedServer;

		//std::deque<std::shared_ptr<CM_ENET::MsgContext>> m_rxBuf;
		//int m_rxbuf_size;
		//mutable std::mutex m_rxBufmutex;
		//std::condition_variable m_rxBufcond;

        FastTransfer* m_fti = nullptr;

		// Interrupt receiving thread
		std::thread interruptThread;
		std::shared_ptr<std::vector<uint8_t>> interruptData;

		std::string conn_string;

		// Whether each device found by a scan needs message serialisation, keyed by serial number
		std::map<std::string, bool> serialiseBySerial;

		// The current connection has no interrupt connect-back: interrupts are expected inline on
		//	the message connection (protocol v2)
		bool inlineInterrupts = false;

        void SetOwner(std::shared_ptr<IConnectionManager> mgr) {m_parent = mgr;}
	private:
		std::shared_ptr<IConnectionManager> m_parent;
	};

	const int CM_ENET::Impl::ANNOUNCE_DEST_PORT = 28242;
	const int CM_ENET::Impl::ANNOUNCE_SRC_PORT = 28243;
	const int CM_ENET::Impl::IMSMSG_PORT = 28244;
	const int CM_ENET::Impl::IMSINTR_PORT = 28245;

	// Allow 1sec for responses to arrive
	const int CM_ENET::Impl::ANNOUNCE_WAIT = 1000;

	// Max size of UDP response buffer
	const int CM_ENET::Impl::MTU_SIZE = 1560;

	CM_ENET::Impl::Impl() 
	{
		intf_detail = new std::list<InterfaceConnectionDetail>();
#ifdef WIN32
		int iResult;

		// Initialize Winsock
		iResult = WSAStartup(MAKEWORD(2, 2), &wsaData);
		if (iResult != 0) {
			BOOST_LOG_SEV(lg::get(), sev::error) << "WSAStartup failed: " << iResult << std::endl;
		}
#endif
		discovery_timeout = ANNOUNCE_WAIT;
	}

	CM_ENET::Impl::~Impl()
	{
		m_parent->Disconnect();

		delete intf_detail;
		intf_detail = nullptr;
#ifdef WIN32
		WSACleanup();
#endif
	}

	const std::string& CM_ENET::Ident() const
	{
		return pImpl->Ident;
	}

	std::vector<std::shared_ptr<IMSSystem>> CM_ENET::Impl::ListConnectedDevices()
	{
		SOCKET  AnnounceSocket;
		SOCKADDR_IN  AnnounceSrcAddr, AnnounceDestAddr;
		char mess[64], recvBuf[MTU_SIZE];
		SOCKADDR_IN recvAddr;
		socklen_t recvAddrLen;
		int numBytes, err;

		int nNumInterfaces = 0;

		INTERFACE_INFO InterfaceList[20];
#ifdef WIN32
		// Create a new socket to query interfaces with
		AnnounceSocket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);

		if (AnnounceSocket == INVALID_SOCKET) {
			BOOST_LOG_SEV(lg::get(), sev::error) << "announce: unable to create socket: " << WSAGetLastError() << std::endl;
			return std::vector<std::shared_ptr<IMSSystem>>();
		}

		unsigned long nBytesReturned;
		if (WSAIoctl(AnnounceSocket, SIO_GET_INTERFACE_LIST, 0, 0, &InterfaceList,
				sizeof(InterfaceList), &nBytesReturned, 0, 0) == SOCKET_ERROR) {

			BOOST_LOG_SEV(lg::get(), sev::error) << "announce: get interface list error: " << WSAGetLastError() << std::endl;
			//std::cout << "Failed calling WSAIoctl: error " << WSAGetLastError() << std::endl;
			return std::vector<std::shared_ptr<IMSSystem>>();
		}

		closesocket(AnnounceSocket);
		nNumInterfaces = nBytesReturned / sizeof(INTERFACE_INFO);
#else

		struct ifaddrs *ifaddr, *ifa;
		int n;
		if (getifaddrs(&ifaddr) == -1) {
			BOOST_LOG_SEV(lg::get(), sev::error) << "getifaddrs error: " << strerror(errno) << std::endl;
			return std::vector<std::shared_ptr<IMSSystem>>();
		}

		/* Walk through linked list, maintaining head pointer so we can free list later */
		for (ifa = ifaddr, n = 0; ifa != NULL; ifa = ifa->ifa_next, n++) {
			if (ifa->ifa_addr == NULL)
				continue;


			if (AF_INET == ifa->ifa_addr->sa_family)
			{
				memcpy(&InterfaceList[nNumInterfaces].iiAddress, ifa->ifa_addr, sizeof(struct sockaddr));
				memcpy(&InterfaceList[nNumInterfaces].iiBroadcastAddress, ifa->ifa_broadaddr, sizeof(struct sockaddr));
				memcpy(&InterfaceList[nNumInterfaces].iiNetmask, ifa->ifa_netmask, sizeof(struct sockaddr));
#if !defined(__QNXNTO__)
				InterfaceList[nNumInterfaces].iiFlags = ifa->ifa_flags;
#endif

				nNumInterfaces++;
			}
		}
		freeifaddrs(ifaddr);
#endif

		// The IPv4 family
		AnnounceSrcAddr.sin_family = AF_INET;
		// Port no.
		AnnounceSrcAddr.sin_port = htons(ANNOUNCE_SRC_PORT);
		//memset(AnnounceSrcAddr.sin_zero, '\0', sizeof(AnnounceSrcAddr.sin_zero));

		intf_detail->clear();

		for (int i = 0; i < nNumInterfaces; ++i) {
			if (!this->PortMask.empty())
			{
				// User supplied a mask list. Check if this interface is included
				bool match = false;
				for (std::list<std::string>::const_iterator it = this->PortMask.cbegin(); it != this->PortMask.cend(); ++it)
				{
					char InterfaceAddr[INET_ADDRSTRLEN];
					inet_ntop(AF_INET, (void *)&((struct sockaddr_in *)&InterfaceList[i].iiAddress)->sin_addr, InterfaceAddr, INET_ADDRSTRLEN);
                    InterfaceAddr[it->length()] = '\0'; // Compare equal lengths
					if (!strcmp(InterfaceAddr, it->c_str())) {
						match = true;
						break;
					}
				}
				if (!match) continue;
			}

#if !defined(__QNXNTO__)
			// Don't use interface if it is down, loopback or not broadcast capable
			if ((!(InterfaceList[i].iiFlags & IFF_UP)) ||
					(InterfaceList[i].iiFlags & IFF_LOOPBACK) ||
					(!(InterfaceList[i].iiFlags & IFF_BROADCAST)))
				continue;
#endif
			// Create a new socket to send "who is out there" message
			AnnounceSocket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			if (INVALID_SOCKET == AnnounceSocket) {
				BOOST_LOG_SEV(lg::get(), sev::error) << "announce socket error: " << logErrorString() << std::endl;
				return std::vector<std::shared_ptr<IMSSystem>>();
			}
			// Set socket to non-blocking
#ifdef WIN32
			u_long iMode = 1;
			ioctlsocket(AnnounceSocket, FIONBIO, &iMode);
#else
			fcntl(AnnounceSocket, F_SETFL, O_NONBLOCK);
#endif

				int on = 1;
				// Clean out any old fragments of socket connections hanging around
			if (setsockopt(AnnounceSocket, SOL_SOCKET, SO_REUSEADDR, (const char*)&on, sizeof(on)) == -1) {
				BOOST_LOG_SEV(lg::get(), sev::error) << "announce: setsockopt (SO_REUSEADDR) " << logErrorString() << std::endl;
					return std::vector<std::shared_ptr<IMSSystem>>();
			}
				// Enable Broadcast Transmission
			if (setsockopt(AnnounceSocket, SOL_SOCKET, SO_BROADCAST, (const char*)&on, sizeof(on)) == -1) {
				BOOST_LOG_SEV(lg::get(), sev::error) << "announce: setsockopt (SO_REUSEADDR) " << logErrorString() << std::endl;
					return std::vector<std::shared_ptr<IMSSystem>>();
			}

				// Copy source IP address
				sockaddr_in *pAddress;
				pAddress = (sockaddr_in *)& (InterfaceList[i].iiAddress);
				memcpy(&AnnounceSrcAddr.sin_addr, (const void *)&pAddress->sin_addr, sizeof(IN_ADDR));

				// Bind Broadcast Socket to Port
				if (bind(AnnounceSocket, (SOCKADDR *)&AnnounceSrcAddr, sizeof(AnnounceSrcAddr)) == SOCKET_ERROR) {
					continue;
				}

				// Get local subnet broadcast address
				memset(&AnnounceDestAddr, '\0', sizeof(struct sockaddr_in));
				AnnounceDestAddr.sin_family = AF_INET;
				AnnounceDestAddr.sin_port = htons(ANNOUNCE_DEST_PORT);
				pAddress = (sockaddr_in *)& (InterfaceList[i].iiBroadcastAddress);
				memcpy(&AnnounceDestAddr.sin_addr, (const void *)&pAddress->sin_addr, sizeof(IN_ADDR));

				memset(mess, '\0', sizeof(mess));
				strncpy(mess, "Discovery: Who is out there?\n", sizeof(mess));

			{
				char BroadcastAddr[INET_ADDRSTRLEN];
				inet_ntop(AF_INET, (void *)&AnnounceDestAddr.sin_addr, BroadcastAddr, INET_ADDRSTRLEN);
				BOOST_LOG_SEV(lg::get(), sev::info) << "Sending Discovery packet: " << BroadcastAddr << " port " << ANNOUNCE_SRC_PORT << std::endl;
			}
				// Send the discovery packet
				/*int TotalByteSent = */sendto(AnnounceSocket, mess, (int)strlen(mess), 0,
						(SOCKADDR *)&AnnounceDestAddr, sizeof(AnnounceDestAddr));

				// Wait for responses to arrive
				std::this_thread::sleep_for(std::chrono::milliseconds(discovery_timeout));

				do {
					recvAddrLen = sizeof(recvAddr);
					memset(&recvBuf, '\0', sizeof(recvBuf));
					if ((numBytes = recvfrom(AnnounceSocket, recvBuf, sizeof(recvBuf), 0, (SOCKADDR *)&recvAddr, &recvAddrLen)) == -1) {
#ifdef WIN32
						if (err = WSAGetLastError() != WSAEWOULDBLOCK) {
#else
							if (err = errno != EWOULDBLOCK) {
#endif
						BOOST_LOG_SEV(lg::get(), sev::error) << "announce: recvfrom error" << logErrorString(err) << std::endl;

								return std::vector<std::shared_ptr<IMSSystem>>();
							}
						}
						if (numBytes > 0) {
							char RemoteAddr[INET_ADDRSTRLEN], *eol, *rxPtr;
							InterfaceConnectionDetail detail;
							// Save some info from the sender side
							//getpeername(AnnounceSocket, (SOCKADDR *)&recvAddr, &recvAddrLen);
							inet_ntop(AF_INET, (void *)&recvAddr.sin_addr, RemoteAddr, INET_ADDRSTRLEN);
							detail.RemoteIPAddr = std::string(RemoteAddr);
							//std::cout << "Sending IP Address : " << szHwAddr << " and port# : " << htons(recvAddr.sin_port) << std::endl;
							rxPtr = recvBuf;
							while ((eol = strchr(rxPtr, '\n')) != NULL)
							{
								if (!strncmp(rxPtr, "SNO: ", 5))
								{
									// Get Serial Number
									*(eol - 1) = '\0';
									detail.serialNo = std::string(&rxPtr[5]);
								}
								else if (!strncmp(rxPtr, "MAC: ", 5))
								{
									// Get MAC Address
									for (int i = 0; i < 6; i++)
									{
										detail.MACAddress[i] = (unsigned char)strtoul(rxPtr + 5 + 3 * i, NULL, 16);
									}
								}
								else if (!strncmp(rxPtr, "ReqIP: ", 7))
								{
									// Get Requestor IP
									*(eol - 1) = '\0';
									detail.HostIPAddr = std::string(&rxPtr[7]);
								}
								else if (!strncmp(rxPtr, "PVER: ", 6))
								{
									// Highest message protocol version (devices from protocol v2 on)
									const unsigned long pver = strtoul(rxPtr + 6, NULL, 10);
									if (pver >= 1 && pver <= 255) detail.pverMax = static_cast<int>(pver);
								}
								rxPtr = eol + 1;
							}
					BOOST_LOG_SEV(lg::get(), sev::info) << "Response received from " << detail.serialNo << " at " << RemoteAddr
							<< " (protocol v" << detail.pverMax << " advertised)" << std::endl;
							intf_detail->push_back(detail);
						}
					} while (numBytes > 0);

					// Close socket
#ifdef WIN32
					closesocket(AnnounceSocket);
#else
					close(AnnounceSocket);
#endif
				}

		if (intf_detail->empty()) {
				BOOST_LOG_SEV(lg::get(), sev::info) << "announce: No valid responses received" << std::endl;
			}

		std::vector<std::shared_ptr<IMSSystem>> IMSList;
		for (std::list<InterfaceConnectionDetail>::iterator it = intf_detail->begin(); it != intf_detail->end(); ++it)
		{
			// Then open device and send a Magic Number query message
			m_parent->Connect(it->serialNo);

			std::string serial = it->serialNo + ":" + it->RemoteIPAddr;

			if (m_parent->Open())
			{
				// Found a suitable connection interface, let's query its contents.
				auto thisiMS = IMSSystem::Create (m_parent, serial);

				thisiMS->Initialise();

				// Now the controller is identified, record whether connections to it need serialising
				if (thisiMS->Ctlr().IsValid()) {
					serialiseBySerial[it->serialNo] = ControllerNeedsSerialisation(thisiMS->Ctlr());
				}

				if (thisiMS->Ctlr().IsValid() || thisiMS->Synth().IsValid()) {
					int count = 0;
					for (std::vector<std::shared_ptr<IMSSystem>>::const_iterator it2 = IMSList.cbegin(); it2 != IMSList.cend(); ++it2)
					{
						if ((*it2)->ConnPort() == serial) count++;
					}
					if (count > 0) {
						serial += std::string("-") += count;
					}
					IMSList.push_back(thisiMS);
				}
			}

			m_parent->Disconnect();
		}
		return IMSList;
	}

	// Default Constructor
	CM_ENET::CM_ENET() : pImpl(new CM_ENET::Impl())
	{
		sendTimeout = std::chrono::milliseconds(100);
		rxTimeout = std::chrono::milliseconds(500);
		autoFreeTimeout = std::chrono::milliseconds(10000);
        connSettings = nullptr;

        // Message serialisation is decided per device in Connect()
	}

	CM_ENET::~CM_ENET()
	{
		delete pImpl;
		pImpl = NULL;
	}

    std::shared_ptr<IConnectionManager> CM_ENET::Create() {
        auto instance = std::shared_ptr<CM_ENET>(new CM_ENET());
        instance->pImpl->SetOwner(instance);  // safe now
        return instance;
    }

	std::vector<std::shared_ptr<IMSSystem>> CM_ENET::Discover(const ListBase<std::string>& PortMask, std::shared_ptr<IConnectionSettings> settings)		
	{
//		std::cout << "CM_ENET::Discover()" << std::endl;
        connSettings = settings;
		pImpl->PortMask = PortMask;
		std::vector<std::shared_ptr<IMSSystem>> v = pImpl->ListConnectedDevices();
		return v;
	}

	void CM_ENET::Connect(const std::string& serial)
	{
		if (!DeviceIsOpen)
		{
			// If connecting without first scanning system, do a scan here to populate interface detail list
			if (pImpl->intf_detail->empty()) pImpl->ListConnectedDevices();

			// Serialise messages if this device needs it (see ControllerNeedsSerialisation).  A device
			// not yet identified by a scan (including during the scan's own connection) is serialised
			// to be safe.  An explicit SetMessageSerialisation() / serialise_messages setting wins.
			{
				const std::string serialNo = serial.substr(0, serial.find_first_of(":"));
				auto known = pImpl->serialiseBySerial.find(serialNo);
				const bool autoSerialise = (known == pImpl->serialiseBySerial.end()) ? true : known->second;
				const int setting = m_serialiseOverride.load();
				const bool serialise = (setting < 0) ? autoSerialise : (setting != 0);
				m_serialiseMessages.store(serialise);
				BOOST_LOG_SEV(lg::get(), sev::info) << "Message serialisation " << (serialise ? "on" : "off") << " for " << serialNo
					<< ((setting < 0) ? (known == pImpl->serialiseBySerial.end() ? " (device not yet identified)" : " (from controller model and firmware)") : " (set explicitly)");
			}

			// Just in case we've been passed a port connection (serial:ipaddr) instead of just a serial number
			const std::string serial_ = serial.substr(0, serial.find_first_of(":"));

			SOCKADDR_IN ServerAddr;
			memset((void *)&ServerAddr, '\0', sizeof(ServerAddr));
			// IPv4
			ServerAddr.sin_family = AF_INET;
			// Port no.
			ServerAddr.sin_port = htons(pImpl->IMSMSG_PORT);

			// The IP address, and the protocol version the device advertised when discovered
			int pverMax = 1;
			for (std::list<Impl::InterfaceConnectionDetail>::iterator it = pImpl->intf_detail->begin(); it != pImpl->intf_detail->end(); ++it)
			{
				if (it->serialNo == serial_)
				{
					inet_pton(AF_INET, it->RemoteIPAddr.c_str(), (void*)&ServerAddr.sin_addr);
					pverMax = it->pverMax;
				}
			}

			// Interrupts.  A v1 device delivers them on a second connection that it opens back to
			//	the host's port 28245 as soon as it accepts the message connection, so the host has
			//	to listen there (and a host firewall has to let the device in).  A device that
			//	advertises protocol v2 in its discovery reply delivers v2 interrupts inline on the
			//	message connection and doesn't need the connect-back, so when this host will use v2
			//	with it there is nothing to listen for.  (The device may still try to connect back,
			//	for older hosts; finding nothing listening is harmless to it.)
			pImpl->inlineInterrupts = (GetProtocolPreference() == ProtocolPreference::AUTO) && (pverMax >= ProtocolV2::Version);
			pImpl->intrSock = INVALID_SOCKET;
			if (pImpl->inlineInterrupts) {
				BOOST_LOG_SEV(lg::get(), sev::info) << "Device advertises protocol v" << pverMax
					<< ": interrupts expected on the message connection, no interrupt port opened" << std::endl;
			}

			auto closeSock = [](SOCKET s) {
				if (s == INVALID_SOCKET) return;
#ifdef WIN32
				closesocket(s);
#else
				close(s);
#endif
			};

			// Connect TCP Client to Server
			SOCKET InterruptSock = INVALID_SOCKET;
#ifdef WIN32
			pImpl->msgSock = WSASocket(AF_INET, SOCK_STREAM, IPPROTO_TCP, NULL, 0, WSA_FLAG_OVERLAPPED);
			if (!pImpl->inlineInterrupts) InterruptSock = WSASocket(AF_INET, SOCK_STREAM, IPPROTO_TCP, NULL, 0, 0);
#else
			pImpl->msgSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
			if (!pImpl->inlineInterrupts) InterruptSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
#endif
			if ((pImpl->msgSock == INVALID_SOCKET) || (!pImpl->inlineInterrupts && (InterruptSock == INVALID_SOCKET)))
			{
				BOOST_LOG_SEV(lg::get(), sev::error) << "client socket error: " << logErrorString() << std::endl;
				closeSock(pImpl->msgSock);
				closeSock(InterruptSock);
				// Exit
				return;
			}

			if (InterruptSock != INVALID_SOCKET)
			{
				SOCKADDR_IN InterruptAddr;
				memcpy(&InterruptAddr, (void *)&ServerAddr, sizeof(InterruptAddr));
				InterruptAddr.sin_port = htons(pImpl->IMSINTR_PORT);

				// Unlike the messaging socket, the interrupt socket it only a listener, so we can quite happily bind to any interface
				InterruptAddr.sin_addr.s_addr = INADDR_ANY;

				int on = 1;
				// Clean out any old fragments of socket connections hanging around
				if (setsockopt(InterruptSock, SOL_SOCKET, SO_REUSEADDR, (const char*)&on, sizeof(on)) == -1) {
					BOOST_LOG_SEV(lg::get(), sev::error) << "setsockopt (SO_REUSEADDR): " << logErrorString() << std::endl;
					closeSock(pImpl->msgSock);
					closeSock(InterruptSock);
					return;
				}

				// Bind interrupt socket
				int bindResult = bind(InterruptSock, (SOCKADDR *)&InterruptAddr, sizeof(InterruptAddr));
				if (INVALID_SOCKET == bindResult) {
					BOOST_LOG_SEV(lg::get(), sev::error) << "interrupt socket failed to bind: " << logErrorString() << std::endl;
					closeSock(pImpl->msgSock);
					closeSock(InterruptSock);
					return;
				}
			}

			//set the sockets to non-blocking mode
#ifdef WIN32
			u_long iMode = 1;
			int iResult = ioctlsocket(pImpl->msgSock, FIONBIO, &iMode);
			if (InterruptSock != INVALID_SOCKET) iResult |= ioctlsocket(InterruptSock, FIONBIO, &iMode);
			if (iResult != NO_ERROR)
			{
				BOOST_LOG_SEV(lg::get(), sev::error) << "ioctlsocket (FIONBIO) failed with error: " << iResult << std::endl;
				closeSock(pImpl->msgSock);
				closeSock(InterruptSock);
				return;
			}

			// Force the socket to send each message as it arrives in the buffer (disables Nagle algorithm: warning - this will impede network performance)
			{
				BOOL fNodelay = TRUE;
				setsockopt(pImpl->msgSock, IPPROTO_TCP, TCP_NODELAY, (const char FAR*)&fNodelay, sizeof(fNodelay));
			}

#else
			fcntl(pImpl->msgSock, F_SETFL, O_NONBLOCK);
			if (InterruptSock != INVALID_SOCKET) fcntl(InterruptSock, F_SETFL, O_NONBLOCK);
			// Force the socket to send each message as it arrives in the buffer (disables Nagle algorithm: warning - this will impede network performance)
			{
				int flag = 1;
				int result = setsockopt(pImpl->msgSock,            /* socket affected */
				                        IPPROTO_TCP,     /* set option at TCP level */
				                        TCP_NODELAY,     /* name of option */
				                        (void *) &flag,  /* the cast is historical cruft */
				                        sizeof(int));    /* length of option value */
				 if (result < 0) {
					BOOST_LOG_SEV(lg::get(), sev::error) << "setsockopt (TCP_NODELAY): " << strerror(errno) << std::endl;
					closeSock(pImpl->msgSock);
					closeSock(InterruptSock);
					 return;
				 }
			}
#endif

			// And start listening
			if (InterruptSock != INVALID_SOCKET) {
				int listenResult = listen(InterruptSock, SOMAXCONN);
				if (INVALID_SOCKET == listenResult) {
					BOOST_LOG_SEV(lg::get(), sev::error) << "interrupt socket failed to listen: " << listenResult << std::endl;
					closeSock(pImpl->msgSock);
					closeSock(InterruptSock);
					return;
				}
			}

			const long ConnectTimeoutSec = 4;
			TIMEVAL Timeout;
			Timeout.tv_sec = ConnectTimeoutSec;
			Timeout.tv_usec = 0;


			// Make a connection to the server with socket SendingSocket.
			int RetCode = connect(pImpl->msgSock, (SOCKADDR *)&ServerAddr, sizeof(ServerAddr));
			if (RetCode < 0)
			{
#ifdef WIN32
				int err = WSAGetLastError();
				if (err != WSAEWOULDBLOCK) {
#else
				int err = errno;
				if ((err != EWOULDBLOCK) && (err != EINPROGRESS)) {
#endif
					BOOST_LOG_SEV(lg::get(), sev::error) << "Client: connect() failed! " << logErrorString(err) << std::endl;
					// Close the socket
					closeSock(pImpl->msgSock);
					closeSock(InterruptSock);
					// Exit
					return;
				}
				else
				{
					fd_set Write, Err;
					FD_ZERO(&Write);
					FD_ZERO(&Err);
					FD_SET(pImpl->msgSock, &Write);
					FD_SET(pImpl->msgSock, &Err);

					// check if the socket is ready
					select(pImpl->msgSock+1, NULL, &Write, &Err, &Timeout);
					if (FD_ISSET(pImpl->msgSock, &Write))
					{
					}
					else {
						BOOST_LOG_SEV(lg::get(), sev::error) << "Client: connect() timed out! " << logErrorString() << std::endl;
						// Close the socket
						closeSock(pImpl->msgSock);
						closeSock(InterruptSock);
						// Exit
						return;
					}
				}
			}

			// Finally, a v1 device is expected to connect to our interrupt socket, but not all
			// firmware versions support this, so allow a timeout to continue
			if (InterruptSock != INVALID_SOCKET)
			{
				fd_set Read;
				FD_ZERO(&Read);
				FD_SET(InterruptSock, &Read);
				// select() may have updated Timeout to the time remaining (Linux), so reset it
				Timeout.tv_sec = ConnectTimeoutSec;
				Timeout.tv_usec = 0;
				select(InterruptSock+1, &Read, NULL, NULL, &Timeout);
				if (FD_ISSET(InterruptSock, &Read))
				{
					pImpl->intrSock = accept(InterruptSock, NULL, NULL);
#ifdef WIN32
					if (INVALID_SOCKET == pImpl->intrSock) {
#else
					if (static_cast<int>(pImpl->intrSock) < 0) {
#endif
						BOOST_LOG_SEV(lg::get(), sev::warning) << "Client: accept() failed! Continuing without interrupts " << logErrorString() << std::endl;
						pImpl->intrSock = INVALID_SOCKET;
					} else {
#ifdef __linux__
						// v1.8.5 (Linux)
						// intrSock does not inherit the flags of InterruptSock, unlike in BSD and Windows
						// https://stackoverflow.com/questions/8053294/is-sockets-accept-return-descriptor-blocking-or-non-blocking/8053432
						fcntl(pImpl->intrSock, F_SETFL, O_NONBLOCK);
#endif
					}
				}
				else {
					pImpl->intrSock = INVALID_SOCKET;
					BOOST_LOG_SEV(lg::get(), sev::warning) << "Client: device did not connect to the interrupt port within "
						<< ConnectTimeoutSec << " s (accept timed out). Continuing without interrupts" << std::endl;
				}
				// No longer need server socket
				closeSock(InterruptSock);
			}

			// Keep retransmitting for longer before the host's TCP gives the connection up.  The
			// default (Windows: about 19 s after the first unacknowledged segment, its last
			// retransmission at about 9.5 s) is too short for the device to recover from a cable
			// pull of a few seconds.  Requests still time out as usual meanwhile; only the
			// CONNECTION_LOST report for a connection that is really dead comes later.
			{
				constexpr unsigned int MaxRetransmitSec = 30;
#if defined(WIN32) && defined(TCP_MAXRT)
				DWORD maxrt = MaxRetransmitSec;
				if (setsockopt(pImpl->msgSock, IPPROTO_TCP, TCP_MAXRT, (const char*)&maxrt, sizeof(maxrt)) != 0)
					BOOST_LOG_SEV(lg::get(), sev::warning) << "setsockopt (TCP_MAXRT): " << logErrorString() << std::endl;
#elif defined(TCP_USER_TIMEOUT)
				unsigned int userTimeoutMs = MaxRetransmitSec * 1000;
				if (setsockopt(pImpl->msgSock, IPPROTO_TCP, TCP_USER_TIMEOUT, (const void*)&userTimeoutMs, sizeof(userTimeoutMs)) != 0)
					BOOST_LOG_SEV(lg::get(), sev::warning) << "setsockopt (TCP_USER_TIMEOUT): " << logErrorString() << std::endl;
#endif
			}

			DeviceIsOpen = true;
			m_connLost.store(false);
			m_status.store(_ConnectionStatus::UNKNOWN);
			pImpl->conn_string = serial;

			// Save the IP address of the connected server
			pImpl->ConnectedServer = *((SOCKADDR*)&ServerAddr);

			// Clear Message Lists
			m_msgRegistry.clear();
			while (!m_queue.empty()) m_queue.pop_front();
			//while (!pImpl->m_rxBuf.empty()) pImpl->m_rxBuf.pop_front();

            {
                std::lock_guard<std::mutex> lock(m_rxmutex);
                m_rxCharQueue.clear();
            }

			// Start Report Sending Thread
			senderThread = std::thread(&CM_ENET::MessageSender, this);

			// Start Response Receiver Thread
			receiverThread = std::thread(&CM_ENET::ResponseReceiver, this);

			// Start Response Parser Thread
			parserThread = std::thread(&CM_ENET::MessageListManager, this);

			// Start Memory Transferer Thread
			memoryTransferThread = std::thread(&CM_ENET::MemoryTransfer, this);

			// Start Interrupt receiving thread
			pImpl->interruptThread = std::thread(&CM_ENET::InterruptReceiver, this);

			BOOST_LOG_SEV(lg::get(), sev::info) << "iMS System " << serial << " connected." << std::endl;
		}
	}
	void CM_ENET::Disconnect()
	{
		if (DeviceIsOpen)
		{
			BOOST_LOG_SEV(lg::get(), sev::info) << "Disconnecting from iMS System " << pImpl->conn_string << " ..." << std::endl;
	
			// Disable Interrupts
			BOOST_LOG_SEV(lg::get(), sev::info) << "Disabling interrupts." << std::endl;
			HostReport *iorpt;
			iorpt = new HostReport(HostReport::Actions::CTRLR_INTREN, HostReport::Dir::WRITE, 0);
			iorpt->Payload<int>(0);
			ReportFields f = iorpt->Fields();
			f.len = sizeof(int);
			iorpt->Fields(f);
			this->SendMsg(*iorpt);
			delete iorpt;

			BOOST_LOG_SEV(lg::get(), sev::info) << "Waiting for pending messages in the send queue" << std::endl;
			bool msg_pending{ true };
			while (msg_pending)
			{
				std::unique_lock <std::mutex> txlck{ m_txmutex };
				msg_pending = !m_queue.empty(); // wait for all messages to be sent
				txlck.unlock();
			}

			// wait for all messages to have been processed
			BOOST_LOG_SEV(lg::get(), sev::info) << "Waiting for all messages to complete processing" << std::endl;
			bool msg_waiting{ false };
			do
			{
                m_msgRegistry.forEachMessage([&](const std::shared_ptr<Message>& msg) {
                    if (!msg->isComplete())
					{
						msg_waiting = true;
					}
                });
				if (msg_waiting)
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(25));
					msg_waiting = false;
				}
				else {
					break;
				}
			} while (1);

			// Stop Threads
			BOOST_LOG_SEV(lg::get(), sev::info) << "Stopping threads" << std::endl;
			DeviceIsOpen = false;  // must set this to cancel threads
            m_txcond.notify_all();
			senderThread.join();
			BOOST_LOG_SEV(lg::get(), sev::debug) << "sender thread joined" << std::endl;
			receiverThread.join();
			BOOST_LOG_SEV(lg::get(), sev::debug) << "receiver thread joined" << std::endl;
			parserThread.join();
			BOOST_LOG_SEV(lg::get(), sev::debug) << "parser thread joined" << std::endl;
			memoryTransferThread.join();  // TODO: need to abort in-flight transfers
			BOOST_LOG_SEV(lg::get(), sev::debug) << "memory transfer thread joined" << std::endl;
			pImpl->interruptThread.join();
			BOOST_LOG_SEV(lg::get(), sev::debug) << "interrupt thread joined" << std::endl;
			
			BOOST_LOG_SEV(lg::get(), sev::info) << "Closing sockets" << std::endl;
			//shutdown(pImpl->msgSock, SD_BOTH);
			//shutdown(pImpl->intrSock, SD_BOTH);

			// Close the interrupt connection abortively (RST rather than FIN) so the host keeps no
			// TIME_WAIT state for it.  The device opens this connection to our fixed port 28245, and
			// some firmware reuses the same source port and initial sequence number after a power
			// cycle; a SYN that matches a host TIME_WAIT entry is silently dropped, so the next
			// session would run without interrupts.
			if (pImpl->intrSock != INVALID_SOCKET) {
				struct linger lin;
				lin.l_onoff = 1;
				lin.l_linger = 0;
				if (setsockopt(pImpl->intrSock, SOL_SOCKET, SO_LINGER, (const char*)&lin, sizeof(lin)) != 0) {
					BOOST_LOG_SEV(lg::get(), sev::warning) << "Client: setsockopt (SO_LINGER) on interrupt socket failed: " << logErrorString() << std::endl;
				}
			}
#ifdef WIN32
			if (closesocket(pImpl->msgSock) != 0) {
				BOOST_LOG_SEV(lg::get(), sev::warning) << "Client: Cannot close \"SendingSocket\" socket.  Err: " <<  logErrorString() << std::endl;
			}
			if (pImpl->intrSock != INVALID_SOCKET) {
				if (closesocket(pImpl->intrSock) != 0) {
					BOOST_LOG_SEV(lg::get(), sev::warning) << "Client: Cannot close \"InterruptSocket\" socket.  Err: " <<  logErrorString() << std::endl;
				}
			}
#else
			if (close(pImpl->msgSock) != 0)
				BOOST_LOG_SEV(lg::get(), sev::warning) << "Client: Cannot close \"SendingSocket\" socket.  Err: " <<  logErrorString() << std::endl;
			if (pImpl->intrSock != INVALID_SOCKET) {
				if (close(pImpl->intrSock) != 0)
					BOOST_LOG_SEV(lg::get(), sev::warning) << "Client: Cannot close \"InterruptSocket\" socket.  Err: " <<  logErrorString() << std::endl;
			}
#endif
			BOOST_LOG_SEV(lg::get(), sev::info) << "Disconnected." << std::endl;
		}

	}

	void CM_ENET::SetTimeouts(int send_timeout_ms, int rx_timeout_ms, int free_timeout_ms, int discover_timeout_ms)
	{
		sendTimeout = std::chrono::milliseconds(send_timeout_ms);
		rxTimeout = std::chrono::milliseconds(rx_timeout_ms);
		autoFreeTimeout = std::chrono::milliseconds(free_timeout_ms);
		pImpl->discovery_timeout = discover_timeout_ms;
	}

	void CM_ENET::MessageSender()
	{
		while (DeviceIsOpen == true)
		{
            std::shared_ptr<Message> m;
            {
                std::unique_lock<std::mutex> lck{ m_txmutex };
                m_txcond.wait(lck, [&] {return !DeviceIsOpen || !m_queue.empty(); });

                // Allow thread to terminate or to process any notifications
                if (!DeviceIsOpen) break;

                m = m_queue.front();
                m_queue.pop_front();  // delete from queue
            }

            // Protocol v2: wait for room in the device's in-flight windows
            if (!AwaitSendWindow(m)) continue;

            //std::shared_ptr<CM_ENET::MsgContext> inContext = std::make_shared<CM_ENET::MsgContext>();
            //inContext->handle = m->getMessageHandle();
            
            std::shared_ptr<CM_ENET::MsgContext> outContext = std::make_shared<CM_ENET::MsgContext>();
            outContext->handle = m->getMessageHandle();
            // Get HostReport bytes and send to device
            *outContext->Buffer = m->SerialStream();

            int err;
            m->setStatus(Message::Status::UNSENT);
            std::chrono::time_point<std::chrono::high_resolution_clock> tm_start = std::chrono::high_resolution_clock::now();

#ifdef WIN32
            outContext->bufLen = (LONG)outContext->Buffer->size();
            outContext->DataBuf.buf = (CHAR *)&outContext->Buffer->at(0);
            outContext->DataBuf.len = outContext->bufLen;
            int ret = WSASend(pImpl->msgSock, &outContext->DataBuf, 1, NULL, 0, &outContext->OvLap, NULL);

            if ((ret == SOCKET_ERROR) && (WSA_IO_PENDING != (err = WSAGetLastError()))) {
                // Handle Error
                m->setStatus(Message::Status::SEND_ERROR);
            }

            while (m->getStatus() == Message::Status::UNSENT)
            {
                if ((std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::high_resolution_clock::now() - tm_start)) > sendTimeout)
                {
                    // Do something with timeout
                    m->setStatus(Message::Status::TIMEOUT_ON_SEND);
                    mMsgEvent.Trigger<int>(this, MessageEvents::TIMED_OUT_ON_SEND, m->getMessageHandle());  // Notify listeners
                }

                ret = WSAWaitForMultipleEvents(1, &outContext->OvLap.hEvent, TRUE, 10, FALSE);
                if (ret == WSA_WAIT_FAILED) {
                    //std::cout << "Wait Failed with error " << WSAGetLastError() << std::endl;
                    // Handle Error
                    m->setStatus(Message::Status::SEND_ERROR);
                }
                else if (ret == WSA_WAIT_EVENT_0) {
                    break;
                }
            } 

            DWORD Flags;
            ret = WSAGetOverlappedResult(pImpl->msgSock, &outContext->OvLap, &outContext->BytesXfer, FALSE, &Flags);
            if (ret == FALSE || outContext->BytesXfer == 0)
            {
                // Handle Error
                m->setStatus(Message::Status::SEND_ERROR);
            }

            if (outContext->BytesXfer != outContext->bufLen)
            {
                // Handle Error
                m->setStatus(Message::Status::SEND_ERROR);
            }


            if (m->getStatus() == Message::Status::UNSENT) {
                m->setStatus(Message::Status::SENT);
            }

#else
            outContext->bufLen = (unsigned long)outContext->Buffer->size();

            /*int ret = send(pImpl->msgSock, (const void *)&outContext->Buffer->at(0), outContext->bufLen, 0);
            err = errno;

            if (0 > ret) {
                if ((err != EWOULDBLOCK) && (err != EAGAIN)) {
                    // Handle Error
                    m->setStatus(Message::Status::SEND_ERROR);
                }
            } else {
                outContext->BytesXfer += ret;
            }*/

            int ret;
            while (m->getStatus() == Message::Status::UNSENT) {
                struct pollfd fds;
                fds.fd = pImpl->msgSock;
                fds.events = POLLOUT;

                if (-1 == (ret = poll(&fds, 1, sendTimeout.count())))
                {
                    BOOST_LOG_SEV(lg::get(), sev::error) << "Send Error (poll): " <<  logErrorString() << std::endl;
                    m->setStatus(Message::Status::SEND_ERROR);
                    break;
                }
                else if ( (!ret) ||
                        ((std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::high_resolution_clock::now() - tm_start)) > sendTimeout) )
                {
                    // Do something with timeout
                    m->setStatus(Message::Status::TIMEOUT_ON_SEND);
                    mMsgEvent.Trigger<int>(this, MessageEvents::TIMED_OUT_ON_SEND, m->getMessageHandle());  // Notify listeners
                    break;
                } else {
                    if ((fds.revents & (POLLERR | POLLHUP)) != 0)
                    {
                        m->setStatus(Message::Status::SEND_ERROR);
                        break;
                    }
                    else if ((fds.revents & POLLOUT) != 0) {
                        #ifndef MSG_EOR
                        #define MSG_EOR 0
                        #endif
                        // MSG_NOSIGNAL: a send on a connection the device has reset fails with EPIPE
                        // instead of raising SIGPIPE, which would end the application
                        #ifndef MSG_NOSIGNAL
                        #define MSG_NOSIGNAL 0
                        #endif
                        ret = send(pImpl->msgSock, (const void *)&outContext->Buffer->at(outContext->BytesXfer), (outContext->bufLen-outContext->BytesXfer), MSG_EOR | MSG_NOSIGNAL);
                        err = errno;

                        if (0 > ret) {
                            if ((err != EWOULDBLOCK) && (err != EAGAIN)) {
                                // Handle Error
                                BOOST_LOG_SEV(lg::get(), sev::error) << "Send Error (send): " << logErrorString() << std::endl;
                                m->setStatus(Message::Status::SEND_ERROR);
                                break;

                            }
                        }
                        else {
                            outContext->BytesXfer += ret;
                        }
                    }
                }

                if (outContext->BytesXfer >= outContext->bufLen) {
                    m->setStatus(Message::Status::SENT);
                }
            }
#endif
            // If serialisation is enabled, hold off the next request until this one completes
            AwaitCompletionIfSerialised(m);
		}
	}

	void CM_ENET::ResponseReceiver()
	{
		char szBuffer[CM_ENET::MsgContext::MaxPacketSize];
		fd_set Read;

		while (DeviceIsOpen == true)
		{
			// select() may update the timeout to the time remaining (Linux), so set it every time
			TIMEVAL Timeout;
			Timeout.tv_sec = 0;
			Timeout.tv_usec = 250000;
			FD_ZERO(&Read);
			FD_SET(pImpl->msgSock, &Read);
			select(pImpl->msgSock+1, &Read, NULL, NULL, &Timeout);
			if (FD_ISSET(pImpl->msgSock, &Read)) {
				// Receive any bytes present in socket
				int ret = recv(pImpl->msgSock, szBuffer, CM_ENET::MsgContext::MaxPacketSize, 0);
#ifdef WIN32
				int err = WSAGetLastError();
				const bool transient = (err == WSAEWOULDBLOCK) || (err == WSAEINTR);
#else
				int err = errno;
				const bool transient = (err == EWOULDBLOCK) || (err == EAGAIN) || (err == EINTR);
#endif
				if (ret == 0) {
					// The device closed the connection.  The socket now always selects as readable,
					// so stop reading: the application must disconnect and connect again.
					ReportConnectionLost("the device closed the connection");
					break;
				}
				else if (ret < 0) {
					if (transient) continue;
					// Reset by the device, or aborted by the host's TCP after too many retransmissions
					std::ostringstream why;
					why << "receive error " << logErrorString(err) << " (" << err << ")";
					ReportConnectionLost(why.str());
					break;
				}
				else {
                    {
                        std::scoped_lock<std::mutex> rxlck{ m_rxmutex };
                        m_rxCharQueue.insert(m_rxCharQueue.end(), szBuffer, szBuffer + ret);
                        // for (int i = 0; i < ret; i++)
                        // {
                        //     m_rxCharQueue.push_back(szBuffer[i]);
                        //     //std::cout << std::hex;
                        //     //std::cout << std::setfill('0') << std::setw(2) << static_cast<int>(szBuffer[i]) << " ";
                        // }
                    }
					// Signal Parser thread
					m_rxcond.notify_one();
				}
			}
		}
	}

	bool CM_ENET::MemoryDownload(boost::container::deque<uint8_t>& arr, uint32_t start_addr, int image_index, const std::array<uint8_t, 16>& uuid)
	{
		BOOST_LOG_SEV(lg::get(), sev::debug) << "CM_ENET::MemoryDownload addr = " << start_addr << " index = " << image_index << " size = " << arr.size() << std::endl;
		// Only proceed if idle
		if (FastTransferStatus.load() != _FastTransferStatus::IDLE) {
			mMsgEvent.Trigger<int>(this, MessageEvents::MEMORY_TRANSFER_NOT_IDLE, -1);
			BOOST_LOG_SEV(lg::get(), sev::error) << "Memory Transfer not idle" << std::endl;
			return false;
		}
		// Setup transfer
		int length = (int)arr.size();
		length = (((length - 1) / ENET_Policy::TRANSFER_UNIT) + 1) * ENET_Policy::TRANSFER_UNIT;
		arr.resize(length);  // Increase the buffer size to the transfer granularity
		{
            ENET_Policy policy(uuid);
			std::unique_lock<std::mutex> tfr_lck{ m_tfrmutex };
			pImpl->m_fti = new FastTransfer(arr, length, policy);
		}

		// Signal thread to do the grunt work
		FastTransferStatus.store(_FastTransferStatus::DOWNLOADING);
		m_tfrcond.notify_one();

		return true;
	}

	bool CM_ENET::MemoryUpload(boost::container::deque<uint8_t>& arr, uint32_t start_addr, int len, int image_index, const std::array<uint8_t, 16>& uuid)
	{
		BOOST_LOG_SEV(lg::get(), sev::debug) << "CM_ENET::MemoryUpload addr = " << start_addr << " index = " << image_index << " size = " << len << std::endl;
		// Only proceed if idle
		if (FastTransferStatus.load() != _FastTransferStatus::IDLE) {
			mMsgEvent.Trigger<int>(this, MessageEvents::MEMORY_TRANSFER_NOT_IDLE, -1);
			BOOST_LOG_SEV(lg::get(), sev::error) << "Memory Transfer not idle" << std::endl;
			return false;
		}

		{
            ENET_Policy policy(uuid);
			std::unique_lock<std::mutex> tfr_lck{ m_tfrmutex };
			pImpl->m_fti = new FastTransfer(arr, 0, policy);
		}

		// Signal thread to do the grunt work
		FastTransferStatus.store(_FastTransferStatus::UPLOADING);
		m_tfrcond.notify_one();

		return true;
	}


	void CM_ENET::MemoryTransfer()
	{
		while (DeviceIsOpen == true)
		{
			{
				std::unique_lock<std::mutex> lck{ m_tfrmutex };
				while (!m_tfrcond.wait_for(lck, std::chrono::milliseconds(100), [&] {return pImpl->m_fti != nullptr; }))
				{
					if (FastTransferStatus.load() != _FastTransferStatus::IDLE)
					{
						break;
					}
					// Timeout every 100ms to allow threads to terminate on disconnect
					if (DeviceIsOpen == false) break;
				}
				if (DeviceIsOpen == false)
				{
					// End thread
					lck.unlock();
					break;
				}

				BOOST_LOG_SEV(lg::get(), sev::trace) << "Initiating TFTP transfer" << std::endl;
				TFTPClient* client = nullptr;
				
				//int i = sizeof(struct sockaddr_in);
				try {
					client = new TFTPClient(&pImpl->ConnectedServer, TFTP_DEFAULT_PORT);
				} catch (ETFTPSocketCreate e)
				{
					//std::cout << "Unable to connect to iMS Image Server" << std::endl;
					BOOST_LOG_SEV(lg::get(), sev::error) << "Unable to create TFTP socket" << std::endl;
					mMsgEvent.Trigger<int>(this, MessageEvents::DEVICE_NOT_AVAILABLE, -1);
					delete client;
					continue;
				}

				if (FastTransferStatus.load() == _FastTransferStatus::DOWNLOADING) {
					if (!client->sendFile(pImpl->m_fti->m_data, UUIDToStr(pImpl->m_fti->m_policy.uuid).c_str()))
					{
						mMsgEvent.Trigger<int>(this, MessageEvents::MEMORY_TRANSFER_ERROR, -1);
					}
				}
				else if (FastTransferStatus.load() == _FastTransferStatus::UPLOADING) {
					if (!client->getFile(UUIDToStr(pImpl->m_fti->m_policy.uuid).c_str(), pImpl->m_fti->m_data))
					{
						mMsgEvent.Trigger<int>(this, MessageEvents::MEMORY_TRANSFER_ERROR, -1);
					}
				}
				delete client;

				int bytesTransferred = (int)pImpl->m_fti->m_data.size();
				delete pImpl->m_fti;
				pImpl->m_fti = nullptr;

				FastTransferStatus.store(_FastTransferStatus::IDLE);
				mMsgEvent.Trigger<int>(this, MessageEvents::MEMORY_TRANSFER_COMPLETE, bytesTransferred);
			}
		}
	}

	void CM_ENET::ProtocolNegotiated()
	{
		if (!DeviceIsOpen || !pImpl->inlineInterrupts) return;
		if (!ProtocolV2Active()) {
			BOOST_LOG_SEV(lg::get(), sev::warning) << "The device advertised protocol v2 when discovered but the connection is on v1. "
				"No interrupt port was opened, so interrupts from the device will not be received on this connection" << std::endl;
		}
		else if (!(NegotiatedProtocolInfo().features & ProtocolV2::FEATURE_INTR_INLINE)) {
			BOOST_LOG_SEV(lg::get(), sev::warning) << "The device doesn't advertise inline interrupts (INTR_INLINE). "
				"No interrupt port was opened, so interrupts from the device will not be received on this connection" << std::endl;
		}
	}

	void CM_ENET::InterruptReceiver()
	{
		// No interrupt connection (interrupts come inline on the message connection, or the device
		// didn't connect back): nothing to receive.  Without this check, select() on the invalid
		// socket fails immediately and the loop spins.
		if (pImpl->intrSock == INVALID_SOCKET) {
			BOOST_LOG_SEV(lg::get(), sev::debug) << "Interrupt receiver not started: no interrupt connection"
				<< (pImpl->inlineInterrupts ? " (interrupts inline)" : "") << std::endl;
			return;
		}

		bool errorLogged = false;
		while (DeviceIsOpen == true)
		{
			std::vector<uint8_t> interruptData(64, 0);

			TIMEVAL Timeout;
			Timeout.tv_sec = 0;
			Timeout.tv_usec = 250000;

			fd_set Read;
			FD_ZERO(&Read);
			FD_SET(pImpl->intrSock, &Read);
			int rc = select(pImpl->intrSock + 1, &Read, NULL, NULL, &Timeout);
			if (rc < 0) {
				// Error
#ifdef WIN32
				int err = WSAGetLastError();
#else
				int err = errno;
#endif
				if (!errorLogged) {
					BOOST_LOG_SEV(lg::get(), sev::error) << "Interrupt Select Error (recv): " << logErrorString(err) << std::endl;
					errorLogged = true;
				}
				// select() fails at once while the error lasts: don't spin
				std::this_thread::sleep_for(std::chrono::milliseconds(50));
			}
			else if (rc == 0) {
				// Timeout
			}
			else {

				if (FD_ISSET(pImpl->intrSock, &Read)) {
					// Receive any bytes present in socket
					int ret = recv(pImpl->intrSock, (char*)&interruptData[0], 64, 0);
#ifdef WIN32
					int err = WSAGetLastError();
					const bool transient = (err == WSAEWOULDBLOCK) || (err == WSAEINTR);
#else
					int err = errno;
					const bool transient = (err == EWOULDBLOCK) || (err == EAGAIN) || (err == EINTR);
#endif
					if ((ret == 0) || ((ret < 0) && !transient))
					{
						// Closed or reset: the socket now always selects as readable, so stop
						// reading it.  The message connection reports whether the link is lost.
						if (ret == 0) {
							BOOST_LOG_SEV(lg::get(), sev::warning) << "Interrupt connection closed by the device" << std::endl;
						} else {
							BOOST_LOG_SEV(lg::get(), sev::error) << "Interrupt Receive Error (recv): " << logErrorString(err) << " (" << err << ")" << std::endl;
						}
						break;
					}
					else if (ret > 0) {
						std::shared_ptr<Message> m = std::make_shared<Message>(HostReport());
						m->setStatus(Message::Status::INTERRUPT);
						interruptData.resize(ret);
						m->AddBuffer(interruptData);

						// Place in list for processing by receive thread
                        m_msgRegistry.addMessage(m->getMessageHandle(), m);

                        // Signal Parser thread
						m_rxcond.notify_one();

						errorLogged = false;
					}
				}
			}
		}
	}
}

#endif
