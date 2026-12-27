#include <gtest/gtest.h>

#include <spinscale/sequenceLock.h>

#include <atomic>
#include <cstdint>
#include <optional>
#include <thread>
#include <vector>

namespace {

constexpr size_t stressPayloadWords = 64;
constexpr uint64_t stressWriterIterations = 20000000;
constexpr int stressReaderCount = 3;
constexpr int stressRoundCount = 3;

struct StressFrame
{
	sscl::SequenceLock lock;
	uint64_t generationBefore = 0;
	uint64_t payload[stressPayloadWords] = {};
	uint64_t generationAfter = 0;
};

struct ReaderStats
{
	uint64_t validatedReads = 0;
	uint64_t inconsistentReads = 0;
};

/* A validated read is inconsistent if the payload mixes generations or
 * disagrees with either generation copy.
 */
bool validatedReadIsInconsistent(
	const uint64_t *payloadCopy, uint64_t generationBeforeCopy,
	uint64_t generationAfterCopy)
{
	for (size_t wordIndex = 1; wordIndex < stressPayloadWords; ++wordIndex)
	{
		if (payloadCopy[wordIndex] != payloadCopy[0]) { return true; }
	}
	return payloadCopy[0] != generationBeforeCopy
		|| payloadCopy[stressPayloadWords - 1] != generationAfterCopy;
}

void runStressWriter(StressFrame &frame, std::atomic<bool> &writerDone)
{
	for (uint64_t generation = 1; generation <= stressWriterIterations;
		++generation)
	{
		frame.lock.writeAcquire();
		frame.generationBefore = generation;
		for (size_t wordIndex = 0; wordIndex < stressPayloadWords; ++wordIndex)
		{
			frame.payload[wordIndex] = generation;
		}
		frame.generationAfter = generation;
		frame.lock.writeRelease();
	}
	writerDone.store(true, std::memory_order_release);
}

void copyPayloadBackToFront(const StressFrame &frame, uint64_t *payloadCopy)
{
	for (size_t wordIndex = stressPayloadWords; wordIndex-- > 0;)
	{
		payloadCopy[wordIndex] = frame.payload[wordIndex];
	}
}

void runStressReader(
	StressFrame &frame, std::atomic<bool> &writerDone, ReaderStats &stats)
{
	uint64_t payloadCopy[stressPayloadWords];
	while (!writerDone.load(std::memory_order_acquire))
	{
		std::optional<size_t> sequence = frame.lock.readAcquire();
		if (!sequence.has_value()) { continue; }

		uint64_t generationBeforeCopy = frame.generationBefore;
		copyPayloadBackToFront(frame, payloadCopy);
		uint64_t generationAfterCopy = frame.generationAfter;
		if (!frame.lock.readRelease(*sequence)) { continue; }

		++stats.validatedReads;
		if (validatedReadIsInconsistent(
			payloadCopy, generationBeforeCopy, generationAfterCopy))
		{
			++stats.inconsistentReads;
		}
	}
}

} // namespace

TEST(SequenceLock, ReadAcquireSucceedsWhenNoWriteIsInProgress)
{
	sscl::SequenceLock lock;
	std::optional<size_t> sequence = lock.readAcquire();
	ASSERT_TRUE(sequence.has_value());
	EXPECT_EQ(*sequence % 2, 0u);
	EXPECT_TRUE(lock.readRelease(*sequence));
}

TEST(SequenceLock, ReadAcquireFailsWhileWriteIsInProgress)
{
	sscl::SequenceLock lock;
	lock.writeAcquire();
	EXPECT_FALSE(lock.readAcquire().has_value());
	lock.writeRelease();
	EXPECT_TRUE(lock.readAcquire().has_value());
}

TEST(SequenceLock, ReadReleaseDetectsWriteBetweenAcquireAndRelease)
{
	sscl::SequenceLock lock;
	std::optional<size_t> sequence = lock.readAcquire();
	ASSERT_TRUE(sequence.has_value());
	lock.writeAcquire();
	lock.writeRelease();
	EXPECT_FALSE(lock.readRelease(*sequence));
}

TEST(SequenceLock, SequenceAdvancesByTwoPerWrite)
{
	sscl::SequenceLock lock;
	std::optional<size_t> before = lock.readAcquire();
	ASSERT_TRUE(before.has_value());
	lock.writeAcquire();
	lock.writeRelease();
	std::optional<size_t> after = lock.readAcquire();
	ASSERT_TRUE(after.has_value());
	EXPECT_EQ(*after, *before + 2);
}

/* Concurrent stress: a writer publishes a generation and a payload that must
 * agree with it, while readers validate reads through the seqlock. Before the
 * release/acquire fence fix this reliably produced inconsistent validated
 * reads on a Raspberry Pi 5 (aarch64); on x86 it passes even without the fix.
 */
TEST(SequenceLock, ConcurrentReadersNeverValidateInconsistentPayload)
{
	if (std::thread::hardware_concurrency() < 2)
	{
		GTEST_SKIP() << "needs at least two hardware threads";
	}

	for (int round = 0; round < stressRoundCount; ++round)
	{
		StressFrame frame;
		std::atomic<bool> writerDone = false;
		std::vector<ReaderStats> stats(stressReaderCount);
		std::vector<std::thread> readers;
		for (int readerIndex = 0; readerIndex < stressReaderCount;
			++readerIndex)
		{
			readers.emplace_back(
				runStressReader, std::ref(frame), std::ref(writerDone),
				std::ref(stats[readerIndex]));
		}
		std::thread writer(runStressWriter, std::ref(frame),
			std::ref(writerDone));
		writer.join();
		for (std::thread &reader : readers) { reader.join(); }

		uint64_t validatedReads = 0;
		for (int readerIndex = 0; readerIndex < stressReaderCount;
			++readerIndex)
		{
			validatedReads += stats[readerIndex].validatedReads;
			EXPECT_EQ(stats[readerIndex].inconsistentReads, 0u)
				<< "round " << round << " reader " << readerIndex;
		}
		EXPECT_GT(validatedReads, 0u) << "round " << round;
	}
}
