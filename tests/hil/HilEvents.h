// Waiting for library events in the HIL tests.  Uses only public headers.
#ifndef IMS_HIL_EVENTS_H__
#define IMS_HIL_EVENTS_H__

#include "IEventHandler.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <initializer_list>
#include <map>
#include <mutex>
#include <vector>

namespace iMS::hil {

	// Records every event delivered to it.  Several library events are raised twice for the same
	// occurrence (once with an int and once with a double parameter), so counts are kept per
	// overload: Count() is int / two-int / data events, DoubleCount() the double ones.
	class EventLog : public IEventHandler
	{
	public:
		void EventAction(void*, const int message, const int param) override { RecordInt(message, param); }
		void EventAction(void*, const int message, const int param, const int) override { RecordInt(message, param); }
		void EventAction(void*, const int message, const int param, const std::vector<std::uint8_t>) override { RecordInt(message, param); }
		void EventAction(void*, const int message, const double param) override
		{
			{
				std::scoped_lock l(m_mtx);
				m_doubles[message].push_back(param);
			}
			m_cv.notify_all();
		}

		int Count(int message) const
		{
			std::scoped_lock l(m_mtx);
			auto it = m_ints.find(message);
			return it == m_ints.end() ? 0 : static_cast<int>(it->second.size());
		}
		int DoubleCount(int message) const
		{
			std::scoped_lock l(m_mtx);
			auto it = m_doubles.find(message);
			return it == m_doubles.end() ? 0 : static_cast<int>(it->second.size());
		}
		std::vector<int> Ints(int message) const
		{
			std::scoped_lock l(m_mtx);
			auto it = m_ints.find(message);
			return it == m_ints.end() ? std::vector<int>() : it->second;
		}
		std::vector<double> Doubles(int message) const
		{
			std::scoped_lock l(m_mtx);
			auto it = m_doubles.find(message);
			return it == m_doubles.end() ? std::vector<double>() : it->second;
		}

		// Wait until the int-overload count of 'message' reaches n
		bool WaitFor(int message, int n, std::chrono::milliseconds timeout)
		{
			std::unique_lock l(m_mtx);
			return m_cv.wait_for(l, timeout, [&] { return m_ints[message].size() >= static_cast<std::size_t>(n); });
		}
		// Wait until the double-overload count of 'message' reaches n
		bool WaitForDouble(int message, int n, std::chrono::milliseconds timeout)
		{
			std::unique_lock l(m_mtx);
			return m_cv.wait_for(l, timeout, [&] { return m_doubles[message].size() >= static_cast<std::size_t>(n); });
		}
		// Wait until any of the messages has arrived (either overload); returns it, or -1
		int WaitForAny(std::initializer_list<int> messages, std::chrono::milliseconds timeout)
		{
			std::unique_lock l(m_mtx);
			int which = -1;
			m_cv.wait_for(l, timeout, [&] {
				for (int m : messages)
					if (!m_ints[m].empty() || !m_doubles[m].empty()) { which = m; return true; }
				return false;
			});
			return which;
		}
		void Clear()
		{
			std::scoped_lock l(m_mtx);
			m_ints.clear();
			m_doubles.clear();
		}

	private:
		void RecordInt(int message, int param)
		{
			{
				std::scoped_lock l(m_mtx);
				m_ints[message].push_back(param);
			}
			m_cv.notify_all();
		}

		mutable std::mutex m_mtx;
		std::condition_variable m_cv;
		std::map<int, std::vector<int>> m_ints;
		std::map<int, std::vector<double>> m_doubles;
	};

	// Subscribes an EventLog to every event 0..count-1 of a module for the scope's lifetime
	template <typename Module, typename Sub, typename Unsub>
	class Subscription
	{
	public:
		Subscription(Module& m, int count, EventLog& log, Sub sub, Unsub unsub)
			: m_module(m), m_count(count), m_log(log), m_unsub(unsub)
		{
			for (int e = 0; e < m_count; e++) (m_module.*sub)(e, &m_log);
		}
		~Subscription()
		{
			for (int e = 0; e < m_count; e++) (m_module.*m_unsub)(e, &m_log);
		}
	private:
		Module& m_module;
		int m_count;
		EventLog& m_log;
		Unsub m_unsub;
	};

	template <typename Module, typename Sub, typename Unsub>
	Subscription<Module, Sub, Unsub> Subscribe(Module& m, int count, EventLog& log, Sub sub, Unsub unsub)
	{
		return Subscription<Module, Sub, Unsub>(m, count, log, sub, unsub);
	}

}

#endif
