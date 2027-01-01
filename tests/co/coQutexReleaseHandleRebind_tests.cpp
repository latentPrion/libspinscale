#include <boostAsioLinkageFix.h>

#include <atomic>
#include <exception>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>

#include <gtest/gtest.h>

#include <spinscale/co/coQutex.h>
#include <spinscale/co/invokers.h>
#include <spinscale/co/yield.h>

#include <support/threadHarness.h>

namespace {

using CallerDriver =
	sscl::tests::RoleNonViralPostingInvoker<
		sscl::tests::PostingThreadRole::CALLER>;

struct HeldReleaseHandle
{
	std::unique_ptr<sscl::co::CoQutex::ReleaseHandle> handle;
};

struct CheckoutStyleReleaseHandleInvoker
:	public sscl::co::ViralNonPostingInvoker<HeldReleaseHandle>
{
	using ViralNonPostingInvoker<HeldReleaseHandle>::ViralNonPostingInvoker;
	using promise_type =
		sscl::co::ViralNonPostingInvoker<HeldReleaseHandle>::promise_type;

	CheckoutStyleReleaseHandleInvoker(
		sscl::co::ViralNonPostingInvoker<HeldReleaseHandle>
			&&baseInvoker) noexcept
	:	sscl::co::ViralNonPostingInvoker<HeldReleaseHandle>(
			std::move(baseInvoker))
	{}

	HeldReleaseHandle await_resume()
	{
		HeldReleaseHandle held =
			sscl::co::ViralNonPostingInvoker<HeldReleaseHandle>::await_resume();
		sscl::co::PromiseChainLink *callerChainLink =
			this->callerPromiseChainLink();
		if (!callerChainLink)
		{
			throw std::runtime_error(
				std::string(__func__)
				+ ": checkout-style invoker is missing the caller promise chain link");
		}

		held.handle->rebindTo(*callerChainLink);
		return held;
	}
};

class CoQutexReleaseHandleRebindTest
:	public ::testing::Test
{
protected:
	template <typename Factory>
	void runOnCaller(Factory &&factory)
	{
		sscl::tests::runNonViralPostingTask(
			threads.caller(),
			std::forward<Factory>(factory));
	}

	sscl::tests::PostingThreadSet threads;
};

CheckoutStyleReleaseHandleInvoker acquireInNestedCoroutineCReq(
	sscl::co::CoQutex &lock)
{
	HeldReleaseHandle held;
	held.handle = std::make_unique<sscl::co::CoQutex::ReleaseHandle>(
		co_await lock.getAcquireInvocationAndSuspensionPolicy());
	co_return held;
}

sscl::co::ViralNonPostingInvoker<void> waitUntilFlagCReq(
	std::atomic<bool> &flag)
{
	while (!flag.load(std::memory_order_acquire))
	{
		co_await sscl::co::getYieldInvoker();
	}

	co_return;
}

CallerDriver nestedAcquireRebindsThenCallerReleases(
	std::exception_ptr &exceptionPtr,
	std::function<void()> completion,
	sscl::co::CoQutex &lock,
	std::atomic<bool> &waiterAcquired)
{
	HeldReleaseHandle held =
		co_await acquireInNestedCoroutineCReq(lock);

	sscl::co::ViralNonPostingInvoker<void> waiter = [](
		sscl::co::CoQutex &waiterLock,
		std::atomic<bool> &acquired) -> sscl::co::ViralNonPostingInvoker<void>
	{
		auto waiterHandle =
			co_await waiterLock.getAcquireInvocationAndSuspensionPolicy();
		acquired.store(true, std::memory_order_release);
		waiterHandle.release();
		co_return;
	}(lock, waiterAcquired);

	co_await sscl::co::getYieldInvoker();
	if (waiterAcquired.load(std::memory_order_acquire))
	{
		throw std::runtime_error(
			std::string(__func__)
			+ ": waiter acquired CoQutex while caller still held rebound handle");
	}

	held.handle->release();
	co_await std::move(waiter);
	if (!waiterAcquired.load(std::memory_order_acquire))
	{
		throw std::runtime_error(
			std::string(__func__)
			+ ": waiter did not acquire CoQutex after caller released rebound handle");
	}

	co_return;
}

CallerDriver destinationRebindsWhileOwnerAlive(
	std::exception_ptr &exceptionPtr,
	std::function<void()> completion,
	sscl::co::CoQutex &lock,
	std::atomic<bool> &destinationReleased)
{
	auto sharedHandle = std::make_shared<HeldReleaseHandle>();
	std::atomic<bool> ownerMayFinish{false};
	std::atomic<bool> destinationClaimed{false};

	sscl::co::ViralNonPostingInvoker<void> owner =
		[](
			sscl::co::CoQutex &ownerLock,
			std::shared_ptr<HeldReleaseHandle> ownerHandle,
			std::atomic<bool> &claimed,
			std::atomic<bool> &mayFinish)
			-> sscl::co::ViralNonPostingInvoker<void>
		{
			ownerHandle->handle =
				std::make_unique<sscl::co::CoQutex::ReleaseHandle>(
					co_await ownerLock.getAcquireInvocationAndSuspensionPolicy());
			claimed.store(true, std::memory_order_release);
			co_await waitUntilFlagCReq(mayFinish);
			co_return;
		}(lock, sharedHandle, destinationClaimed, ownerMayFinish);

	co_await waitUntilFlagCReq(destinationClaimed);
	co_await sharedHandle->handle->rebindToCurrentCoroutineCReq();
	ownerMayFinish.store(true, std::memory_order_release);
	co_await std::move(owner);

	sharedHandle->handle->release();
	destinationReleased.store(true, std::memory_order_release);

	auto waiterHandle =
		co_await lock.getAcquireInvocationAndSuspensionPolicy();
	waiterHandle.release();
	co_return;
}

CallerDriver reboundLockFollowsDestinationChain(
	std::exception_ptr &exceptionPtr,
	std::function<void()> completion,
	sscl::co::CoQutex &lock)
{
	auto sharedHandle = std::make_shared<HeldReleaseHandle>();
	std::atomic<bool> ownerHolds{false};
	std::atomic<bool> ownerMayFinish{false};
	std::atomic<bool> ownerSawDeadlock{false};
	std::atomic<bool> ownerAcquiredAfterRebind{false};
	std::atomic<bool> destinationSawDeadlock{false};

	sscl::co::ViralNonPostingInvoker<void> owner =
		[](
			sscl::co::CoQutex &ownerLock,
			std::shared_ptr<HeldReleaseHandle> ownerHandle,
			std::atomic<bool> &holds,
			std::atomic<bool> &mayFinish,
			std::atomic<bool> &sawDeadlock,
			std::atomic<bool> &acquiredAfterRebind)
			-> sscl::co::ViralNonPostingInvoker<void>
		{
			ownerHandle->handle =
				std::make_unique<sscl::co::CoQutex::ReleaseHandle>(
					co_await ownerLock.getAcquireInvocationAndSuspensionPolicy());
			holds.store(true, std::memory_order_release);
			co_await waitUntilFlagCReq(mayFinish);

			try
			{
				auto nestedHandle =
					co_await ownerLock.getAcquireInvocationAndSuspensionPolicy();
				acquiredAfterRebind.store(true, std::memory_order_release);
				nestedHandle.release();
			}
			catch (const std::runtime_error &error)
			{
				if (std::string(error.what()).find("Deadlock detected")
					!= std::string::npos)
				{
					sawDeadlock.store(true, std::memory_order_release);
				}
				else
				{
					throw;
				}
			}

			co_return;
		}(
			lock,
			sharedHandle,
			ownerHolds,
			ownerMayFinish,
			ownerSawDeadlock,
			ownerAcquiredAfterRebind);

	co_await waitUntilFlagCReq(ownerHolds);
	co_await sharedHandle->handle->rebindToCurrentCoroutineCReq();

	try
	{
		auto nestedHandle =
			co_await lock.getAcquireInvocationAndSuspensionPolicy();
		nestedHandle.release();
	}
	catch (const std::runtime_error &error)
	{
		if (std::string(error.what()).find("Deadlock detected")
			!= std::string::npos)
		{
			destinationSawDeadlock.store(true, std::memory_order_release);
		}
		else
		{
			throw;
		}
	}

	ownerMayFinish.store(true, std::memory_order_release);
	co_await sscl::co::getYieldInvoker();
	co_await sscl::co::getYieldInvoker();
	if (ownerSawDeadlock.load(std::memory_order_acquire))
	{
		throw std::runtime_error(
			std::string(__func__)
			+ ": previous owner still observed the rebound lock on its chain");
	}

	if (ownerAcquiredAfterRebind.load(std::memory_order_acquire))
	{
		throw std::runtime_error(
			std::string(__func__)
			+ ": previous owner acquired CoQutex while destination still held the rebound lock");
	}

	sharedHandle->handle->release();
	co_await std::move(owner);
	if (!ownerAcquiredAfterRebind.load(std::memory_order_acquire))
	{
		throw std::runtime_error(
			std::string(__func__)
			+ ": previous owner did not acquire CoQutex after destination released");
	}

	if (!destinationSawDeadlock.load(std::memory_order_acquire))
	{
		throw std::runtime_error(
			std::string(__func__)
			+ ": destination re-acquire did not observe the rebound lock");
	}

	co_return;
}

CallerDriver rebindSamePromiseAndReleasedHandle(
	std::exception_ptr &exceptionPtr,
	std::function<void()> completion,
	sscl::co::CoQutex &lock)
{
	auto handle =
		co_await lock.getAcquireInvocationAndSuspensionPolicy();
	co_await handle.rebindToCurrentCoroutineCReq();
	handle.release();
	co_await handle.rebindToCurrentCoroutineCReq();
	handle.release();

	auto secondHandle =
		co_await lock.getAcquireInvocationAndSuspensionPolicy();
	secondHandle.release();
	co_return;
}

} // namespace

TEST_F(
	CoQutexReleaseHandleRebindTest,
	NestedAcquireRebindsOnAwaitResumeThenCallerReleaseUnblocksWaiter)
{
	sscl::co::CoQutex lock("rebind-nested");
	std::atomic<bool> waiterAcquired{false};

	ASSERT_NO_THROW(
		runOnCaller(
			[&](
				std::exception_ptr &exceptionPtr,
				std::function<void()> completion)
			{
				return nestedAcquireRebindsThenCallerReleases(
					exceptionPtr,
					std::move(completion),
					lock,
					waiterAcquired);
			}));
	EXPECT_TRUE(waiterAcquired.load(std::memory_order_acquire));
}

TEST_F(
	CoQutexReleaseHandleRebindTest,
	DestinationRebindWhileOwnerAliveThenDestinationRelease)
{
	sscl::co::CoQutex lock("rebind-destination");
	std::atomic<bool> destinationReleased{false};

	ASSERT_NO_THROW(
		runOnCaller(
			[&](
				std::exception_ptr &exceptionPtr,
				std::function<void()> completion)
			{
				return destinationRebindsWhileOwnerAlive(
					exceptionPtr,
					std::move(completion),
					lock,
					destinationReleased);
			}));
	EXPECT_TRUE(destinationReleased.load(std::memory_order_acquire));
}

TEST_F(
	CoQutexReleaseHandleRebindTest,
	ReboundLockFollowsDestinationChainNotPreviousOwner)
{
	sscl::co::CoQutex lock("rebind-deadlock-chain");

	ASSERT_NO_THROW(
		runOnCaller(
			[&](
				std::exception_ptr &exceptionPtr,
				std::function<void()> completion)
			{
				return reboundLockFollowsDestinationChain(
					exceptionPtr,
					std::move(completion),
					lock);
			}));
}

TEST_F(
	CoQutexReleaseHandleRebindTest,
	SamePromiseRebindIsNoOpAndReleasedHandleStaysReleased)
{
	sscl::co::CoQutex lock("rebind-noop");

	ASSERT_NO_THROW(
		runOnCaller(
			[&](
				std::exception_ptr &exceptionPtr,
				std::function<void()> completion)
			{
				return rebindSamePromiseAndReleasedHandle(
					exceptionPtr,
					std::move(completion),
					lock);
			}));
}
