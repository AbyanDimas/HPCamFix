#include <Headers/kern_api.hpp>
#include <Headers/plugin_start.hpp>
#include <Headers/kern_util.hpp>
#include <Headers/kern_version.hpp>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOService.h>
#include <kern/thread.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSerialize.h>
#include <mach/memory_object_types.h>
#include <sys/param.h>
#include <sys/ubc.h>
#include <sys/vnode.h>
#include "PageGuard.hpp"

static constexpr const char *kHPCamFixVersion = "1.2.2";
static constexpr const char *kPageGuardVersion = "1.2.2-apfs1";

static const char *kextPath[] {
	"/System/Library/Extensions/IOUSBHostFamily.kext/Contents/PlugIns/AppleUSBXHCIPCI.kext/Contents/MacOS/AppleUSBXHCIPCI"
};

static KernelPatcher::KextInfo kextList[] {
	{
		"com.apple.driver.usb.AppleUSBXHCIPCI",
		kextPath,
		arrsize(kextPath),
		{true, false},
		{},
		KernelPatcher::KextInfo::Unloaded
	}
};

using t_createPortPropertyTable = OSDictionary *(*)(IOService *that, IOService *acpiDevice, uint32_t portNumber);
static t_createPortPropertyTable origCreatePortPropertyTable {nullptr};

using t_getPortPropertyTable = OSDictionary *(*)(IOService *that, uint32_t portNumber);
static t_getPortPropertyTable origGetPortPropertyTable {nullptr};

using t_csValidatePage = void (*)(vnode_t vp, memory_object_t pager, memory_object_offset_t pageOffset, const void *data, int *validatedP, int *taintedP, int *nxP);
using t_csValidateRange = boolean_t (*)(vnode_t vp, memory_object_t pager, memory_object_offset_t rangeOffset, const void *data, memory_object_size_t dataSize, unsigned *tainted);
using t_ubc_msync = errno_t (*)(vnode_t, off_t, off_t, off_t *, int);
using t_vnode_vid = uint32_t (*)(vnode_t);

static mach_vm_address_t origCsValidatePage {0};
static mach_vm_address_t origCsValidateRange {0};
static mach_vm_address_t origVnodePagein {0};
static t_ubc_msync fnUbcMsync {nullptr};
static t_vnode_vid fnVnodeVid {nullptr};

static bool loggedCmioUnlock {false};
static bool loggedAvfUnlock {false};
static bool gEvictionEnabled {false};
static bool gRevalidationEnabled {false};

struct TrackedPayload {
	uint8_t *original;
	uint8_t *patched;
};

static constexpr size_t kTrackedStorageSize = (2U * XePageGuard::kMaxTrackedPages + 1U) * PAGE_SIZE;
static IOLock *gTrackedLock {nullptr};
static uint8_t *gTrackedStorage {nullptr};
static uint8_t *gScratchPage {nullptr};
static TrackedPayload gPayloads[XePageGuard::kMaxTrackedPages] {};
static XePageGuard::SelectionTable gSelection {};
static XePageGuard::ActiveThreadSet gActiveThreads {};
static size_t gTrackedCount {0};
static uint32_t gEvictionCount {0};
static uint32_t gEvictionErrors {0};
static uint32_t gRevalidationCount {0};
static uint32_t gRevalidationFailures {0};
static bool gEvictionLogged {false};
static bool gEvictionErrLogged {false};
static bool gRevalidationLogged {false};
static bool gRevalidationFailLogged {false};

// Targeted +N9mZUAHooNvMiQnjeTJ8g overrides for CMIOBaseUnits and AVFCapture only,
// leaving global MobileGestalt / ANE queries untouched so Vision.framework does not stall.
static const uint8_t kCmioPortraitFind[] = {
	0x55, 0x48, 0x89, 0xE5, 0x48, 0x8D, 0x3D, 0x9E, 0xF7, 0x12, 0x00,
	0xE8, 0x51, 0x20, 0x0F, 0x00,
	0x88, 0x05, 0xC3, 0x31, 0x13, 0x00, 0x5D, 0xC3
};
static const uint8_t kCmioPortraitRepl[] = {
	0x55, 0x48, 0x89, 0xE5, 0x48, 0x8D, 0x3D, 0x9E, 0xF7, 0x12, 0x00,
	0xB0, 0x01, 0x90, 0x90, 0x90,
	0x88, 0x05, 0xC3, 0x31, 0x13, 0x00, 0x5D, 0xC3
};

struct AvfPagePatch {
	size_t pageOffset;
	const uint8_t find[24];
	const uint8_t repl[24];
};

static const AvfPagePatch kAvfPatches[] = {
	{
		0x066, // AVCaptureBackgroundBlurUnavailableReasonsForFormat
		{
			0xFF, 0x55, 0x48, 0x89, 0xE5, 0x48, 0x8D, 0x3D, 0x26, 0xC4, 0x87, 0x22,
			0xE8, 0x3F, 0x45, 0x0E, 0x00, 0x88, 0x05, 0xE3, 0x82, 0xB4, 0x23, 0x5D
		},
		{
			0xFF, 0x55, 0x48, 0x89, 0xE5, 0x48, 0x8D, 0x3D, 0x26, 0xC4, 0x87, 0x22,
			0xB0, 0x01, 0x90, 0x90, 0x90, 0x88, 0x05, 0xE3, 0x82, 0xB4, 0x23, 0x5D
		}
	},
	{
		0x1F4, // AVCaptureStudioLightingUnavailableReasonsForFormat
		{
			0xFF, 0x55, 0x48, 0x89, 0xE5, 0x48, 0x8D, 0x3D, 0x98, 0xC2, 0x87, 0x22,
			0xE8, 0xB1, 0x43, 0x0E, 0x00, 0x88, 0x05, 0x65, 0x81, 0xB4, 0x23, 0x5D
		},
		{
			0xFF, 0x55, 0x48, 0x89, 0xE5, 0x48, 0x8D, 0x3D, 0x98, 0xC2, 0x87, 0x22,
			0xB0, 0x01, 0x90, 0x90, 0x90, 0x88, 0x05, 0x65, 0x81, 0xB4, 0x23, 0x5D
		}
	},
	{
		0x382, // AVCaptureReactionEffectsUnavailableReasonsForFormat
		{
			0xFF, 0x55, 0x48, 0x89, 0xE5, 0x48, 0x8D, 0x3D, 0x0A, 0xC1, 0x87, 0x22,
			0xE8, 0x23, 0x42, 0x0E, 0x00, 0x88, 0x05, 0xE7, 0x7F, 0xB4, 0x23, 0x5D
		},
		{
			0xFF, 0x55, 0x48, 0x89, 0xE5, 0x48, 0x8D, 0x3D, 0x0A, 0xC1, 0x87, 0x22,
			0xB0, 0x01, 0x90, 0x90, 0x90, 0x88, 0x05, 0xE7, 0x7F, 0xB4, 0x23, 0x5D
		}
	}
};

static bool hasSuffix(const char *str, size_t len, const char *suffix) {
	size_t suffixLen = strlen(suffix);
	return len >= suffixLen && memcmp(str + (len - suffixLen), suffix, suffixLen) == 0;
}

static void freePageGuardTracking() {
	if (gTrackedLock != nullptr) {
		IOLockFree(gTrackedLock);
		gTrackedLock = nullptr;
	}
	if (gTrackedStorage != nullptr) {
		IOFree(gTrackedStorage, kTrackedStorageSize);
		gTrackedStorage = nullptr;
		gScratchPage = nullptr;
	}
}

static bool hasTrackedPointer(vnode_t vp) {
	const size_t count = __atomic_load_n(&gTrackedCount, __ATOMIC_ACQUIRE);
	for (size_t i = 0; i < count; ++i) {
		if (__atomic_load_n(&gSelection.entries[i].vp, __ATOMIC_RELAXED) == vp)
			return true;
	}
	return false;
}

static void recordTrackedPageLocked(vnode_t vp, uint32_t vid, uint64_t offset, const uint8_t *original, const uint8_t *patched) {
	size_t slot = 0;
	bool isNew = false;
	if (!gSelection.selectSlot(vp, vid, offset, &slot, &isNew))
		return;
	memcpy(gPayloads[slot].original, original, PAGE_SIZE);
	memcpy(gPayloads[slot].patched, patched, PAGE_SIZE);
	__atomic_store_n(&gSelection.entries[slot].vp, vp, __ATOMIC_RELEASE);
	if (isNew)
		__atomic_store_n(&gTrackedCount, gSelection.count, __ATOMIC_RELEASE);
}

static size_t restoreTrackedRegion(vnode_t vp, memory_object_offset_t regionOffset, const void *data, size_t dataSize) {
	if (!gRevalidationEnabled || gTrackedLock == nullptr || fnVnodeVid == nullptr)
		return 0;
	if (regionOffset < 0 || !hasTrackedPointer(vp))
		return 0;

	const uint32_t vid = fnVnodeVid(vp);
	size_t slots[XePageGuard::kMaxTrackedPages];
	size_t restored = 0;
	uint8_t *base = const_cast<uint8_t *>(static_cast<const uint8_t *>(data));

	IOLockLock(gTrackedLock);
	const size_t n = gSelection.selectInRange(vp, vid, static_cast<uint64_t>(regionOffset),
	                                          static_cast<uint64_t>(dataSize), slots,
	                                          XePageGuard::kMaxTrackedPages);
	for (size_t i = 0; i < n; ++i) {
		const size_t slot = slots[i];
		const uint64_t rel = gSelection.entries[slot].offset - static_cast<uint64_t>(regionOffset);
		if (rel + PAGE_SIZE <= dataSize && memcmp(base + rel, gPayloads[slot].patched, PAGE_SIZE) == 0) {
			memcpy(base + rel, gPayloads[slot].original, PAGE_SIZE);
			++restored;
		}
	}
	IOLockUnlock(gTrackedLock);
	return restored;
}

static void recordRevalidationOutcome(size_t restored, bool validOk, memory_object_offset_t regionOffset) {
	if (restored == 0)
		return;
	__atomic_fetch_add(&gRevalidationCount, static_cast<uint32_t>(restored), __ATOMIC_RELAXED);
	if (!validOk) {
		__atomic_fetch_add(&gRevalidationFailures, static_cast<uint32_t>(restored), __ATOMIC_RELAXED);
		if (!__atomic_exchange_n(&gRevalidationFailLogged, true, __ATOMIC_RELAXED)) {
			SYSLOG("hpcam", "revalidation FAILED at offset 0x%llx (count=%zu)",
			       static_cast<unsigned long long>(regionOffset), restored);
		}
	} else if (!__atomic_exchange_n(&gRevalidationLogged, true, __ATOMIC_RELAXED)) {
		SYSLOG("hpcam", "revalidated %zu patched page(s) at offset 0x%llx with original bytes (ok)",
		       restored, static_cast<unsigned long long>(regionOffset));
	}
}

static void evictPatchedNeighbours(vnode_t vp, vm_object_offset_t start, upl_size_t size, upl_offset_t required) {
	if (!hasTrackedPointer(vp))
		return;

	const uint32_t vid = fnVnodeVid(vp);
	const void *selfThread = static_cast<const void *>(current_thread());
	uint64_t victims[XePageGuard::kMaxTrackedPages];
	size_t victimCount = 0;
	bool entered = false;

	IOLockLock(gTrackedLock);
	if (!gActiveThreads.contains(selfThread, vp)) {
		victimCount = gSelection.selectNeighbours(vp, vid, static_cast<uint64_t>(start),
		                                          static_cast<uint64_t>(size),
		                                          static_cast<uint64_t>(required),
		                                          victims, XePageGuard::kMaxTrackedPages);
		if (victimCount > 0)
			entered = gActiveThreads.enter(selfThread, vp);
	}
	IOLockUnlock(gTrackedLock);

	if (victimCount == 0 || !entered)
		return;

	for (size_t i = 0; i < victimCount; ++i) {
		const off_t off = static_cast<off_t>(victims[i]);
		const errno_t err = fnUbcMsync(vp, off, off + PAGE_SIZE, nullptr, UBC_INVALIDATE);
		if (err == 0) {
			__atomic_fetch_add(&gEvictionCount, 1U, __ATOMIC_RELAXED);
		} else {
			__atomic_fetch_add(&gEvictionErrors, 1U, __ATOMIC_RELAXED);
			if (!__atomic_exchange_n(&gEvictionErrLogged, true, __ATOMIC_RELAXED)) {
				SYSLOG("hpcam", "ubc_msync eviction failed for page 0x%llx (err %d)",
				       static_cast<unsigned long long>(off), err);
			}
		}
		if (!__atomic_exchange_n(&gEvictionLogged, true, __ATOMIC_RELAXED)) {
			SYSLOG("hpcam", "evicted patched page 0x%llx before pagein 0x%llx+0x%x req=0x%x (err %d)",
			       static_cast<unsigned long long>(off), static_cast<unsigned long long>(start),
			       size, required, err);
		}
	}

	IOLockLock(gTrackedLock);
	gActiveThreads.leave(selfThread, vp);
	IOLockUnlock(gTrackedLock);
}

static int patchedVnodePagein(vnode_t vp, upl_t upl, upl_offset_t upl_offset, vm_object_offset_t f_offset, upl_size_t size, int flags, int *errorp) {
	if (vp != nullptr && upl == nullptr && __atomic_load_n(&gTrackedCount, __ATOMIC_ACQUIRE) != 0)
		evictPatchedNeighbours(vp, f_offset, size, upl_offset);
	return FunctionCast(patchedVnodePagein, origVnodePagein)(vp, upl, upl_offset, f_offset, size, flags, errorp);
}

static void patchValidatedRegion(vnode_t vp, memory_object_offset_t regionOffset, const void *data, size_t dataSize) {
	if (!vp || !data || regionOffset < 0 || dataSize < PAGE_SIZE || dataSize > 16U * 1024U * 1024U)
		return;
	if ((static_cast<uint64_t>(regionOffset) & (PAGE_SIZE - 1)) != 0 || (dataSize & (PAGE_SIZE - 1)) != 0)
		return;

	char path[MAXPATHLEN];
	int pathlen = MAXPATHLEN;
	if (vn_getpath(vp, path, &pathlen) != 0)
		return;

	const bool track = (gTrackedLock != nullptr && gScratchPage != nullptr && fnVnodeVid != nullptr &&
	                    (gEvictionEnabled || gRevalidationEnabled));
	size_t len = strnlen(path, MAXPATHLEN);
	uint8_t *base = const_cast<uint8_t *>(static_cast<const uint8_t *>(data));

	if (hasSuffix(path, len, "/BaseUnits/CMIOBaseUnits.bundle/Contents/MacOS/CMIOBaseUnits")) {
		const size_t patLen = sizeof(kCmioPortraitFind);
		if (dataSize < patLen)
			return;
		bool any = false;
		const uint32_t vid = track ? fnVnodeVid(vp) : 0;
		for (size_t pos = 0; pos + patLen <= dataSize; ++pos) {
			if (base[pos] != kCmioPortraitFind[0] || memcmp(base + pos, kCmioPortraitFind, patLen) != 0)
				continue;
			const size_t firstPage = pos & ~(PAGE_SIZE - 1);
			const size_t lastPage = (pos + patLen - 1) & ~(PAGE_SIZE - 1);
			if (track) {
				// Snapshot touched page(s) before mutating; handles page-boundary straddle safely.
				IOLockLock(gTrackedLock);
				memcpy(gScratchPage, base + firstPage, PAGE_SIZE);
				if (lastPage == firstPage) {
					memcpy(base + pos, kCmioPortraitRepl, patLen);
					recordTrackedPageLocked(vp, vid, static_cast<uint64_t>(regionOffset) + firstPage,
					                        gScratchPage, base + firstPage);
				} else {
					const size_t head = (firstPage + PAGE_SIZE) - pos;
					memcpy(base + pos, kCmioPortraitRepl, head);
					recordTrackedPageLocked(vp, vid, static_cast<uint64_t>(regionOffset) + firstPage,
					                        gScratchPage, base + firstPage);
					memcpy(gScratchPage, base + lastPage, PAGE_SIZE);
					memcpy(base + lastPage, kCmioPortraitRepl + head, patLen - head);
					recordTrackedPageLocked(vp, vid, static_cast<uint64_t>(regionOffset) + lastPage,
					                        gScratchPage, base + lastPage);
				}
				IOLockUnlock(gTrackedLock);
			} else {
				memcpy(base + pos, kCmioPortraitRepl, patLen);
			}
			any = true;
			pos += patLen - 1;
		}
		if (any && !loggedCmioUnlock) {
			loggedCmioUnlock = true;
			SYSLOG("hpcam", "unlocked CMIOBaseUnits PortraitBlur format support");
		}
		return;
	}

	if (!hasSuffix(path, len, "/dyld_shared_cache_x86_64h"))
		return;

	const uint32_t vid = track ? fnVnodeVid(vp) : 0;
	for (size_t off = 0; off + PAGE_SIZE <= dataSize; off += PAGE_SIZE) {
		uint8_t *pg = base + off;
		if (memcmp(pg + kAvfPatches[0].pageOffset, kAvfPatches[0].find, sizeof(kAvfPatches[0].find)) != 0)
			continue;

		size_t patched = 0;
		if (track) {
			IOLockLock(gTrackedLock);
			memcpy(gScratchPage, pg, PAGE_SIZE);
		}
		for (size_t i = 0; i < arrsize(kAvfPatches); i++) {
			if (KernelPatcher::findAndReplace(pg, PAGE_SIZE, kAvfPatches[i].find, sizeof(kAvfPatches[i].find), kAvfPatches[i].repl, sizeof(kAvfPatches[i].repl)))
				patched++;
		}
		if (track) {
			if (patched > 0)
				recordTrackedPageLocked(vp, vid, static_cast<uint64_t>(regionOffset) + off, gScratchPage, pg);
			IOLockUnlock(gTrackedLock);
		}
		if (patched > 0 && !loggedAvfUnlock) {
			loggedAvfUnlock = true;
			SYSLOG("hpcam", "unlocked AVFCapture video effects format gates (%zu/3)", patched);
		}
	}
}

static void patchedCsValidatePage(vnode_t vp, memory_object_t pager, memory_object_offset_t pageOffset, const void *data, int *validatedP, int *taintedP, int *nxP) {
	size_t restored = 0;
	if (vp != nullptr && data != nullptr && pageOffset >= 0 && (static_cast<uint64_t>(pageOffset) & (PAGE_SIZE - 1)) == 0)
		restored = restoreTrackedRegion(vp, pageOffset, data, PAGE_SIZE);

	FunctionCast(patchedCsValidatePage, origCsValidatePage)(vp, pager, pageOffset, data, validatedP, taintedP, nxP);
	const bool validOk = (validatedP != nullptr && *validatedP != 0 && (taintedP == nullptr || *taintedP == 0));
	recordRevalidationOutcome(restored, validOk, pageOffset);
	if (validOk)
		patchValidatedRegion(vp, pageOffset, data, PAGE_SIZE);
}

static boolean_t patchedCsValidateRange(vnode_t vp, memory_object_t pager, memory_object_offset_t rangeOffset, const void *data, memory_object_size_t dataSize, unsigned *tainted) {
	const bool saneRegion = (vp != nullptr && data != nullptr && rangeOffset >= 0 &&
	                         dataSize >= PAGE_SIZE && dataSize <= 16U * 1024U * 1024U &&
	                         (static_cast<uint64_t>(rangeOffset) & (PAGE_SIZE - 1)) == 0 &&
	                         (static_cast<uint64_t>(dataSize) & (PAGE_SIZE - 1)) == 0);
	size_t restored = 0;
	if (saneRegion)
		restored = restoreTrackedRegion(vp, rangeOffset, data, static_cast<size_t>(dataSize));

	boolean_t res = FunctionCast(patchedCsValidateRange, origCsValidateRange)(vp, pager, rangeOffset, data, dataSize, tainted);
	const bool validOk = (res && (tainted == nullptr || *tainted == 0));
	recordRevalidationOutcome(restored, validOk, rangeOffset);
	if (validOk && saneRegion)
		patchValidatedRegion(vp, rangeOffset, data, static_cast<size_t>(dataSize));
	return res;
}

static bool serializeU32Atomic(volatile uint32_t *val, OSSerialize *s) {
	auto n = OSNumber::withNumber(__atomic_load_n(val, __ATOMIC_RELAXED), 32);
	if (!n) return false;
	bool ok = n->serialize(s);
	n->release();
	return ok;
}

static bool serializePatchedPages(void *, void *, OSSerialize *s) {
	auto n = OSNumber::withNumber(static_cast<uint32_t>(__atomic_load_n(&gTrackedCount, __ATOMIC_RELAXED)), 32);
	if (!n) return false;
	bool ok = n->serialize(s);
	n->release();
	return ok;
}

static bool serializeEvictions(void *, void *, OSSerialize *s) { return serializeU32Atomic(&gEvictionCount, s); }
static bool serializeEvictionErrors(void *, void *, OSSerialize *s) { return serializeU32Atomic(&gEvictionErrors, s); }
static bool serializeRevalidations(void *, void *, OSSerialize *s) { return serializeU32Atomic(&gRevalidationCount, s); }
static bool serializeRevalidationFailures(void *, void *, OSSerialize *s) { return serializeU32Atomic(&gRevalidationFailures, s); }

static void addSerializerProp(IORegistryEntry *root, const char *key, OSSerializerCallback action) {
	if (auto s = OSSerializer::forTarget(nullptr, action)) {
		root->setProperty(key, s);
		s->release();
	}
}

static void setupPageProtection(KernelPatcher &patcher) {
	if (getKernelVersion() < KernelVersion::Sonoma)
		return;
	if (checkKernelArgument("-x")) {
		SYSLOG("hpcam", "page guard disabled in safe mode");
		return;
	}
	gEvictionEnabled = !checkKernelArgument("-hpcamnoevict");
	gRevalidationEnabled = !checkKernelArgument("-hpcamnorevalidate");

	fnVnodeVid = reinterpret_cast<t_vnode_vid>(patcher.solveSymbol(KernelPatcher::KernelID, "_vnode_vid"));
	if (fnVnodeVid == nullptr) {
		patcher.clearError();
		SYSLOG("hpcam", "failed to resolve _vnode_vid, page guard disabled");
		gEvictionEnabled = false;
		gRevalidationEnabled = false;
		return;
	}
	if (gEvictionEnabled) {
		fnUbcMsync = reinterpret_cast<t_ubc_msync>(patcher.solveSymbol(KernelPatcher::KernelID, "_ubc_msync"));
		if (fnUbcMsync == nullptr) {
			patcher.clearError();
			SYSLOG("hpcam", "failed to resolve _ubc_msync, eviction disabled");
			gEvictionEnabled = false;
		}
	}
	if (!gEvictionEnabled && !gRevalidationEnabled)
		return;

	gTrackedLock = IOLockAlloc();
	gTrackedStorage = static_cast<uint8_t *>(IOMalloc(kTrackedStorageSize));
	if (gTrackedLock == nullptr || gTrackedStorage == nullptr) {
		SYSLOG("hpcam", "failed to allocate page guard table, disabled");
		freePageGuardTracking();
		gEvictionEnabled = false;
		gRevalidationEnabled = false;
		return;
	}
	bzero(gTrackedStorage, kTrackedStorageSize);
	for (size_t i = 0; i < XePageGuard::kMaxTrackedPages; ++i) {
		gPayloads[i].original = gTrackedStorage + (2U * i) * PAGE_SIZE;
		gPayloads[i].patched = gTrackedStorage + (2U * i + 1U) * PAGE_SIZE;
	}
	gScratchPage = gTrackedStorage + 2U * XePageGuard::kMaxTrackedPages * PAGE_SIZE;

	if (gEvictionEnabled) {
		KernelPatcher::RouteRequest pageinRoute("_vnode_pagein", patchedVnodePagein, origVnodePagein);
		if (!patcher.routeMultipleLong(KernelPatcher::KernelID, &pageinRoute, 1)) {
			patcher.clearError();
			SYSLOG("hpcam", "failed to route _vnode_pagein, eviction disabled");
			gEvictionEnabled = false;
			if (!gRevalidationEnabled)
				freePageGuardTracking();
		}
	}
	SYSLOG("hpcam", "page guard %s active: eviction=%d revalidation=%d chunk=0x%llx slots=%zu",
	       kPageGuardVersion, gEvictionEnabled ? 1 : 0, gRevalidationEnabled ? 1 : 0,
	       static_cast<unsigned long long>(XePageGuard::kChunkSize), XePageGuard::kMaxTrackedPages);
}

static bool isHp14sXhci(IOService *xhci) {
	if (!xhci)
		return false;
	IOService *pci = xhci->getProvider();
	if (!pci)
		return false;
	auto vidData = OSDynamicCast(OSData, pci->getProperty("vendor-id"));
	auto didData = OSDynamicCast(OSData, pci->getProperty("device-id"));
	if (!vidData || !didData || vidData->getLength() < 4 || didData->getLength() < 4)
		return false;
	uint32_t vid = 0;
	uint32_t did = 0;
	memcpy(&vid, vidData->getBytesNoCopy(), sizeof(vid));
	memcpy(&did, didData->getBytesNoCopy(), sizeof(did));
	return (vid & 0xFFFFU) == 0x8086U && (did & 0xFFFFU) == 0x51EDU;
}

static bool isTargetHs03(IOService *that, IOService *acpiDevice, uint32_t portNumber, uint64_t &connectorOut, bool &usedFallbackOut) {
	connectorOut = 255;
	usedFallbackOut = false;
	if (!that || portNumber != 3)
		return false;

	if (auto ports = OSDynamicCast(OSDictionary, that->getProperty("ports"))) {
		if (auto hs03 = OSDynamicCast(OSDictionary, ports->getObject("HS03"))) {
			if (auto connNum = OSDynamicCast(OSNumber, hs03->getObject("UsbConnector")))
				connectorOut = connNum->unsigned8BitValue();
			return true;
		}
	}

	const char *acpiName = (acpiDevice && acpiDevice->getName()) ? acpiDevice->getName() : "HS03";
	if (isHp14sXhci(that) && strcmp(acpiName, "HS03") == 0) {
		usedFallbackOut = true;
		return true;
	}
	return false;
}

static OSDictionary *makeHs03PropertyTable(const char *portName, uint32_t portNumber, uint64_t connector) {
	auto dict = OSDictionary::withCapacity(4);
	if (!dict)
		return nullptr;

	if (auto connAble = OSNumber::withNumber(1, 8)) {
		dict->setObject("UsbConnectable", connAble);
		connAble->release();
	}
	if (auto connObj = OSNumber::withNumber(connector, 8)) {
		dict->setObject("UsbConnector", connObj);
		connObj->release();
	}
	if (auto portData = OSData::withBytes(&portNumber, sizeof(portNumber))) {
		dict->setObject("port", portData);
		portData->release();
	}
	const char *name = (portName && portName[0]) ? portName : "HS03";
	size_t nameLen = strlen(name) + 1;
	if (auto nameData = OSData::withBytes(name, static_cast<unsigned int>(nameLen))) {
		dict->setObject("name", nameData);
		nameData->release();
	}
	return dict;
}

static void ensureHs03Connectable(OSDictionary *table, uint64_t connector) {
	if (!table)
		return;
	auto obj = table->getObject("UsbConnectable");
	bool blocked = false;
	if (auto num = OSDynamicCast(OSNumber, obj)) {
		blocked = (num->unsigned8BitValue() == 0);
	} else if (auto b = OSDynamicCast(OSBoolean, obj)) {
		blocked = (b == kOSBooleanFalse);
	}
	if (blocked || obj == nullptr) {
		if (auto connAble = OSNumber::withNumber(1, 8)) {
			table->setObject("UsbConnectable", connAble);
			connAble->release();
		}
		if (auto connObj = OSNumber::withNumber(connector, 8)) {
			table->setObject("UsbConnector", connObj);
			connObj->release();
		}
	}
}

static OSDictionary *hookedCreatePortPropertyTable(IOService *that, IOService *acpiDevice, uint32_t portNumber) {
	OSDictionary *table = origCreatePortPropertyTable(that, acpiDevice, portNumber);
	uint64_t connector = 255;
	bool usedFallback = false;
	if (!isTargetHs03(that, acpiDevice, portNumber, connector, usedFallback))
		return table;

	const char *portName = (acpiDevice && acpiDevice->getName()) ? acpiDevice->getName() : "HS03";
	if (table != nullptr) {
		ensureHs03Connectable(table, connector);
		that->setProperty("HPCamFixCPPT", usedFallback ? "nonnull-fallback" : "nonnull-mapped");
		SYSLOG("hpcam", "cppt nonnull HS03 (connector=%llu, fallback=%d)", connector, usedFallback ? 1 : 0);
		return table;
	}

	auto dict = makeHs03PropertyTable(portName, portNumber, connector);
	that->setProperty("HPCamFixCPPT", dict ? (usedFallback ? "restored-fallback" : "restored-mapped") : "alloc-fail");
	SYSLOG("hpcam", "cppt restored HS03 (connector=%llu, fallback=%d, ok=%d)", connector, usedFallback ? 1 : 0, dict ? 1 : 0);
	return dict;
}

static OSDictionary *hookedGetPortPropertyTable(IOService *that, uint32_t portNumber) {
	OSDictionary *table = origGetPortPropertyTable(that, portNumber);
	uint64_t connector = 255;
	bool usedFallback = false;
	if (!isTargetHs03(that, nullptr, portNumber, connector, usedFallback))
		return table;

	if (table != nullptr) {
		ensureHs03Connectable(table, connector);
		that->setProperty("HPCamFixGPPT", usedFallback ? "nonnull-fallback" : "nonnull-mapped");
		SYSLOG("hpcam", "gppt nonnull HS03 (connector=%llu, fallback=%d)", connector, usedFallback ? 1 : 0);
		return table;
	}

	auto dict = makeHs03PropertyTable("HS03", portNumber, connector);
	that->setProperty("HPCamFixGPPT", dict ? (usedFallback ? "restored-fallback" : "restored-mapped") : "alloc-fail");
	SYSLOG("hpcam", "gppt restored HS03 (connector=%llu, fallback=%d, ok=%d)", connector, usedFallback ? 1 : 0, dict ? 1 : 0);
	return dict;
}

static void processKext(void *, KernelPatcher &patcher, size_t id, mach_vm_address_t address, size_t size) {
	if (id != kextList[0].loadIndex)
		return;

	KernelPatcher::RouteRequest requests[] {
		{
			"__ZN15AppleUSBXHCIPCI23createPortPropertyTableEP20IOACPIPlatformDevicej",
			hookedCreatePortPropertyTable,
			origCreatePortPropertyTable
		},
		{
			"__ZN15AppleUSBXHCIPCI20getPortPropertyTableEj",
			hookedGetPortPropertyTable,
			origGetPortPropertyTable
		}
	};

	if (!patcher.routeMultiple(id, requests, arrsize(requests), address, size)) {
		SYSLOG("hpcam", "failed to route AppleUSBXHCIPCI port property table hooks (%d)", patcher.getError());
		patcher.clearError();
	} else {
		DBGLOG("hpcam", "routed AppleUSBXHCIPCI createPortPropertyTable + getPortPropertyTable");
	}
}

static void pluginStart() {
	lilu.onKextLoadForce(kextList, arrsize(kextList), processKext);
	if (!checkKernelArgument("-hpcamfixnoeffects")) {
		lilu.onPatcherLoadForce([](void *, KernelPatcher &patcher) {
			setupPageProtection(patcher);

			KernelPatcher::RouteRequest pageRoute("_cs_validate_page", patchedCsValidatePage, origCsValidatePage);
			bool pageOk = patcher.routeMultipleLong(KernelPatcher::KernelID, &pageRoute, 1);
			if (!pageOk) {
				SYSLOG("hpcam", "failed to route _cs_validate_page (%d)", patcher.getError());
				patcher.clearError();
			}
			KernelPatcher::RouteRequest rangeRoute("_cs_validate_range", patchedCsValidateRange, origCsValidateRange);
			bool rangeOk = patcher.routeMultipleLong(KernelPatcher::KernelID, &rangeRoute, 1);
			if (!rangeOk) {
				SYSLOG("hpcam", "failed to route _cs_validate_range (%d)", patcher.getError());
				patcher.clearError();
			}

			if (auto root = IORegistryEntry::getRegistryRoot()) {
				root->setProperty("HPCamFixVersion", kHPCamFixVersion);
				root->setProperty("HPCamFixPageGuardVersion", kPageGuardVersion);
				root->setProperty("HPCamFixPageGuardActive", (gEvictionEnabled || gRevalidationEnabled) ? kOSBooleanTrue : kOSBooleanFalse);
				root->setProperty("HPCamFixPageGuardEviction", gEvictionEnabled ? kOSBooleanTrue : kOSBooleanFalse);
				root->setProperty("HPCamFixPageGuardRevalidation", gRevalidationEnabled ? kOSBooleanTrue : kOSBooleanFalse);
				addSerializerProp(root, "HPCamFixPatchedPages", serializePatchedPages);
				addSerializerProp(root, "HPCamFixEvictions", serializeEvictions);
				addSerializerProp(root, "HPCamFixEvictionErrors", serializeEvictionErrors);
				addSerializerProp(root, "HPCamFixRevalidations", serializeRevalidations);
				addSerializerProp(root, "HPCamFixRevalidationFailures", serializeRevalidationFailures);
			}
			SYSLOG("hpcam", "v%s active (page=%d range=%d pg=%d/%d)",
			       kHPCamFixVersion, pageOk ? 1 : 0, rangeOk ? 1 : 0,
			       gEvictionEnabled ? 1 : 0, gRevalidationEnabled ? 1 : 0);
		});
	}
}

static const char *bootargOff[] { "-hpcamfixoff" };
static const char *bootargDebug[] { "-hpcamfixdbg" };
static const char *bootargBeta[] { "-hpcamfixbeta" };

PluginConfiguration ADDPR(config) {
	xStringify(PRODUCT_NAME),
	parseModuleVersion(xStringify(MODULE_VERSION)),
	LiluAPI::AllowNormal | LiluAPI::AllowInstallerRecovery | LiluAPI::AllowSafeMode,
	bootargOff,
	arrsize(bootargOff),
	bootargDebug,
	arrsize(bootargDebug),
	bootargBeta,
	arrsize(bootargBeta),
	KernelVersion::BigSur,
	KernelVersion::Sequoia,
	pluginStart
};
