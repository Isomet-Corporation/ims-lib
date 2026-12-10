/*-----------------------------------------------------------------------------
/ Title      : Connection Manager Header - Common Interface
/ Project    : Isomet Modular Synthesiser System
/------------------------------------------------------------------------------
/ File       : $URL: http://nutmeg/svn/sw/trunk/09-Isomet/iMS_SDK/API/ConnectionManager/h/CM_Common.h $
/ Author     : $Author: dave $
/ Company    : Isomet (UK) Ltd
/ Created    : 2015-04-09
/ Last update: $Date: 2021-09-13 10:43:17 +0100 (Mon, 13 Sep 2021) $
/ Platform   :
/ Standard   : C++11
/ Revision   : $Rev: 501 $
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

#ifndef IMS_CM_COMMON_H__
#define IMS_CM_COMMON_H__

#include "IConnectionManager.h"
#include "MessageRegistry.h"
#include "ProtocolV2.h"
#include "PrivateUtil.h"  // for logging

#include <list>
#include <map>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <memory>
#include <deque>
#include <queue>
#include <array>
#include <variant>

using HRClock = std::chrono::high_resolution_clock;
using us = std::chrono::microseconds;

namespace iMS {

	enum class _FastTransferStatus {
		IDLE,
		DOWNLOADING,
		UPLOADING
	};

    enum class _ConnectionStatus {
        UNKNOWN,
        ALIVE,
        LOST
    };
        
    // This is another ABC that inherits its interface and adds some data and member functions
	//	that are common to all CM types
	class CM_Common : public IConnectionManager
	{
	public:
		CM_Common();

		void MessageEventSubscribe(const int message, IEventHandler* handler);
		void MessageEventUnsubscribe(const int message, const IEventHandler* handler);
		bool MemoryDownload(boost::container::deque<std::uint8_t>& arr, std::uint32_t start_addr, int image_index, const std::array<std::uint8_t, 16>& uuid);
		bool MemoryUpload(boost::container::deque<std::uint8_t>& arr, std::uint32_t start_addr, int len, int image_index, const std::array<std::uint8_t, 16>& uuid);
        void MemoryTransfer();
		int MemoryProgress();

		// Send an I/O Report
		virtual MessageHandle SendMsg(HostReport const& Rpt);
		virtual DeviceReport SendMsgBlocking(HostReport const& Rpt);

		const DeviceReport Response(const MessageHandle) const;
		const bool& Open() const;

		void SetMessageSerialisation(bool enable);

		void SetProtocolPreference(ProtocolPreference pref);
		void NegotiateProtocol();

		// Protocol chosen for the current connection, and the device's protocol info block when it
		//	is v2 (default-constructed, valid == false, on v1).  For tests and diagnostics.
		bool ProtocolV2Active() const { return m_protoV2.load(); }
		ProtocolV2::ProtocolInfo NegotiatedProtocolInfo() const;

		// True once the transport has found the current connection closed or reset by the device or
		//	the network.  Open() stays true until Disconnect(), which the application must still call.
		bool ConnectionLost() const { return m_connLost.load(); }

	protected:
		// Called by a transport's receive thread when the connection is gone.  Logs it and raises
		//	MessageEvents::CONNECTION_LOST, once per connection.
		void ReportConnectionLost(const std::string& why);
		std::atomic<bool> m_connLost{ false };

		// Protocol v2 needs responses to arrive in the shared receive stream (m_rxCharQueue), as
		//	they do for every connection type.  A connection type that can't carry v2 returns false.
		virtual bool SupportsProtocolV2() const { return true; }
		// Switch the current connection to protocol v2 with the device's advertised limits
		void EnableProtocolV2(const ProtocolV2::ProtocolInfo& info);
		ProtocolPreference GetProtocolPreference() const { return static_cast<ProtocolPreference>(m_protocolPref.load()); }
		// Called at the end of every NegotiateProtocol(), whatever it chose (see ProtocolV2Active())
		virtual void ProtocolNegotiated() {}

		// Message serialisation (one request in flight at a time).  Off by default; connection
		//	types that need it enable it (CM_ETH decides per device on Connect) and call
		//	AwaitCompletionIfSerialised() from their MessageSender after each transmission.
		std::atomic<bool> m_serialiseMessages{ false };
		// Explicit setting from SetMessageSerialisation(): -1 = none (use the connection type's
		//	automatic choice), 0 = off, 1 = on.  Takes precedence over the automatic choice.
		std::atomic<int> m_serialiseOverride{ -1 };
		void AwaitCompletionIfSerialised(const std::shared_ptr<Message>& m);
		// Protocol v2: called by each MessageSender before it transmits m.  Blocks until m fits
		//	within the device's MAX_INFLIGHT window and, for a synthesiser-target request, its
		//	RELAY_MAX_INFLIGHT window.  Returns false if m was put back in the queue because a
		//	request answered BUSY is due to be resent first: the sender then takes the next one.
		bool AwaitSendWindow(const std::shared_ptr<Message>& m);

        struct DefaultPolicy {
            DefaultPolicy(uint32_t _addr, int _index) : addr(_addr), index(_index) {}

            static constexpr int DL_TRANSFER_SIZE = 64;
            static constexpr int UL_TRANSFER_SIZE = 64;
            static constexpr int TRANSFER_UNIT    = 64;
            static constexpr long DMA_MAX_TRANSACTION_SIZE = 1024;

            // Optional extra fields
            uint32_t addr = 0;
            int index = 0;
        };
        // Declare a class that stores information pertaining to the status of any fast memory transfers
		template <typename Policy = DefaultPolicy> 
        class FastTransfer {
        public:
            FastTransfer(boost::container::deque<uint8_t>& data, int len,
                        const Policy& policy = Policy{})
                : m_data(data), m_len(len), m_policy(policy),
                m_transCount(((m_len - 1) / Policy::TRANSFER_UNIT) + 1) 
            {
                m_data_it = m_data.cbegin();
                m_currentTrans = 0;
                startNextTransaction();
            }

            void startNextTransaction() {
                if (m_currentTrans < m_transCount) {
                    m_currentTrans++;
                    m_transBytesRemaining = (m_currentTrans == m_transCount)
                        ? (m_len - ((m_currentTrans - 1) * Policy::TRANSFER_UNIT))
                        : Policy::TRANSFER_UNIT;
                }
            }

            // Common members
            boost::container::deque<uint8_t>& m_data;
            const int m_len;
            typename boost::container::deque<uint8_t>::const_iterator m_data_it;

            const unsigned int m_transCount;
            unsigned int m_currentTrans;
            unsigned int m_transBytesRemaining;

            Policy m_policy;  // holds addr, index, uuid, etc.
        };

		MessageEventTrigger mMsgEvent;

		bool DeviceIsOpen{ false };
		// Clears DeviceIsOpen and wakes the sender and memory-transfer threads so they exit.  Takes
		//	m_txmutex, so the sender can't miss the change between checking DeviceIsOpen and going
		//	to sleep (which would leave it, and Disconnect's join, stuck).  The memory-transfer
		//	thread rechecks DeviceIsOpen every 100 ms instead: it holds m_tfrmutex for a whole
		//	transfer, which Disconnect mustn't wait for.
		void StopThreads();

		// Message Sending Thread
		std::chrono::milliseconds sendTimeout;
		std::thread senderThread;
		std::deque<std::shared_ptr<Message>> m_queue;
		mutable std::mutex m_txmutex;
		std::condition_variable m_txcond;
		virtual void MessageSender() = 0;

		// Message Receiving Thread
		std::thread receiverThread;
		std::deque<char> m_rxCharQueue;
		mutable std::mutex m_rxmutex;
		std::condition_variable m_rxcond;
		// Received data from a transport that carries each device frame in its own transfer (CYUSB),
		//	one entry per transfer, under m_rxmutex.  The ends of the transfers are used to
		//	resynchronise the v1 receive stream (EndOfTransfer).  Add with PushRxTransfer; a
		//	connection type that uses it clears it in Connect, before starting its threads.
		std::deque<std::vector<std::uint8_t>> m_rxTransfers;
		void PushRxTransfer(const std::uint8_t* data, std::size_t n);
		virtual void ResponseReceiver() = 0;

		// Message List Manager Thread
		std::thread parserThread;
		std::chrono::milliseconds rxTimeout;
		std::chrono::milliseconds autoFreeTimeout;
        MessageRegistry<MessageHandle, Message> m_msgRegistry;
		virtual void MessageListManager();

		// Memory Transfer Thread
        std::atomic<_FastTransferStatus> FastTransferStatus{ _FastTransferStatus::IDLE };
		FastTransfer<DefaultPolicy> *fti = nullptr;
		std::thread memoryTransferThread;
		mutable std::mutex m_tfrmutex;
		std::condition_variable m_tfrcond;

        std::atomic<_ConnectionStatus> m_status {_ConnectionStatus::UNKNOWN};

        std::shared_ptr<IConnectionSettings> connSettings;

    private:
    	template <typename T, typename T2 = int>
        struct triggerEvents
        {
            MessageEvents::Events e;
            T p;
            T2 p2;
            int count;
            triggerEvents(MessageEvents::Events e, T p) : e(e), p(p), p2(0), count(1) {};
            triggerEvents(MessageEvents::Events e, T p, T2 p2) : e(e), p(p), p2(p2), count(2) {};
        };

        void LogAndNotify(
            sev::severity_level level,
            const std::shared_ptr<Message>& msg,
            const std::string& prefix,
            bool trace = true,
            bool notify = true);

        template<typename P>
        void LogNotifyEvent(
            sev::severity_level level,
            const std::shared_ptr<Message>& msg,
            const std::string& prefix,
            MessageEvents::Events evType,
            const P& param);

        struct PendingEvent {
            MessageEvents::Events type;  // which event

            std::variant<
                int,
                std::pair<int, int>,
                std::pair<int, std::vector<std::uint8_t>>
            > payload;           // what data to send
        };

        template <typename P>
        void PushEvent(MessageEvents::Events e, const P& payload);
        void PushInterruptEvent(int p, const std::vector<uint8_t>& data);

		std::deque<std::uint8_t> m_glblRx;            
		// Record any trigger events that occur during processing 
		std::vector<triggerEvents<int>> m_Events;
		std::vector<triggerEvents<int, std::vector<std::uint8_t>>> m_Vevents;
        std::vector<PendingEvent> m_PendingEvents;

        // Response matching for connections that deliver one shared byte stream (m_glblRx).
        //  Complete frames are extracted from the stream and routed to the oldest outstanding
        //  message whose request they match (see RouteFrame).
        bool ExtractFrame(std::vector<std::uint8_t>& frame, bool& crcOk);
        void RouteFrame(const std::vector<std::uint8_t>& frame, bool crcOk);
        static bool ResponseMatches(const ReportFields& req, const std::vector<std::uint8_t>& frame);
        void MarkResponseLost(const std::shared_ptr<Message>& m);
        void ProcessRxStream();
        // A transfer from m_rxTransfers has been processed: on v1, bytes still buffered are the start
        //  of a frame that can't be completed, and are discarded
        void EndOfTransfer();
        std::vector<std::shared_ptr<Message>> OutstandingMessages();

        // Messages that timed out but whose response may still arrive.  They stay first in line
        //  so that a late response is absorbed by its own message instead of the next one.
        std::map<MessageHandle, std::shared_ptr<Message>> m_lateWaiting;
        // How long a timed-out message waits for a late response before it gives up its place
        const std::chrono::milliseconds lateResponseTimeout{ 5000 };
        // How many outstanding messages to search for a match when a response doesn't match the oldest
        static constexpr std::size_t MatchLookahead = 16;
        // Most outstanding messages examined to fill both targets' lookahead
        static constexpr std::size_t MaxMatchSearch = 1024;
        HRClock::time_point m_lastRxTime{ HRClock::now() };
        // Every message with a lower handle is complete (or an interrupt), so the search for
        //  outstanding messages can start here rather than at the start of the registry
        MessageHandle m_rxCursor{ 0 };

        // --- Protocol v2 (09-26-015-SPEC-001) ---
        // AUTO: use protocol v2 where the device advertises it (09-26-015-SPEC-001 section 7.1)
        std::atomic<int> m_protocolPref{ static_cast<int>(ProtocolPreference::AUTO) };
        std::atomic<bool> m_protoV2{ false };
        // Written before m_protoV2 is set, read only while it is set
        ProtocolV2::ProtocolInfo m_protoInfo;
        // Largest COBS-encoded frame accepted from the device (bytes between SOF and delimiter)
        std::size_t m_v2MaxEncoded{ 0 };
        // Parser thread: discarding the rest of an oversized v2 frame, up to its closing delimiter
        bool m_v2Skipping{ false };
        // MAX_INFLIGHT and RELAY_MAX_INFLIGHT advertised by the device (sender thread reads them)
        std::atomic<int> m_v2Window{ 0 };
        std::atomic<int> m_v2RelayWindow{ 0 };
        // How long to wait for m's response before it times out
        std::chrono::milliseconds ResponseTimeout(const Message& m) const;

        // Sequence numbers in use: outstanding, or waiting for a late response.  SendMsg allocates
        //  under m_txmutex; the parser thread looks up and releases.
        mutable std::mutex m_seqmutex;
        std::map<std::uint16_t, std::shared_ptr<Message>> m_seqMap;
        std::uint16_t m_nextSeq{ 0 };
        bool AllocateSeq(const std::shared_ptr<Message>& m, std::uint16_t& seq);
        std::shared_ptr<Message> FindSeq(std::uint16_t seq);
        void ReleaseSeq(std::uint16_t seq);
        void ReleaseCompletedSeqs();

        // Requests in flight, for the MAX_INFLIGHT / RELAY_MAX_INFLIGHT windows (sender thread)
        std::mutex m_inflightmutex;
        std::deque<std::shared_ptr<Message>> m_inflight;

        // Requests answered BUSY, waiting to be resent (guarded by m_txmutex).  A request keeps its
        //  place in m_inflight while it waits, and is resent from the front of m_queue, so later
        //  requests don't overtake it.
        struct BusyRetry {
            std::shared_ptr<Message> msg;
            HRClock::time_point due;
        };
        std::vector<BusyRetry> m_busyRetries;
        // When each message waiting or resent after BUSY was first answered BUSY
        std::map<MessageHandle, HRClock::time_point> m_busySince;
        // Resent requests at the front of m_queue, not yet taken by the sender
        std::size_t m_retriesQueued{ 0 };
        bool ScheduleBusyRetry(const std::shared_ptr<Message>& m, std::uint16_t seq);
        void ServiceBusyRetries();

        int m_lastIntrSeq{ -1 };
        void ResetProtocolState();
        void ProcessRxStreamV2();
        // wire: the received frame as it appeared on the link, with delimiters (for trace logging)
        void RouteFrameV2(const ProtocolV2::Header& hdr, const std::vector<std::uint8_t>& payload,
            const std::vector<std::uint8_t>& wire);
        ProtocolV2::ProtocolInfo ReadProtocolInfo(HostReport::Actions action, bool& answered);
        void ChooseProtocol();

        void HandleMessage(const std::shared_ptr<Message>& m);
        void HandleResponseDone(std::shared_ptr<Message> m);
        bool HandleUnexpectedChar(std::shared_ptr<Message> m, char c);
        void HandleTimeoutsAndCleanup();
        void TriggerPendingEvents();
	};


}
#endif
