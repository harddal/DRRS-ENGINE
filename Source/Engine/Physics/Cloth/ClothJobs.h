#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace physx { class PxCpuDispatcher; }

// Fork-join over PhysX's CPU dispatcher, for the cloth tick.
//
// WHY PHYSX'S THREADS. ClothManager steps right after PhysicsManager's
// simulate() + fetchResults(true), which is synchronous: at that point the
// dispatcher's workers have nothing to do and are asleep on their wake event.
// Borrowing them costs no new threads and can't oversubscribe the machine
// beyond what physics.xml already asked for.
//
// WHAT RUNS IN PARALLEL. One job = one whole cloth's ClothInstance::step().
// No intra-cloth parallelism: a cloth's substeps are a Gauss-Seidel chain, and
// most scenes have several cloths. Everything touching PhysX, the entity
// world or the manager stays serial around the join (ClothManager::stepAll).
// A step only touches its own instance -- the one shared thing, a torn
// piece's damage mask, is only READ inside step() (carve); holes are painted
// into it on the main thread (shootHole / blastHole).
//
// SCHEDULING. The calling thread works too. Jobs are taken from one atomic
// index in the order given, so the caller sorts most-expensive-first and the
// biggest cloth starts immediately (longest-processing-time-first). A helper
// that wakes after the work is gone finds nothing and returns at once.
//
// DETERMINISM. Each worker runs with the caller's MXCSR (denormal / rounding
// mode), so a cloth steps bit-identically on any thread: threading can't
// change the simulation (tested: threads/engine_bit_identical).
//
// The join waits for EVERY submitted task to be released, even one that woke
// too late to find work, so no task is in flight between ticks (or at
// shutdown, when PhysicsManager releases the dispatcher).
class ClothJobs
{
public:
	ClothJobs();
	~ClothJobs();
	ClothJobs(const ClothJobs&) = delete;
	ClothJobs& operator=(const ClothJobs&) = delete;

	// Runs fn(i) once for every i in [0, count) and returns when all have
	// finished. Up to 'maxHelpers' dispatcher workers join the calling thread;
	// fewer than two jobs, no dispatcher, or no workers = plain serial loop.
	// Returns the number of helpers that were submitted (0 = ran serially).
	int run(physx::PxCpuDispatcher* dispatcher, size_t count, const std::function<void(size_t)>& fn, int maxHelpers);

	// Jobs the helpers (not the caller) ran in the last run(): 0 = the
	// workers never got there in time to matter.
	size_t lastHelperJobs() const { return m_lastHelperJobs; }

private:
	class Task;
	friend class Task;

	void work(bool helper);
	void helperRun();
	void helperDone();

	std::vector<std::unique_ptr<Task>> m_tasks;   // persistent: submitted by reference

	const std::function<void(size_t)>* m_fn = nullptr;
	size_t              m_count = 0;
	std::atomic<size_t> m_next{ 0 };
	std::atomic<int>    m_released{ 0 };
	std::atomic<size_t> m_helperJobs{ 0 };
	unsigned int        m_csr = 0;   // caller's MXCSR
	size_t              m_lastHelperJobs = 0;
};
