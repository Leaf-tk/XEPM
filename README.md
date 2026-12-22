# XEPM

Standalone CPU-only **XE-PM** Lilu plugin for hybrid Intel Alder Lake / Raptor Lake (and Tiger Lake) laptops running macOS under XCPM (including macOS Tahoe `26.7.x`).

## What it does

Active automatically when loaded (no boot-arg required). Applied 20 seconds after patcher load and re-checked at 60 seconds:

1. **Hybrid P-core HWP unit rescale** — Scans `[_xcpm_enable_pstate_ctrs, +0x2000)` for a unique match of the static XCPM request-writer prologue and `+0x168` `wrmsr 0x774` site (`+0x1140` on macOS `15.8.1`/`15.8.4`, `+0x1190` on `26.7.1/2/3`, `+0x1150` on `27.2.1`) and rescales `IA32_HWP_REQUEST` (`0x774`) `max` / `desired` from XCPM's 100 MHz units to the P-core's real HWP highest performance (`~78.7 MHz/unit`), while clamping E-cores to their hardware `highest`. On laptop SMBIOSes such as `MacBookPro16,2` where XCPM sets `IA32_HWP_REQUEST` bit 42 (`Package_Control`) and writes `IA32_HWP_REQUEST_PKG` (`0x772`), clears bit 42 and bits `63:59` (seeding the low 32 bits from `0x772` when needed) and applies immediately across all CPUs at 20 s / 60 s and on runtime `sysctl` writes.
2. **Optional autonomous mode (`desired = 0`)** — Default `0`; opt in via `xepmauto=1` or `sudo sysctl -w debug.xepm.autonomous=1`.
3. **Optional EPP override** — Leaves XCPM's EPP (`0x80` = 128) untouched by default (`-1`) to avoid the idle power overhead measured with fixed EPP `0`. Override with `xepmepp=0..255` or live via `sudo sysctl -w debug.xepm.epp=N`.
4. **Energy-efficient turbo off** — Sets `MSR_POWER_CTL` (`0x1FC`) bit 19 (opt out with `xepmeet=0`).
5. **XCPM idle table fix** — Enables C8 (`0x40`) and C10 (`0x60`) and disables C3 (`0x10`) in `_xcpm_cstate_table` only when the three entry hints match exactly (opt out with `xepmcst=0`, toggle live via `sudo sysctl -w debug.xepm.cst=0|1`).

PCI D3hot handling is intentionally omitted so it does not overlap with dedicated power/sleep kexts (such as `S0ixStandby`).

## Boot arguments

| Boot-arg | Effect |
|---|---|
| *(none)* | Enabled by default: HWP rescale on, EPP `-1` (XCPM stock), EE turbo off, C8/C10 fix on |
| `-xepmoff` | Disable the entire plugin |
| `-xepmdbg` | Enable Lilu debug flag |
| `xepmepp=0..255` | Override HWP EPP (default `-1` = keep XCPM's `0x80`) |
| `xepmauto=1` | Enable autonomous HWP (`desired = 0`; default `0`) |
| `xepmeet=0` | Keep stock `MSR_POWER_CTL` (`0x1FC`) bit 19 |
| `xepmcst=0` | Keep XCPM's stock idle table (can still toggle live via `sysctl`) |

## Verification

```bash
sysctl debug.xepm
sysctl debug.xepm.diag
ioreg -rd1 -c IOService | grep XEPMPowerProfile
log show --predicate 'eventMessage contains "XEPM:"' --last 5m
```

- `debug.xepm.route`: `1` = HWP route installed, `2` = symbol missing, `3` = signature not found, `4` = ambiguous match (skipped), `5` = route failed.
- `debug.xepm.offset`: matched byte offset from `_xcpm_enable_pstate_ctrs` (e.g. `4416` = `0x1140` on macOS `15.8.1`, `4496` = `0x1190` on `26.7.x`; `-1` = none).
- `debug.xepm.cst`: `1` = C8/C10 enabled & C3 disabled, `0` = stock idle table, `2-4` = error.
- `XEPMPowerProfile`: 6 `uint64_t` values `[active, hwp, route, epp, eet_off, cst]`.

## Build

Requires `MacKernelSDK` and `Lilu.kext/Contents/Resources` under `./deps` (or `DEPS=/path`):

```bash
bash build.sh out
```

GitHub Actions (`.github/workflows/build.yml`) builds and uploads `XEPM-1.0.2-Release.zip` and `SHA256SUMS` on `macos-15-intel`.

## License & Attribution

Licensed under the **Thou Shalt Not Profit License version 1.0 (TSNPL 1.0)** — see [`LICENSE`](LICENSE).

**Attribution Notice:** This repository is a modified, non-profit derivative work based on:
- **JulioNectar** — XE-PM in `Hackintosh-XPS13Plus-IrisXe-Tahoe` (`@99631db`, `src/NootedGreen/kern_xepm.cpp`)
- **rodgod-rr** — standalone Lilu plugin packaging, live C-state sysctl toggle, and EPP power measurements in [`Dell-G15-5530-Hackintosh`](https://github.com/rodgod-rr/Dell-G15-5530-Hackintosh) (`G15PM`)
- **retropineaple** — XE-PM adaptation notes in [`whateverxe-hp-envy-x360`](https://github.com/retropineaple/whateverxe-hp-envy-x360) (patch `0053`)
- **yusufklncc** — offset-independent unique-match scan across macOS 15/26/27 in [`intel-gpu-macos-driver`](https://github.com/yusufklncc/intel-gpu-macos-driver) (`HybridPM`, MIT license)
