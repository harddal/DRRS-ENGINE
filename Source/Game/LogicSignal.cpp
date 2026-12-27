#include "LogicSignal.h"

namespace
{
	const LogicSignal* s_current = nullptr;
	bool               s_trace   = false;
}

namespace LogicSignals
{
	const LogicSignal* current() { return s_current; }

	Scope::Scope(const LogicSignal& signal) : m_previous(s_current) { s_current = &signal; }
	Scope::~Scope() { s_current = m_previous; }

	void setTrace(bool on) { s_trace = on; }
	bool trace() { return s_trace; }
}
