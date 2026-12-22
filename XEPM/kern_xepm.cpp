//  XEPM: standalone CPU-only XE-PM Lilu plugin for hybrid Alder Lake / Raptor Lake
//  (and Tiger Lake) under XCPM.
//
//  Attribution Notice:
//  This file is a modified derivative work based on XE-PM from JulioNectar's
//  NootedGreen fork (Hackintosh-XPS13Plus-IrisXe-Tahoe @99631db,
//  src/NootedGreen/kern_xepm.cpp), with live idle-table toggling and EPP
//  observations from rodgod-rr's G15PM (Dell-G15-5530-Hackintosh), patch
//  notes from retropineaple (whateverxe-hp-envy-x360, patch 0053), and the
//  offset-independent unique-match scan, Package_Control (bit 42) handling,
//  _rdmsr_carefully guards, and diagnostic ideas from yusufklncc's HybridPM
//  (intel-gpu-macos-driver, MIT license, incl. PR #13/#17).
//  Licensed under the Thou Shalt Not Profit License version 1.0 (see ../LICENSE).
//
//  Modifications in this standalone derivative:
//  - Removed PCI D3hot handling (handled externally, e.g. by S0ixStandby) and
//    removed all vendor/laptop-specific code and file logging.
//  - Active by default when loaded; kill-switch is -xepmoff (debug: -xepmdbg).
//  - Handles laptop SMBIOSes (e.g. MacBookPro16,2) where XCPM sets
//    IA32_HWP_REQUEST bit 42 (Package_Control) and writes IA32_HWP_REQUEST_PKG
//    (0x772): clears bit 42 and bits 63:59, seeds low 32 bits from 0x772 if
//    needed, applies per-core HWP rescale on P-cores (clamping E-cores to hi),
//    and applies immediately across all CPUs at 20 s / 60 s and on sysctl writes.
//  - Default EPP override is -1 (leave XCPM's 0x80 untouched) to avoid idle
//    power penalty; opt in via xepmepp=0..255 or sysctl debug.xepm.epp.
//  - Optional autonomous mode (desired = 0): default 0, toggle via xepmauto=1
//    or live via sudo sysctl -w debug.xepm.autonomous=0|1.
//  - Energy-efficient turbo off (MSR 0x1FC bit 19) enabled by default; opt out
//    via xepmeet=0.
//  - XCPM C8/C10 idle table fix enabled by default; opt out via xepmcst=0 and
//    toggle live via sudo sysctl -w debug.xepm.cst=0|1.
//  - Publishes status in IORegistry root property XEPMPowerProfile and under
//    sysctl debug.xepm.{hwp,autonomous,epp,eet_off,cst,route,offset,diag}.
#include <Headers/kern_api.hpp>
#include <Headers/kern_patcher.hpp>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <kern/thread_call.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>

extern "C" void mp_rendezvous_no_intrs(void (*fn)(void *), void *arg);

using CpuNumberFn = int (*)();
using RdmsrCarefullyFn = int (*)(uint32_t, uint32_t *, uint32_t *);
static CpuNumberFn gCpuNumber = nullptr;
static RdmsrCarefullyFn gRdmsrCarefully = nullptr;

static inline uint64_t xpRdmsr(uint32_t m) {
	uint32_t lo, hi;
	asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(m));
	return ((uint64_t)hi << 32) | lo;
}
static inline void xpWrmsr(uint32_t m, uint64_t v) {
	asm volatile("wrmsr" : : "c"(m), "a"((uint32_t)v), "d"((uint32_t)(v >> 32)));
}
static inline bool xpRdmsrSafe(uint32_t m, uint64_t &out) {
	if (gRdmsrCarefully) {
		uint32_t lo = 0, hi = 0;
		if (gRdmsrCarefully(m, &lo, &hi) != 0) {
			out = 0;
			return false;
		}
		out = ((uint64_t)hi << 32) | lo;
		return true;
	}
	out = xpRdmsr(m);
	return true;
}
static inline uint32_t xpCpuidEax(uint32_t leaf) {
	uint32_t a, b, c, d;
	asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(leaf), "c"(0));
	return a;
}

static bool gXpApplied = false;
static int gXpHwp = 0, gXpAuto = 0, gXpEpp = -1;            // sysctl debug.xepm.hwp / .autonomous / .epp
static int gXpEet = 0, gXpCst = 0, gXpRoute = 0, gXpOffset = -1;   // status
static mach_vm_address_t gXpOrgSetMult = 0, gXpCstPtr = 0;
static bool gXpEetWant = true;   // xepmeet=0 keeps stock MSR_POWER_CTL bit 19
static bool gXpCstWant = true;   // xepmcst=0 keeps XCPM's idle table

// Telemetry counters for debug.xepm.diag
static volatile uint32_t gStatCalls = 0;
static volatile uint32_t gStatWrites = 0;
static volatile uint32_t gStatPkgCleared = 0;
static volatile uint32_t gStatSkipHwpOff = 0;
static volatile uint32_t gStatNoScale = 0;
static volatile uint64_t gLastBefore774 = 0;
static volatile uint64_t gLastAfter774 = 0;
static volatile uint64_t gLast771 = 0;
static volatile uint64_t gLast772 = 0;

static constexpr int kMaxDiagCpus = 32;
struct XpCpuSnap {
	uint64_t hwpCap, hwpReq, perfStat;
	uint8_t type, valid;
};
static XpCpuSnap gSnap[kMaxDiagCpus];
static IOLock *gDiagLock = nullptr;
static char gDiagBuf[2048];

// ─── 1/2: XCPM HWP request ───────────────────────────────────────────────────────
static void xpConvertHwpOne(void *) {
	if (!gXpHwp && !gXpAuto && gXpEpp < 0) return;
	uint64_t pm = 0;
	// XCPM calls xpSetMult before it enables HWP; the HWP MSRs #GP until IA32_PM_ENABLE bit 0 is set.
	if (!xpRdmsrSafe(0x770, pm) || !(pm & 1)) {
		__sync_fetch_and_add(&gStatSkipHwpOff, 1);
		return;
	}
	uint64_t v = 0, cap = 0;
	if (!xpRdmsrSafe(0x774, v) || !xpRdmsrSafe(0x771, cap)) return;
	uint64_t nv = v;
	// On laptop SMBIOSes (e.g. MacBookPro16,2), XCPM sets IA32_HWP_REQUEST bit 42 (Package_Control)
	// and places the request in IA32_HWP_REQUEST_PKG (0x772). Switch this logical CPU to per-core
	// control (bit 42 = 0, valid bits 63:59 = 0), seeding the low 32 bits from 0x772 if needed.
	uint64_t pkg = 0;
	if (nv & (1ULL << 42)) {
		__sync_fetch_and_add(&gStatPkgCleared, 1);
		nv &= ~((1ULL << 42) | 0xF800000000000000ULL);
		if (xpRdmsrSafe(0x772, pkg)) {
			gLast772 = pkg;
			if ((nv & 0xFFFFULL) == 0) {
				nv = (nv & ~0xFFFFFFFFULL) | (pkg & 0xFFFFFFFFULL);
			}
		}
	}
	const uint32_t hi = (uint32_t)(cap & 0xff);
	const uint32_t ctype = xpCpuidEax(0x1A) >> 24;   // 0x40 = P-core (Core), 0x20 = E-core (Atom)
	if (gXpHwp && hi && hi < 0xff) {
		const uint32_t max = (uint32_t)(nv >> 8) & 0xff;
		const uint32_t des = (uint32_t)(nv >> 16) & 0xff;
		if (ctype == 0x20) {
			// E-cores already count in 100 MHz units; clamp max/desired if XCPM wrote a P-core ceiling.
			if (max > hi) {
				uint32_t d = des > hi ? hi : des;
				nv = (nv & ~0xFFFF00ULL) | ((uint64_t)hi << 8) | ((uint64_t)d << 16);
			}
		} else if (max && hi > max) {
			// Hybrid P-cores (~78.7 MHz/unit): rescale max -> highest, desired -> desired * highest / max.
			uint32_t d = des ? (des * hi + max / 2) / max : 0;
			if (d > hi) d = hi;
			nv = (nv & ~0xFFFF00ULL) | ((uint64_t)hi << 8) | ((uint64_t)d << 16);
		} else {
			__sync_fetch_and_add(&gStatNoScale, 1);
		}
	}
	if (gXpAuto) nv &= ~0xFF0000ULL;   // autonomous: desired = 0
	if (gXpEpp >= 0 && gXpEpp <= 255) {
		nv = (nv & ~0xFF000000ULL) | ((uint64_t)gXpEpp << 24);
	}
	gLastBefore774 = v;
	gLastAfter774 = nv;
	gLast771 = cap;
	if (nv != v) {
		xpWrmsr(0x774, nv);
		__sync_fetch_and_add(&gStatWrites, 1);
	}
}

static uint64_t xpSetMult(uint64_t mult, uint64_t a1, uint64_t a2, uint64_t a3) {   // only edi is used by Apple
	const uint64_t r = FunctionCast(xpSetMult, gXpOrgSetMult)(mult, a1, a2, a3);
	__sync_fetch_and_add(&gStatCalls, 1);
	if (gXpApplied) xpConvertHwpOne(nullptr);
	return r;
}

// ─── 3: energy-efficient turbo ───────────────────────────────────────────────────
static void xpEetOne(void *) {
	uint64_t v = 0;
	if (!xpRdmsrSafe(0x1FC, v)) return;
	if (!(v & (1ULL << 19))) xpWrmsr(0x1FC, v | (1ULL << 19));
}

// ─── 4: XCPM idle table ──────────────────────────────────────────────────────────
// on = C8/C10 enabled, C3 disabled; !on = XCPM's own table back.
// Returns 1 (fix on), 0 (stock), 2-4 (errors).
static int xpCstSet(bool on) {
	uint8_t *tab = gXpCstPtr ? *reinterpret_cast<uint8_t **>(gXpCstPtr) : nullptr;
	if (!tab) return 2;
	auto hint = [&](int i) { return *reinterpret_cast<volatile uint32_t *>(tab + i * 24 + 4); };
	auto en = [&](int i) { return reinterpret_cast<volatile uint32_t *>(tab + i * 24 + 8); };
	if (hint(0) != 0x60 || hint(2) != 0x40 || hint(6) != 0x10) return 3;
	const uint32_t want = on ? 1 : 0;
	if (*en(0) == want && *en(2) == want && *en(6) == !want) return on ? 1 : 0;
	if (MachInfo::setKernelWriting(true, KernelPatcher::kernelWriteLock) != KERN_SUCCESS) return 4;
	*en(0) = want; *en(2) = want; *en(6) = !want;
	MachInfo::setKernelWriting(false, KernelPatcher::kernelWriteLock);
	return on ? 1 : 0;
}
static int xpCstFix() { return xpCstSet(gXpCstWant); }

static void xpApply(thread_call_param_t, thread_call_param_t) {
	gXpCst = xpCstFix();
	if (gXpEetWant && !gXpEet) mp_rendezvous_no_intrs(xpEetOne, nullptr);
	uint64_t pctl = 0;
	gXpEet = xpRdmsrSafe(0x1FC, pctl) ? (int)((pctl >> 19) & 1) : 0;
	if (gXpOrgSetMult && !gXpApplied) {
		gXpHwp = 1;
		gXpApplied = true;
	}
	if (gXpApplied) mp_rendezvous_no_intrs(xpConvertHwpOne, nullptr);
	uint64_t st[] {
		1,
		(uint64_t)gXpHwp,
		(uint64_t)gXpRoute,
		(uint64_t)(int64_t)gXpEpp,
		(uint64_t)gXpEet,
		(uint64_t)gXpCst
	};
	if (IORegistryEntry *root = IORegistryEntry::getRegistryRoot()) {
		root->setProperty("XEPMPowerProfile", st, sizeof(st));
	}
	IOLog("XEPM: profile on: HWP %d (route %d offset 0x%x), auto %d, EPP %d, EE turbo off %d (want %d), C8/C10 %d (want %d), pkgClr %u, writes %u\n",
	      gXpHwp, gXpRoute, gXpOffset >= 0 ? (unsigned)gXpOffset : 0u, gXpAuto, gXpEpp,
	      gXpEet, gXpEetWant ? 1 : 0, gXpCst, gXpCstWant ? 1 : 0,
	      gStatPkgCleared, gStatWrites);
}

static int xpHwpCtl SYSCTL_HANDLER_ARGS {
	int v = gXpHwp;
	int err = SYSCTL_OUT(req, &v, sizeof(v));
	if (err || !req->newptr) return err;
	if ((err = SYSCTL_IN(req, &v, sizeof(v)))) return err;
	gXpHwp = v != 0;
	if (gXpApplied && gXpHwp) mp_rendezvous_no_intrs(xpConvertHwpOne, nullptr);
	return 0;
}

static int xpAutoCtl SYSCTL_HANDLER_ARGS {
	int v = gXpAuto;
	int err = SYSCTL_OUT(req, &v, sizeof(v));
	if (err || !req->newptr) return err;
	if ((err = SYSCTL_IN(req, &v, sizeof(v)))) return err;
	gXpAuto = v != 0;
	if (gXpApplied) mp_rendezvous_no_intrs(xpConvertHwpOne, nullptr);
	return 0;
}

static int xpEppCtl SYSCTL_HANDLER_ARGS {   // sudo sysctl -w debug.xepm.epp=-1|0..255
	int v = gXpEpp;
	int err = SYSCTL_OUT(req, &v, sizeof(v));
	if (err || !req->newptr) return err;
	if ((err = SYSCTL_IN(req, &v, sizeof(v)))) return err;
	if (v < -1 || v > 255) return EINVAL;
	gXpEpp = v;
	if (gXpApplied && v >= 0) mp_rendezvous_no_intrs(xpConvertHwpOne, nullptr);
	return 0;
}

static int xpCstCtl SYSCTL_HANDLER_ARGS {   // sudo sysctl -w debug.xepm.cst=0|1 (live)
	int v = gXpCst;
	int err = SYSCTL_OUT(req, &v, sizeof(v));
	if (err || !req->newptr) return err;
	if ((err = SYSCTL_IN(req, &v, sizeof(v)))) return err;
	gXpCstWant = v != 0;
	gXpCst = xpCstSet(gXpCstWant);
	return gXpCst >= 2 ? EIO : 0;
}

static void xpSnapOne(void *) {
	if (!gCpuNumber) return;
	const int c = gCpuNumber();
	if (c < 0 || c >= kMaxDiagCpus) return;
	auto &s = gSnap[c];
	s.type = (uint8_t)(xpCpuidEax(0x1A) >> 24);
	uint64_t pm = 0;
	if (xpRdmsrSafe(0x770, pm) && (pm & 1)) {
		xpRdmsrSafe(0x771, s.hwpCap);
		xpRdmsrSafe(0x774, s.hwpReq);
	} else {
		s.hwpCap = 0;
		s.hwpReq = 0;
	}
	xpRdmsrSafe(0x198, s.perfStat);
	s.valid = 1;
}

static int xpDiagCtl SYSCTL_HANDLER_ARGS {
	if (!gDiagLock) return ENODEV;
	IOLockLock(gDiagLock);
	bzero(gSnap, sizeof(gSnap));
	mp_rendezvous_no_intrs(xpSnapOne, nullptr);

	uint64_t m770 = 0, m772 = 0, m777 = 0, mCE = 0, m1AD = 0, m1AE = 0, m1A0 = 0, m1FC = 0, m606 = 0, m610 = 0, m64F = 0;
	xpRdmsrSafe(0x770, m770);
	xpRdmsrSafe(0x772, m772);
	xpRdmsrSafe(0x777, m777);
	xpRdmsrSafe(0xCE, mCE);
	xpRdmsrSafe(0x1AD, m1AD);
	xpRdmsrSafe(0x1AE, m1AE);
	xpRdmsrSafe(0x1A0, m1A0);
	xpRdmsrSafe(0x1FC, m1FC);
	xpRdmsrSafe(0x606, m606);
	xpRdmsrSafe(0x610, m610);
	xpRdmsrSafe(0x64F, m64F);

	const uint32_t pshift = (uint32_t)(m606 & 0xf);
	const uint32_t pl1w = (uint32_t)((m610 & 0x7fffULL) >> pshift);
	const uint32_t pl2w = (uint32_t)(((m610 >> 32) & 0x7fffULL) >> pshift);

	size_t n = 0;
	auto add = [&](int k) {
		if (k > 0) n = n + (size_t)k < sizeof(gDiagBuf) ? n + (size_t)k : sizeof(gDiagBuf) - 1;
	};
	add(snprintf(gDiagBuf + n, sizeof(gDiagBuf) - n,
	             "calls=%u writes=%u pkgClr=%u skipOff=%u noScale=%u rdmsrSafe=%d\n",
	             gStatCalls, gStatWrites, gStatPkgCleared, gStatSkipHwpOff, gStatNoScale, gRdmsrCarefully ? 1 : 0));
	add(snprintf(gDiagBuf + n, sizeof(gDiagBuf) - n,
	             "last: before774=0x%016llx after774=0x%016llx cap771=0x%016llx pkg772=0x%016llx\n",
	             (unsigned long long)gLastBefore774, (unsigned long long)gLastAfter774,
	             (unsigned long long)gLast771, (unsigned long long)gLast772));
	add(snprintf(gDiagBuf + n, sizeof(gDiagBuf) - n,
	             "MSR: 770=0x%llx 772=0x%016llx 777=0x%llx CE=0x%016llx 1A0=0x%llx 1FC=0x%llx\n",
	             (unsigned long long)m770, (unsigned long long)m772, (unsigned long long)m777,
	             (unsigned long long)mCE, (unsigned long long)m1A0, (unsigned long long)m1FC));
	add(snprintf(gDiagBuf + n, sizeof(gDiagBuf) - n,
	             "MSR: 1AD=0x%016llx 1AE=0x%016llx 610=0x%016llx(PL1=%uW/%s PL2=%uW/%s lock=%u) 64F=0x%llx\n",
	             (unsigned long long)m1AD, (unsigned long long)m1AE, (unsigned long long)m610,
	             pl1w, (m610 >> 15) & 1 ? "on" : "off",
	             pl2w, (m610 >> 47) & 1 ? "on" : "off",
	             (unsigned)((m610 >> 63) & 1), (unsigned long long)m64F));
	for (int c = 0; c < kMaxDiagCpus; c++) {
		const auto &s = gSnap[c];
		if (!s.valid) continue;
		const char t = s.type == 0x40 ? 'P' : (s.type == 0x20 ? 'E' : '?');
		add(snprintf(gDiagBuf + n, sizeof(gDiagBuf) - n,
		             "cpu%02d(%c): cap=%u/%u/%u req=%u/%u/%u epp=%u pkg=%u cur=%u\n",
		             c, t,
		             (unsigned)((s.hwpCap >> 24) & 0xff), (unsigned)((s.hwpCap >> 8) & 0xff), (unsigned)(s.hwpCap & 0xff),
		             (unsigned)(s.hwpReq & 0xff), (unsigned)((s.hwpReq >> 8) & 0xff), (unsigned)((s.hwpReq >> 16) & 0xff),
		             (unsigned)((s.hwpReq >> 24) & 0xff), (unsigned)((s.hwpReq >> 42) & 1),
		             (unsigned)((s.perfStat >> 8) & 0xff)));
	}
	gDiagBuf[n] = '\0';
	int err = SYSCTL_OUT(req, gDiagBuf, n + 1);
	IOLockUnlock(gDiagLock);
	return err;
}

static inline bool xpBytesEq(const uint8_t *p, const uint8_t *sig, size_t n) {
	for (size_t i = 0; i < n; i++) if (p[i] != sig[i]) return false;
	return true;
}

SYSCTL_NODE(_debug, OID_AUTO, xepm, CTLFLAG_RW, 0, "XE-PM CPU performance and idle profile");
SYSCTL_PROC(_debug_xepm, OID_AUTO, hwp, CTLTYPE_INT | CTLFLAG_RW, nullptr, 0, xpHwpCtl, "I", "HWP rescale on hybrid P-cores");
SYSCTL_PROC(_debug_xepm, OID_AUTO, autonomous, CTLTYPE_INT | CTLFLAG_RW, nullptr, 0, xpAutoCtl, "I", "1 = desired 0 (autonomous HWP)");
SYSCTL_PROC(_debug_xepm, OID_AUTO, epp, CTLTYPE_INT | CTLFLAG_RW, nullptr, 0, xpEppCtl, "I", "EPP override 0..255, -1 = XCPM's");
SYSCTL_INT(_debug_xepm, OID_AUTO, eet_off, CTLFLAG_RD, &gXpEet, 0, "1 = energy-efficient turbo disabled");
SYSCTL_PROC(_debug_xepm, OID_AUTO, cst, CTLTYPE_INT | CTLFLAG_RW, nullptr, 0, xpCstCtl, "I", "1 = C8/C10 on (write 0/1, root)");
SYSCTL_INT(_debug_xepm, OID_AUTO, route, CTLFLAG_RD, &gXpRoute, 0, "1 = routed, 2 = sym missing, 3 = not found, 4 = ambiguous, 5 = route failed");
SYSCTL_INT(_debug_xepm, OID_AUTO, offset, CTLFLAG_RD, &gXpOffset, 0, "matched HWP writer offset from _xcpm_enable_pstate_ctrs (-1 = none)");
SYSCTL_PROC(_debug_xepm, OID_AUTO, diag, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY, nullptr, 0, xpDiagCtl, "A", "read-only HWP/turbo/power MSR diagnostics");

void xePmInstall(KernelPatcher &patcher) {
	int e = -1;
	if (PE_parse_boot_argn("xepmepp", &e, sizeof(e)) && e >= 0 && e <= 255) {
		gXpEpp = e;
	}
	int au = 0;
	if (PE_parse_boot_argn("xepmauto", &au, sizeof(au))) {
		gXpAuto = au != 0;
	}
	int ew = 1;
	if (PE_parse_boot_argn("xepmeet", &ew, sizeof(ew))) {
		gXpEetWant = ew != 0;
	}
	int cw = 1;
	if (PE_parse_boot_argn("xepmcst", &cw, sizeof(cw))) {
		gXpCstWant = cw != 0;
	}
	gDiagLock = IOLockAlloc();
	gCpuNumber = reinterpret_cast<CpuNumberFn>(patcher.solveSymbol(KernelPatcher::KernelID, "_cpu_number"));
	patcher.clearError();
	gRdmsrCarefully = reinterpret_cast<RdmsrCarefullyFn>(patcher.solveSymbol(KernelPatcher::KernelID, "_rdmsr_carefully"));
	patcher.clearError();
	gXpCstPtr = patcher.solveSymbol(KernelPatcher::KernelID, "_xcpm_cstate_table");
	patcher.clearError();
	const mach_vm_address_t base = patcher.solveSymbol(KernelPatcher::KernelID, "_xcpm_enable_pstate_ctrs");
	patcher.clearError();
	if (base) {
		static const uint8_t pro[] = {0x55, 0x48, 0x89, 0xE5, 0x53, 0x50, 0x89, 0xFB};   // push rbp; mov rbp,rsp; push rbx; push rax; mov ebx,edi
		static const uint8_t wr[] = {0x89, 0xF8, 0xC1, 0xEA, 0x18, 0xB9, 0x74, 0x07, 0x00, 0x00, 0x0F, 0x30};   // +0x168: ...; mov ecx,0x774; wrmsr
		mach_vm_address_t fn = 0;
		int matches = 0;
		for (mach_vm_address_t a = base; a < base + 0x2000; a++) {
			auto *p = reinterpret_cast<const uint8_t *>(a);
			if (xpBytesEq(p, pro, sizeof(pro)) && xpBytesEq(p + 0x168, wr, sizeof(wr))) {
				fn = a;
				matches++;
			}
		}
		if (matches == 1) {
			gXpOffset = (int)(fn - base);
			gXpOrgSetMult = patcher.routeFunction(fn, reinterpret_cast<mach_vm_address_t>(xpSetMult), true);
			if (patcher.getError() != KernelPatcher::Error::NoError) {
				gXpOrgSetMult = 0;
				patcher.clearError();
				gXpRoute = 5;
			} else {
				gXpRoute = gXpOrgSetMult ? 1 : 5;
			}
		} else {
			gXpRoute = matches ? 4 : 3;
		}
	} else {
		gXpRoute = 2;
	}
	sysctl_register_oid(&sysctl__debug_xepm);
	sysctl_register_oid(&sysctl__debug_xepm_hwp);
	sysctl_register_oid(&sysctl__debug_xepm_autonomous);
	sysctl_register_oid(&sysctl__debug_xepm_epp);
	sysctl_register_oid(&sysctl__debug_xepm_eet_off);
	sysctl_register_oid(&sysctl__debug_xepm_cst);
	sysctl_register_oid(&sysctl__debug_xepm_route);
	sysctl_register_oid(&sysctl__debug_xepm_offset);
	sysctl_register_oid(&sysctl__debug_xepm_diag);
	uint64_t dl;
	thread_call_t t20 = thread_call_allocate(xpApply, nullptr);
	thread_call_t t60 = thread_call_allocate(xpApply, nullptr);
	clock_interval_to_deadline(20, kSecondScale, &dl);
	if (t20) thread_call_enter_delayed(t20, dl);
	clock_interval_to_deadline(60, kSecondScale, &dl);
	if (t60) thread_call_enter_delayed(t60, dl);
	IOLog("XEPM: installed, HWP route %d (offset 0x%x), idle table %s, auto %d, epp %d, eet_want %d, cst_want %d, rdmsrSafe %d; profile in 20 s\n",
	      gXpRoute, gXpOffset >= 0 ? (unsigned)gXpOffset : 0u, gXpCstPtr ? "found" : "missing",
	      gXpAuto, gXpEpp, gXpEetWant ? 1 : 0, gXpCstWant ? 1 : 0, gRdmsrCarefully ? 1 : 0);
}
