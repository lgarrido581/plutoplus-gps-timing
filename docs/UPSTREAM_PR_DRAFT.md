# Upstream PR draft — LibreSDR dual PPS + bring-up fixes

Edit this, then paste into a GitHub PR against
`lgarrido581/plutoplus-gps-timing` (from branch `libresdr-mmcx-pps` on the `aaknitt` fork). Delete this file from the PR branch if you do not want the
draft checked in.

Suggested title: **LibreSDR: dual PPS (CN1 + MMCX), xo_correct/stream fixes, SD bake guards**

---

## Summary

LibreSDR changes for using PPS input: make the front-panel **PPS MMCX** usable without giving up the ability to also feed it in via the CN1 connector. Fix a few boot/stream issues we hit on SD images, and document how to rebuild the FPGA bit on Windows.

---

## Why this exists

On LibreSDR Rev.5 the external MMCX **PPS** jack does **not** land on the pin the published overlay was using.

| Connector | Schematic net | FPGA pin | What old overlay did |
|---|---|---|---|
| CN1 pin 1 (`EXT_GPIO0`) | — | **G15** | This was the only PPS input |
| Front PPS MMCX | `PPS_IN` | **K18** | Not wired |

So a GPS 1PPS into the front MMCX did nothing until you flywire CN1 or rebuild.
We want both connectors available and selectable at runtime.

---

## Changes

### 1. Dual PPS inputs + software select (main FPGA change)

**What:** Wire **both** G15 (CN1) and K18 (MMCX) into `pps_counter`. A register bit picks which one is “live.” That same choice feeds `/dev/pps0`.

**How to switch (after the new bit is flashed):**

```sh
set_pps_source.sh mmcx   # front jack
set_pps_source.sh cn1    # expansion header
# or:  devmem 0x7C460004 32 0x5   # enable + select MMCX
```

**Why:** One bitstream covers both wiring styles. No “CN1-only vs MMCX-only”
rebuild just to move a cable.

**Defaults:** FPGA reset → CN1 (`CTRL[2]=0`). LibreSDR rootfs init defaults to **mmcx** via `/etc/gps-pps-source` so the front jack works out of the box after a full image bake.

**Pluto+:** Unchanged in practice — `pps_in_alt` is tied to GND in the Pluto integrate path.

**Pin note:** Both pins are bank 35 @ 3.3 V → **LVCMOS33**

---

### 2. `xo_correct` should start when PPS works (not just when chrony is happy)

**What:** `S70xocorrect` used to wait for chrony “Leap status: Normal” **and** the PPS latch. It now waits on the **PPS latch only**.

**Why:** Use case where the SDR gets 1PPS without NMEA.  Chrony on the radio never gets leap-normal without on-SDR NMEA,
so `xo_correct` never started even though the sample-clock latch was fine.

---

### 3. Live `XO_LOCKED` on each stream epoch

**What:** `stream_core` re-reads `/run/xo_state` at each epoch start and sets `IQW_F_XO_LOCKED` from that, instead of freezing the value from `stream_start`.

**Why:** Otherwise a client can show `xo=UNLOCKED` for the whole stream even after `xo_correct` has locked. Hosts should trust the iqwire flag, not SSH/`cat` the state file.

---

### 3b. ZMQ `xo_status` (pre-stream wait without SSH)

**What:** `pluto_ctld` gains `xo_status` (optional `sample_rate_hz` prep) that returns parsed
`/run/xo_state` plus the live RX sample rate. Advertised in `ping` `caps`.

**Why:** Clients must lock at the stream rate *before* `stream_start` (the capturing lock
blocks mid-stream re-lock). SSH/`cat` was a lab hack; this is the proper ctl API.

---

### 4. LibreSDR TDD restore so `stream_start` keeps running

**What:** On restore, latch TDD channel 1 **HIGH** for free-run (instead of an “ARMED full-open window”), and disable before re-arm so polarity can go LOW again for PPS-gated capture.

**Why:** Without this, continuous `stream_start` died after ~two DMA blocks on LibreSDR. Continuous IQ streaming needs the DMA sync to stay open after a gated capture.

---

### 5. Safer SD ramdisk baking

**What:** Document + reject non-root `cpio` ownership in `validate_sd.sh`; bake script forces `cpio -R 0:0`.

**Why:** Hand-packed uramdisks with the host user’s UID left `busybox` non-root. Boot then failed to mount `/proc`/`/sys` and USB gadget never bound — looks like “SDR is dead” when it’s just a pack mistake.

---

### 6. Docs + helpers (no binary blob)

- Windows Vivado plan for the dual-PPS mux bit
  (`docs/WINDOWS_MMCX_PPS_BITSTREAM_PLAN.md`)
- `docs/LIBRESDR.md` / SD flash notes updated for dual PPS
- `set_pps_source.sh` + `read_counter.py --pps-src`
- Small ZMQ capture smoke test helper for bring-up

---

## What this is **not**

- **Not** enabling the front **10 MHz** MMCX. That pin (K17) is a different path
  (VCTCXO DAC / lock HDL). This firmware still disciplines via PPS +
  `xo_correction`. The 10 MHz jack stays unsupported here.
- **Not** shipping a prebuilt `.bit`. Reviewers / Windows Vivado still need
  `--prepare-hdl` + synth, then Linux `--prebuilt-bit` packaging.

---

