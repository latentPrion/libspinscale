#ifndef SHARED_RESOURCE_GROUP_H
#define SHARED_RESOURCE_GROUP_H

#include <string>
#include <utility>

namespace sscl {

template <typename LockType, typename ResourceType>
class SharedResourceGroup
{
public:
	SharedResourceGroup() = default;

	explicit SharedResourceGroup(const std::string& lockName)
	: lock(lockName)
	{}

	SharedResourceGroup(
		const std::string& lockName, const ResourceType& initialRsrc)
	: lock(lockName), rsrc(initialRsrc)
	{}

	SharedResourceGroup(
		const std::string& lockName, ResourceType&& initialRsrc)
	: lock(lockName), rsrc(std::move(initialRsrc))
	{}

	~SharedResourceGroup() = default;

	LockType lock;
	ResourceType rsrc;
};

/**	EXPLANATION:
 * Like SharedResourceGroup, but the lock is owned elsewhere. rsrc is guarded
 * by the referenced external lock, which must outlive this group. This group
 * neither owns nor acquires that lock by itself.
 */
template <typename LockType, typename ResourceType>
class DistantlyLockedSharedResourceGroup
{
public:
	explicit DistantlyLockedSharedResourceGroup(LockType& externalLock)
	: lock(externalLock)
	{}

	DistantlyLockedSharedResourceGroup(
		const DistantlyLockedSharedResourceGroup&) = delete;
	DistantlyLockedSharedResourceGroup& operator=(
		const DistantlyLockedSharedResourceGroup&) = delete;
	DistantlyLockedSharedResourceGroup(
		DistantlyLockedSharedResourceGroup&&) = delete;
	DistantlyLockedSharedResourceGroup& operator=(
		DistantlyLockedSharedResourceGroup&&) = delete;

public:
	LockType& lock;
	ResourceType rsrc;
};

} // namespace sscl

#endif // SHARED_RESOURCE_GROUP_H
