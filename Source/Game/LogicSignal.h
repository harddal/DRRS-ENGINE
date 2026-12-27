#pragma once

#include <string>

// ---------------------------------------------------------------------------
// What a logic signal says. Sent with logic::send() / logic::sendTo(), or as a
// plain signal (empty message, value 1) by game::activateLogicEvent(), trigger
// zones, trigger brushes and breaking constraints.
//
// onLogicEvent(int) only takes the entity id, so the details come from getters
// that are valid only DURING the call (AngelScript, logic namespace):
//
//     string logic::message()    ""  for a plain signal
//     float  logic::value()      1   for a plain signal
//     int    logic::sender()     -1  if nothing in particular sent it
//
// Outside a call they return "" / 0 / -1. A C++ behaviour can read
// LogicSignals::current() from onLogicSignal() in the same way.
//
// An entity that passes a signal on passes these three on unchanged, so
// sender() is where the signal started and not the last relay.
// ---------------------------------------------------------------------------
struct LogicSignal
{
	std::string message;
	float       value  = 1.0f;
	int         sender = -1;

	// While waiting to be delivered: the one entity it is for, or -1 for
	// everything in the sender's receiver list.
	int         target = -1;
};

namespace LogicSignals
{
	// The signal being delivered right now, or null.
	const LogicSignal* current();

	// Makes a signal the current one for as long as a handler runs, then puts
	// back whichever was current before it.
	class Scope
	{
	public:
		explicit Scope(const LogicSignal& signal);
		~Scope();

		Scope(const Scope&) = delete;
		Scope& operator=(const Scope&) = delete;

	private:
		const LogicSignal* m_previous;
	};

	// Log every delivery (console: logic_trace).
	void setTrace(bool on);
	bool trace();
}
