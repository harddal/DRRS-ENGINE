#include "ClothJobs.h"

#include <thread>
#include <emmintrin.h>   // _mm_pause (SSE2); _mm_getcsr / _mm_setcsr via xmmintrin

#include <PxPhysicsAPI.h>

// A persistent task object per helper slot. The dispatcher calls run() and
// then release() on a worker; release() is the helper's "done" signal, and
// the worker no longer touches the object after it.
class ClothJobs::Task : public physx::PxBaseTask
{
public:
	explicit Task(ClothJobs& owner) : m_owner(owner) {}

	void        run() override { m_owner.helperRun(); }
	const char* getName() const override { return "ClothJobs.step"; }
	// Not managed by a PxTaskManager: no reference counting.
	void        addReference() override {}
	void        removeReference() override {}
	int32_t     getReference() const override { return 1; }
	void        release() override { m_owner.helperDone(); }

private:
	ClothJobs& m_owner;
};

ClothJobs::ClothJobs() = default;
ClothJobs::~ClothJobs() = default;

void ClothJobs::work(bool helper)
{
	size_t done = 0;
	for (;;)
	{
		const size_t i = m_next.fetch_add(1, std::memory_order_relaxed);
		if (i >= m_count)
			break;
		(*m_fn)(i);
		++done;
	}
	if (helper && done)
		m_helperJobs.fetch_add(done, std::memory_order_relaxed);
}

void ClothJobs::helperRun()
{
	// The caller's denormal / rounding mode, so a cloth steps bit-identically
	// whichever thread takes it. Restored: the worker goes back to PhysX.
	const unsigned int saved = _mm_getcsr();
	_mm_setcsr(m_csr);
	work(true);
	_mm_setcsr(saved);
}

void ClothJobs::helperDone()
{
	m_released.fetch_add(1, std::memory_order_release);
}

int ClothJobs::run(physx::PxCpuDispatcher* dispatcher, size_t count, const std::function<void(size_t)>& fn, int maxHelpers)
{
	int helpers = 0;
	if (dispatcher && count >= 2 && maxHelpers > 0)
	{
		helpers = static_cast<int>(dispatcher->getWorkerCount());
		if (helpers > maxHelpers)
			helpers = maxHelpers;
		if (static_cast<size_t>(helpers) > count - 1)
			helpers = static_cast<int>(count - 1);
	}

	if (helpers <= 0)
	{
		for (size_t i = 0; i < count; ++i)
			fn(i);
		m_lastHelperJobs = 0;
		return 0;
	}

	m_fn    = &fn;
	m_count = count;
	m_csr   = _mm_getcsr();
	m_next.store(0, std::memory_order_relaxed);
	m_helperJobs.store(0, std::memory_order_relaxed);
	m_released.store(0, std::memory_order_relaxed);

	while (m_tasks.size() < static_cast<size_t>(helpers))
		m_tasks.emplace_back(new Task(*this));

	// submitTask's queue push is the release that publishes the stores above.
	for (int h = 0; h < helpers; ++h)
		dispatcher->submitTask(*m_tasks[static_cast<size_t>(h)]);

	work(false);

	// Join: every submitted task released. The workers were idle, so this is a
	// wake latency at most; spin briefly, then yield.
	int spins = 0;
	while (m_released.load(std::memory_order_acquire) < helpers)
	{
		if (++spins < 2000)
			_mm_pause();
		else
			std::this_thread::yield();
	}

	m_lastHelperJobs = m_helperJobs.load(std::memory_order_relaxed);
	m_fn = nullptr;
	return helpers;
}
