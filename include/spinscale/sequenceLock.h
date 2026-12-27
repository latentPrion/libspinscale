#ifndef SPINSCALE_SEQUENCE_LOCK_H
#define SPINSCALE_SEQUENCE_LOCK_H

#include <atomic>
#include <optional>

/**	EXPLANATION:
 * SequenceLock memory ordering (Boehm, "Can seqlocks get along with
 * programming language memory models?", MSPC 2012):
 *
 * - writeAcquire() increments with relaxed order and then issues a release
 *   fence. A release read-modify-write alone only orders accesses sequenced
 *   before it, so the writer's payload stores after writeAcquire() could
 *   otherwise become visible before the counter turns odd. The release fence
 *   keeps those stores after the odd counter.
 * - writeRelease() increments with release order, which keeps the payload
 *   stores before the even counter.
 * - readAcquire() loads with acquire order, which keeps the reader's payload
 *   loads after the first counter read.
 * - readRelease() issues an acquire fence before a relaxed load. An acquire
 *   load alone only orders accesses sequenced after it, so the reader's
 *   payload loads could otherwise move after the recheck and observe a later
 *   write. The acquire fence keeps those loads before the recheck.
 *
 * These orderings matter on weakly ordered CPUs such as aarch64. On x86 the
 * weaker orderings happen to be safe, which hides the bug.
 */

namespace sscl {

/**
 * @brief Sequence lock synchronization primitive
 *
 * A reader-writer synchronization primitive where writers increment the
 * sequence number (odd = writing in progress, even = stable) and readers
 * check the sequence number to detect concurrent modifications.
 */
class SequenceLock
{
public:
	SequenceLock()
	: sequenceNo(0)
	{}

	~SequenceLock() = default;

	// Non-copyable, non-movable (std::atomic is neither copyable nor movable)
	SequenceLock(const SequenceLock&) = delete;
	SequenceLock& operator=(const SequenceLock&) = delete;
	SequenceLock(SequenceLock&&) = delete;
	SequenceLock& operator=(SequenceLock&&) = delete;

	/* Atomically increments sequenceNo, making it odd (write in progress),
	 * then issues a release fence so the writer's following payload stores
	 * cannot become visible before the odd counter.
	 */
	void writeAcquire()
	{
		sequenceNo.fetch_add(1, std::memory_order_relaxed);
		std::atomic_thread_fence(std::memory_order_release);
	}

	/* Atomically increments sequenceNo and issues a release barrier.
	 * Makes the sequence number even again, indicating write is complete.
	 */
	void writeRelease()
		{ sequenceNo.fetch_add(1, std::memory_order_release); }

	/* Issues an acquire barrier and checks if the sequence number is even
	 * (stable state). If odd (writer active), returns nullopt. Otherwise
	 * returns the sequence number.
	 *
	 * @return std::nullopt if writer is active, otherwise the sequence number
	 */
	std::optional<size_t> readAcquire()
	{
		size_t seq = sequenceNo.load(std::memory_order_acquire);
		if (seq & 1) {
			return std::nullopt;
		}
		return seq;
	}

	/* Issues an acquire fence, so the reader's preceding payload loads cannot
	 * move after the recheck, then checks if the sequence number still matches
	 * the value from readAcquire().
	 *
	 * @param originalSequenceNo The sequence number obtained from readAcquire()
	 * @return true if read was consistent, false if writer modified during read
	 */
	bool readRelease(size_t originalSequenceNo)
	{
		std::atomic_thread_fence(std::memory_order_acquire);
		size_t seq = sequenceNo.load(std::memory_order_relaxed);
		return seq == originalSequenceNo;
	}

private:
	std::atomic<size_t> sequenceNo;
};

} // namespace sscl

#endif // SPINSCALE_SEQUENCE_LOCK_H
