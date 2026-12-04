# Windows Vivado: LibreSDR dual-PPS mux bitstream

Agent brief for the Windows PC after Vivado 2022.2 is installed. Goal: produce a
LibreSDR bitstream that **wires both** CN1 PPS (**G15**) and front-panel MMCX PPS
(**K18**), with a **runtime AXI mux** (`pps_counter` CTRL[2]), then hand the `.bit`
to Linux for firmware packaging.

## Checklist

- [x] HDL: `pps_counter` dual input (`pps_in` / `pps_in_alt`) + CTRL[2] select + `pps_selected` out
- [x] `boards/libresdr/apply_overlay.py`: both pins in XDC/top/BD; mux → EMIO GPIO 71
- [x] Docs: `docs/LIBRESDR.md` wiring table + this plan
- [x] Run `docker-run.sh --target libresdr --prepare-hdl`; verify prepared `system_constr.xdc` has **both** G15 (`gps_pps_cn1`) and K18 (`gps_pps_mmcx`)
- [x] Run `tools/build-libresdr-hdl.ps1` with Vivado 2022.2; produce `output/libresdr-hdl/system_top.bit`
- [ ] Ship `system_top.bit` + SHA256 + git commit to Linux for `docker --prebuilt-bit` packaging

> **Pin standard:** xc7z020clg400 pins **G15** and **K18** are both bank **35**
> (`IO_*_35`). LibreSDR bank 35 is 3.3 V — use **LVCMOS33** on both. Do **not** use
> LVCMOS25 (fails Vivado DRC `BIVC-1`).

## Goal

Produce `output/libresdr-hdl/system_top.bit` for **LibreSDR / HamGeek XC7Z020** where:

| Port | Pin | Connector | `pps_counter` pin | CTRL[2] |
|---|---|---|---|---|
| `gps_pps_cn1` | G15 | CN1 `EXT_GPIO0` | `pps_in` | `0` (default after reset) |
| `gps_pps_mmcx` | K18 | Front PPS MMCX (`PPS_IN`) | `pps_in_alt` | `1` |

The selected source drives:

- hardware latch / `PPS_SEQ` / `pps_tick` (sample-accurate path)
- `pps_selected` → EMIO GPIO 71 → `/dev/pps0`

**Runtime select** (on device, after boot):

```sh
# MMCX (front panel)
devmem 0x7C460004 32 0x5    # enable|pps_src  (bits 0 and 2)
# CN1
devmem 0x7C460004 32 0x1    # enable only

# Or: /usr/bin/set_pps_source.sh mmcx|cn1  (shipped in rootfs overlay)
# Or: python3 read_counter.py --pps-src mmcx|cn1
```

Default after FPGA reset is **CN1** (`CTRL[2]=0`) so a board with only CN1 wired still
works without a userspace write. Lab MMCX bring-up: set source to `mmcx` once per boot
(init file `/etc/gps-pps-source` or host Python/`devmem`).

Packaging the rootfs/SD image can happen later on the Linux machine with:

```bash
bash docker-run.sh --target libresdr --prebuilt-bit <path-to>/system_top.bit
```

Do **not** flash QSPI in this Windows phase; SD-only artifacts are the target.

## Context (already proven on hardware)

- Board: LibreSDR Rev.5-class (Z7020/AD9363). Schematic: `zynqsdr_rev5.pdf`
  (MMCX → R133/R135 → U25 `SN74AHC1G14` → net `PPS_IN` → **K18**).
- Prior single-pin images listened on **either** G15 **or** K18; switching needed a
  new `.bit`. This mux build keeps both IOB constraints and selects in software.
- Host-centric timing is intended: SDR marks IQ vs PPS; host USB GPS provides NMEA.
  UART on K14/J14 can remain in the design for later.

```mermaid
flowchart LR
  CN1[CN1_G15] --> Mux[pps_counter_mux_CTRL2]
  MMCX[Front_PPS_MMCX] --> Div[R133_R135]
  Div --> U25[U25_AHC14]
  U25 --> K18[FPGA_K18]
  K18 --> Mux
  Mux --> PpsLogic[pps_tick_PPS_SEQ]
  Mux --> Emio[EMIO_pps_gpio_71]
```

## Prerequisites on the Windows PC

- **Vivado 2022.2** under e.g. `C:\Xilinx` (free WebPACK is enough for xc7z020).
- **Docker Desktop (WSL2 backend)** — required for `docker-run.sh --prepare-hdl`.
- **GNU Make**: Vitis HLS bundled make is fine, e.g.
  `C:\Xilinx\Vitis_HLS\2022.2\tps\win64\msys64\mingw64\bin\make.exe`
  (or Cygwin `make.exe`).
- Git + Git Bash (or WSL) to run `bash docker-run.sh`.
- ~50+ GB free for HDL/Vivado build trees.
- Clone: https://github.com/aaknitt/plutoplus-gps-timing.git (fork of lgarrido581; work from repo root).
  Pull the branch that contains the dual-PPS overlay/`pps_counter` mux (e.g. `libresdr-mmcx-pps`).

## Step 1 — Confirm overlay (already in tree; do not revert to single-pin)

`boards/libresdr/apply_overlay.py` must constrain **both** ports and wire the mux:

```python
set_property -dict {PACKAGE_PIN G15 IOSTANDARD LVCMOS33 PULLDOWN TRUE} [get_ports gps_pps_cn1]
set_property -dict {PACKAGE_PIN K18 IOSTANDARD LVCMOS33 PULLDOWN TRUE} [get_ports gps_pps_mmcx]
```

BD: `gps_pps_cn1` → `pps_in`, `gps_pps_mmcx` → `pps_in_alt`, `pps_selected` → `gps_pps_sel` (EMIO).

`hdl/pps_counter/pps_counter.v` must expose `pps_in_alt`, `pps_selected`, and CTRL[2].

**Do not** change Pluto+ F20/MIO9 paths; Pluto ties `pps_in_alt` to GND in
`docker-build-inner.sh`.

## Step 2 — Prepare HDL tree (Docker)

From repo root in Git Bash/WSL:

```bash
# Clean stale single-pin prepare if present
rm -rf output/libresdr-hdl
bash docker-run.sh --target libresdr --prepare-hdl
```

This populates `output/libresdr-hdl/` with pinned PlutoSDR v0.38 + LibreSDR patches +
this repo’s overlay (including the dual-pin XDC and updated `pps_counter.v`).

**Verify before synth:**

```powershell
Select-String -Path output\libresdr-hdl\**\system_constr.xdc -Pattern "gps_pps|K18|G15"
Select-String -Path output\libresdr-hdl\**\pps_counter.v -Pattern "pps_in_alt|pps_selected|ctrl_pps_src"
```

Expect:

- `PACKAGE_PIN G15` on `gps_pps_cn1`
- `PACKAGE_PIN K18` on `gps_pps_mmcx`
- both **LVCMOS33**
- RTL mentions `pps_in_alt` / `pps_selected` / `ctrl_pps_src`

If you still see a lone `gps_pps` port or only one of G15/K18, the tree is stale —
delete `output/libresdr-hdl` and re-run `--prepare-hdl` after `git pull`.

## Step 3 — Synthesize / implement with Vivado 2022.2

```powershell
.\tools\build-libresdr-hdl.ps1 `
  -VivadoRoot C:\Xilinx `
  -MakeExe C:\Xilinx\Vitis_HLS\2022.2\tps\win64\msys64\mingw64\bin\make.exe
```

Adjust `-VivadoRoot` / `-MakeExe` to the actual install paths.

**Success criteria:**

- Exit code 0
- Artifact exists: `output/libresdr-hdl/system_top.bit` (expect ~2+ MB; reject tiny/truncated files)
- Log: `output/libresdr-hdl/windows-vivado-build.log`
- Timing reports under `output/libresdr-hdl/projects/libre/libre.runs/impl_1/` — do **not**
  “fix” LVDS hold by enabling global `Performance_Explore`; follow existing project
  rules in `docs/LIBRESDR.md`

Optional host-side unit check (no Vivado):

```powershell
python hdl/pps_counter/test_tdd_window_model.py
```

## Step 4 — Deliverable / handoff (stop here on Windows)

Copy to the Linux packaging machine:

1. `output/libresdr-hdl/system_top.bit`
2. SHA256 of that file
3. Note of Vivado version + git commit hash of the plutoplus-gps-timing tree used
4. Confirmation that prepared XDC showed **both** G15/`gps_pps_cn1` and K18/`gps_pps_mmcx`

Linux follow-up (out of scope for the Windows agent, but the contract is):

```bash
bash docker-run.sh --target libresdr --prebuilt-bit /path/to/system_top.bit
# then finalize BOOT.bin / SD as already done for v2.0.4 bring-up
```

## Hardware validation notes (for whoever flashes the SD)

- Prefer SD boot; keep a known-good card for recovery.
- Front **PPS MMCX** → GPS 1PPS; common ground. Optional: CN1 pin 1 for the other path.
- After boot, select source before expecting PPS on the unused connector:

  ```sh
  echo mmcx > /etc/gps-pps-source   # optional persist
  set_pps_source.sh mmcx            # or: devmem 0x7C460004 32 0x5
  ```

- Weak ~2.3 V GPS PPS may still fail the **U25** Schmitt path because of **R133/R135**.
  If MMCX center toggles but `/dev/pps0` does not with `mmcx` selected, short/replace
  **R133 with 0 Ω** (lab mod), then retest.
- Pass criteria on device:
  - `devmem 0x7C460004 32` shows bit2 set when MMCX selected
  - `/sys/class/pps/pps0/assert` count climbs on the **selected** path
  - `devmem 0x7C460008 32` → `pps_present` (bit0); bit1 mirrors `pps_src`
  - `devmem 0x7C460018 32` (`PPS_SEQ`) increments ~1 Hz
  - RX `cf-ad9361-lpc` still probes; gated `pluto_ctld` capture still works

## Failure / recovery tips for the Windows agent

- Docker not running → start Docker Desktop; retry `--prepare-hdl`.
- `make` not found → pass a real `-MakeExe` path from Vitis HLS or Cygwin.
- Vivado license / device not installed → install xc7z020 support in Vivado 2022.2.
- Prepare-hdl stale / still single `gps_pps` → delete `output/libresdr-hdl`, `git pull`, re-run.
- Build OOM → close other apps; Vivado for this design wants a roomy machine (16 GB+ RAM preferred).
