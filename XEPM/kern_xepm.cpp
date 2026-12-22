//  XEPM: standalone CPU-only XE-PM Lilu plugin for hybrid Alder Lake / Raptor Lake
//  (and Tiger Lake) under XCPM.
//
//  Attribution Notice:
//  This file is a modified derivative work based on XE-PM from JulioNectar's
//  NootedGreen fork (Hackintosh-XPS13Plus-IrisXe-Tahoe @99631db,
//  src/NootedGreen/kern_xepm.cpp), with live idle-table toggling and EPP
//  observations from rodgod-rr's G15PM (Dell-G15-5530-Hackintosh), patch
//  notes from retropineaple (whateverxe-hp-envy-x360, patch 0053), and the
//  offset-independent unique-match scan from yusufklncc's HybridPM
//  (intel-gpu-macos-driver, MIT license).
//  Licensed under the Thou Shalt Not Profit License version 1.0 (see ../LICENSE).
//
//  Modifications in this standalone derivative:
//  - Removed PCI D3hot handling (handled externally, e.g. by S0ixStandby) and
//    removed all vendor/laptop-specific code and file logging.
//  - Active by default when loaded; kill-switch is -xepmoff (debug: -xepmdbg).
//  - Default EPP override is -1 (leave XCPM's 0x80 untouched) to avoid idle
//    power penalty; opt in via xepmepp=0..255 or sysctl debug.xepm.epp.
//  - Energy-efficient turbo off (MSR 0x1FC bit 19) enabled by default; opt out
//    via xepmeet=0.
//  - XCPM C8/C10 idle table fix enabled by default; opt out via xepmcst=0 and
//    toggle live via sudo sysctl -w debug.xepm.cst=0|1.
//  - Publishes status in IORegistry root property XEPMPowerProfile and under
//    sysctl debug.xepm.{hwp,epp,eet_off,cst,route}.
//
//  Applied 20 s after the patcher loads (system up), re-checked at 60 s.
//
//  1. HWP units (hybrid P-cores). XCPM writes IA32_HWP_REQUEST (0x774) max/desired
//     in 100 MHz ratio units (max = TURBO_RATIO_LIMIT, e.g. 44 on i5-12450H). On
//     hybrid P-cores one HWP performance unit is ~78.7 MHz (Linux intel_pstate
//     hybrid scaling factor 78741), so max 44 caps them near 3.40 GHz instead of
//     4.40 GHz. The static XCPM routine inside _xcpm_enable_pstate_ctrs..+0x2000
//     (+0x1140 on macOS 15.8.1, +0x1190 on 26.7.1/2/3, +0x1150 on 27.2.1) takes
//     the target multiplier and writes the local CPU's request; it is located
//     by requiring a unique match of its prologue and +0x168 wrmsr 0x774 site,
//     then routed so after Apple's write the request is rescaled on cores whose
//     highest perf exceeds the requested max (max -> highest,
//     desired -> desired * highest / max).
//  2. EPP (optional). XCPM's frequency vector asks EPP 0x80 (128). Leaving it at
//     -1 preserves 0x80; set xepmepp=N or debug.xepm.epp=N (0..255) to override.
//  3. Energy-efficient turbo off (MSR_POWER_CTL 0x1FC bit 19).
//  4. XCPM idle table (_xcpm_cstate_table): enables C8 (0x40) and C10 (0x60) and
//     disables C3 (0x10), only if the three entries carry exactly those hints.
#include <Headers/kern_api.hpp>
#include <Headers/kern_patcher.hpp>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <kern/thread_call.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>

extern "C" void mp_rendezvous_no_intrs(void (*fn)(void *), void *arg);

static inline uint64_t xpRdmsr(uint32_t m) {
	uint32_t lo, hi;
	asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(m));
	return ((uint64_t)hi << 32) | lo;
}
static inline void xpWrmsr(uint32_t m, uint64_t v) {
	asm volatile("wrmsr" : : "c"(m), "a"((uint32_t)v), "d"((uint32_t)(v >> 32)));
}

static bool gXpApplied = false;
static int gXpHwp = 0, gXpEpp = -1;            // sysctl debug.xepm.hwp / .epp (root)
static int gXpEet = 0, gXpCst = 0, gXpRoute = 0, gXpOffset = -1;   // status
static mach_vm_address_t gXpOrgSetMult = 0, gXpCstPtr = 0;
static bool gXpEetWant = true;   // xepmeet=0 keeps stock MSR_POWER_CTL bit 19
static bool gXpCstWant = true;   // xepmcst=0 keeps XCPM's idle table

// ─── 1/2: XCPM HWP request ───────────────────────────────────────────────────────
static uint64_t xpSetMult(uint64_t mult, uint64_t a1, uint64_t a2, uint64_t a3) {   // only edi is used by Apple
	const uint64_t r = FunctionCast(xpSetMult, gXpOrgSetMult)(mult, a1, a2, a3);
	// XCPM calls this before it enables HWP; the HWP MSRs #GP until IA32_PM_ENABLE bit 0 is set.
	if (gXpHwp && (xpRdmsr(0x770) & 1)) {
		const uint64_t v = xpRdmsr(0x774);
		if (v & (1ULL << 42)) return r;   // package control: leave it alone
		const uint32_t hi = (uint32_t)(xpRdmsr(0x771) & 0xff);
		const uint32_t max = (uint32_t)(v >> 8) & 0xff;
		const uint32_t des = (uint32_t)(v >> 16) & 0xff;
		uint64_t nv = v;
		if (max && hi > max && hi < 0xff) {
			uint32_t d = des ? (des * hi + max / 2) / max : 0;
			if (d > hi) d = hi;
			nv = (nv & ~0xFFFF00ULL) | ((uint64_t)hi << 8) | ((uint64_t)d << 16);
		}
		if (gXpEpp >= 0 && gXpEpp <= 255) {
			nv = (nv & ~0xFF000000ULL) | ((uint64_t)gXpEpp << 24);
		}
		if (nv != v) xpWrmsr(0x774, nv);
	}
	return r;
}

static void xpEppOne(void *) {
	if (gXpEpp < 0 || gXpEpp > 255 || !(xpRdmsr(0x770) & 1)) return;
	const uint64_t v = xpRdmsr(0x774);
	if (v & (1ULL << 42)) return;   // package control: leave it alone
	const uint64_t nv = (v & ~0xFF000000ULL) | ((uint64_t)gXpEpp << 24);
	if (nv != v) xpWrmsr(0x774, nv);
}

// ─── 3: energy-efficient turbo ───────────────────────────────────────────────────
static void xpEetOne(void *) {
	const uint64_t v = xpRdmsr(0x1FC);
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
	gXpEet = (int)((xpRdmsr(0x1FC) >> 19) & 1);
	if (gXpOrgSetMult && !gXpApplied) {
		gXpHwp = 1;   // takes effect at XCPM's next request on each CPU
		gXpApplied = true;
	}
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
	IOLog("XEPM: profile on: HWP rescale %d (route %d), EPP %d, EE turbo off %d (want %d), C8/C10 %d (want %d)\n",
	      gXpHwp, gXpRoute, gXpEpp, gXpEet, gXpEetWant ? 1 : 0, gXpCst, gXpCstWant ? 1 : 0);
}

static int xpEppCtl SYSCTL_HANDLER_ARGS {   // sudo sysctl -w debug.xepm.epp=-1|0..255
	int v = gXpEpp;
	int err = SYSCTL_OUT(req, &v, sizeof(v));
	if (err || !req->newptr) return err;
	if ((err = SYSCTL_IN(req, &v, sizeof(v)))) return err;
	if (v < -1 || v > 255) return EINVAL;
	gXpEpp = v;
	if (v >= 0) mp_rendezvous_no_intrs(xpEppOne, nullptr);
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

static inline bool xpBytesEq(const uint8_t *p, const uint8_t *sig, size_t n) {
	for (size_t i = 0; i < n; i++) if (p[i] != sig[i]) return false;
	return true;
}

SYSCTL_NODE(_debug, OID_AUTO, xepm, CTLFLAG_RW, 0, "XE-PM CPU performance and idle profile");
SYSCTL_INT(_debug_xepm, OID_AUTO, hwp, CTLFLAG_RW, &gXpHwp, 0, "HWP rescale on hybrid P-cores");
SYSCTL_PROC(_debug_xepm, OID_AUTO, epp, CTLTYPE_INT | CTLFLAG_RW, nullptr, 0, xpEppCtl, "I", "EPP override 0..255, -1 = XCPM's");
SYSCTL_INT(_debug_xepm, OID_AUTO, eet_off, CTLFLAG_RD, &gXpEet, 0, "1 = energy-efficient turbo disabled");
SYSCTL_PROC(_debug_xepm, OID_AUTO, cst, CTLTYPE_INT | CTLFLAG_RW, nullptr, 0, xpCstCtl, "I", "1 = C8/C10 on (write 0/1, root)");
SYSCTL_INT(_debug_xepm, OID_AUTO, route, CTLFLAG_RD, &gXpRoute, 0, "1 = routed, 2 = sym missing, 3 = not found, 4 = ambiguous, 5 = route failed");
SYSCTL_INT(_debug_xepm, OID_AUTO, offset, CTLFLAG_RD, &gXpOffset, 0, "matched HWP writer offset from _xcpm_enable_pstate_ctrs (-1 = none)");

void xePmInstall(KernelPatcher &patcher) {
	int e = -1;
	if (PE_parse_boot_argn("xepmepp", &e, sizeof(e)) && e >= 0 && e <= 255) {
		gXpEpp = e;
	}
	int ew = 1;
	if (PE_parse_boot_argn("xepmeet", &ew, sizeof(ew))) {
		gXpEetWant = ew != 0;
	}
	int cw = 1;
	if (PE_parse_boot_argn("xepmcst", &cw, sizeof(cw))) {
		gXpCstWant = cw != 0;
	}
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
	sysctl_register_oid(&sysctl__debug_xepm_epp);
	sysctl_register_oid(&sysctl__debug_xepm_eet_off);
	sysctl_register_oid(&sysctl__debug_xepm_cst);
	sysctl_register_oid(&sysctl__debug_xepm_route);
	sysctl_register_oid(&sysctl__debug_xepm_offset);
	uint64_t dl;
	thread_call_t t20 = thread_call_allocate(xpApply, nullptr);
	thread_call_t t60 = thread_call_allocate(xpApply, nullptr);
	clock_interval_to_deadline(20, kSecondScale, &dl);
	if (t20) thread_call_enter_delayed(t20, dl);
	clock_interval_to_deadline(60, kSecondScale, &dl);
	if (t60) thread_call_enter_delayed(t60, dl);
	IOLog("XEPM: installed, HWP route %d (offset 0x%x), idle table %s, epp %d, eet_want %d, cst_want %d; profile in 20 s\n",
	      gXpRoute, gXpOffset >= 0 ? (unsigned)gXpOffset : 0u, gXpCstPtr ? "found" : "missing", gXpEpp, gXpEetWant ? 1 : 0, gXpCstWant ? 1 : 0);
}
