#include <Headers/kern_api.hpp>
#include <Headers/plugin_start.hpp>
#include <Headers/kern_util.hpp>
#include <IOKit/IOService.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <mach/memory_object_types.h>
#include <sys/param.h>
#include <sys/vnode.h>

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
static mach_vm_address_t origCsValidatePage {0};
static mach_vm_address_t origCsValidateRange {0};

static bool loggedCmioUnlock {false};
static bool loggedAvfUnlock {false};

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

static void patchValidatedRegion(vnode_t vp, memory_object_offset_t regionOffset, const void *data, size_t dataSize) {
	if (!vp || !data || dataSize < PAGE_SIZE || dataSize > 16U * 1024U * 1024U)
		return;
	if ((regionOffset & (PAGE_SIZE - 1)) != 0 || (dataSize & (PAGE_SIZE - 1)) != 0)
		return;

	char path[MAXPATHLEN];
	int pathlen = MAXPATHLEN;
	if (vn_getpath(vp, path, &pathlen) != 0)
		return;

	size_t len = strnlen(path, MAXPATHLEN);
	if (hasSuffix(path, len, "/BaseUnits/CMIOBaseUnits.bundle/Contents/MacOS/CMIOBaseUnits")) {
		if (KernelPatcher::findAndReplace(const_cast<void *>(data), dataSize, kCmioPortraitFind, sizeof(kCmioPortraitFind), kCmioPortraitRepl, sizeof(kCmioPortraitRepl)) && !loggedCmioUnlock) {
			loggedCmioUnlock = true;
			SYSLOG("hpcam", "unlocked CMIOBaseUnits PortraitBlur format support");
		}
		return;
	}

	if (!hasSuffix(path, len, "/dyld_shared_cache_x86_64h"))
		return;

	uint8_t *base = const_cast<uint8_t *>(static_cast<const uint8_t *>(data));
	for (size_t off = 0; off + PAGE_SIZE <= dataSize; off += PAGE_SIZE) {
		uint8_t *pg = base + off;
		if (memcmp(pg + kAvfPatches[0].pageOffset, kAvfPatches[0].find, sizeof(kAvfPatches[0].find)) != 0)
			continue;

		size_t patched = 0;
		for (size_t i = 0; i < arrsize(kAvfPatches); i++) {
			if (KernelPatcher::findAndReplace(pg, PAGE_SIZE, kAvfPatches[i].find, sizeof(kAvfPatches[i].find), kAvfPatches[i].repl, sizeof(kAvfPatches[i].repl)))
				patched++;
		}
		if (patched > 0 && !loggedAvfUnlock) {
			loggedAvfUnlock = true;
			SYSLOG("hpcam", "unlocked AVFCapture video effects format gates (%zu/3)", patched);
		}
	}
}

static void patchedCsValidatePage(vnode_t vp, memory_object_t pager, memory_object_offset_t pageOffset, const void *data, int *validatedP, int *taintedP, int *nxP) {
	FunctionCast(patchedCsValidatePage, origCsValidatePage)(vp, pager, pageOffset, data, validatedP, taintedP, nxP);
	if (validatedP && *validatedP != 0)
		patchValidatedRegion(vp, pageOffset, data, PAGE_SIZE);
}

static boolean_t patchedCsValidateRange(vnode_t vp, memory_object_t pager, memory_object_offset_t rangeOffset, const void *data, memory_object_size_t dataSize, unsigned *tainted) {
	boolean_t res = FunctionCast(patchedCsValidateRange, origCsValidateRange)(vp, pager, rangeOffset, data, dataSize, tainted);
	if (res)
		patchValidatedRegion(vp, rangeOffset, data, static_cast<size_t>(dataSize));
	return res;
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

	// Handle boot race where AppleUSBXHCIPCI::createPorts() runs before
	// AppleUSBHostMergeProperties merges USBMap's "ports" dictionary onto XHCI (8086:51ed).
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

	// Match AppleUSBXHCIPCI::createPortPropertyTable's exact types (OSNumber(1, 8), not OSBoolean).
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

/**
 * Restore HS03 camera port property table when ACPI _UPC marks it non-connectable
 * or absent, regardless of USBMap/AppleUSBHostMergeProperties boot ordering.
 */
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

/**
 * Also ensure getPortPropertyTable(3) always returns a connectable HS03 entry
 * when AppleUSBXHCIPCI takes the "ports" (USBMap) branch.
 */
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
			KernelPatcher::RouteRequest pageRoute("_cs_validate_page", patchedCsValidatePage, origCsValidatePage);
			if (!patcher.routeMultipleLong(KernelPatcher::KernelID, &pageRoute, 1)) {
				SYSLOG("hpcam", "failed to route _cs_validate_page (%d)", patcher.getError());
				patcher.clearError();
			}
			KernelPatcher::RouteRequest rangeRoute("_cs_validate_range", patchedCsValidateRange, origCsValidateRange);
			if (!patcher.routeMultipleLong(KernelPatcher::KernelID, &rangeRoute, 1)) {
				SYSLOG("hpcam", "failed to route _cs_validate_range (%d)", patcher.getError());
				patcher.clearError();
			}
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
