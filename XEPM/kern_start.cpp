//  XEPM: standalone CPU-only Lilu plugin for hybrid Intel Alder Lake / Raptor Lake
//  (and Tiger Lake) under XCPM. Active by default when loaded; -xepmoff disables it.
//
//  Attribution Notice: Derived from XE-PM in JulioNectar's NootedGreen fork
//  (Hackintosh-XPS13Plus-IrisXe-Tahoe @99631db, src/NootedGreen/kern_xepm.cpp) and
//  the standalone plugin structure of rodgod-rr's G15PM (Dell-G15-5530-Hackintosh).
//  Licensed under the Thou Shalt Not Profit License 1.0 (see ../LICENSE).
#include <Headers/plugin_start.hpp>
#include <Headers/kern_api.hpp>

extern void xePmInstall(KernelPatcher &patcher);

static const char *bootargOff[] {"-xepmoff"};
static const char *bootargDebug[] {"-xepmdbg"};

PluginConfiguration ADDPR(config) {
	xStringify(PRODUCT_NAME),
	parseModuleVersion(xStringify(MODULE_VERSION)),
	LiluAPI::AllowNormal,
	bootargOff,
	arrsize(bootargOff),
	bootargDebug,
	arrsize(bootargDebug),
	nullptr,
	0,
	KernelVersion::Ventura,
	KernelVersion::Tahoe,
	[]() {
		lilu.onPatcherLoadForce([](void *, KernelPatcher &patcher) {
			xePmInstall(patcher);
		});
	},
};
