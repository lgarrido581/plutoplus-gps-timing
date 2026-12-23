# LibreSDR build and bring-up

The `libresdr` target ports the GPS timing stack to the LibreSDR Rev.5
(XC7Z020/AD936x). It does not replace the default Pluto+ target.

> This target is intentionally SD-card-only during bring-up. Do not install it
> in QSPI until the complete checklist below passes on your board.

## Wiring

Bank 35 is powered at 3.3 V LVCMOS. Both PPS connectors are constrained; software
selects which feeds `pps_counter` and `/dev/pps0` (`pps_counter` CTRL[2]).

| GPS signal | LibreSDR signal | Zynq pin | Port | CTRL[2] | I/O standard |
|---|---|---|---|---|---|
| PPS (CN1) | `EXT_GPIO0` | G15 (bank 35) | `gps_pps_cn1` → `pps_in` | `0` (reset default) | LVCMOS33 |
| PPS (MMCX) | Front PPS MMCX (`PPS_IN`) | K18 (bank 35) | `gps_pps_mmcx` → `pps_in_alt` | `1` | LVCMOS33 |
| TX | `EXT_GPIO1` | K14 (bank 35) | UART RX | — | LVCMOS33 |
| RX (optional) | `EXT_GPIO2` | J14 (bank 35) | UART TX | — | LVCMOS33 |
| Ground | GND | — | — | — | — |

MMCX path: R133/R135 → U25 (`SN74AHC1G14`) → `PPS_IN` (K18). G15 and K18 are
both bank 35 — use **LVCMOS33**, not LVCMOS25. Select source at runtime:

```sh
set_pps_source.sh mmcx   # or cn1; persists via /etc/gps-pps-source when present
# equivalent: devmem 0x7C460004 32 0x5   # enable|pps_src for MMCX
```

Rebuild the bitstream after this overlay change (`--prepare-hdl`, then Vivado).
A previously packaged `system_top.bit` still has only the CN1 PPS pin.

GPS TX crosses to the radio's RX. K14/J14 are reclaimed from the reference
design's expansion SPI interface; that SPI interface is unavailable in this
target. Use 3.3 V TTL UART on the expansion header, never RS-232 or 5 V logic.

## Windows prerequisites

- Docker Desktop using WSL2.
- Vivado 2022.2 installed natively, normally below `C:\Xilinx`.
- GNU Make for Windows. The Make bundled with Vitis HLS works; Cygwin `make`
  is also supported by ADI's HDL build.
- A FAT32-formatted SD card.

## Build

Run the Linux/Docker commands from WSL2 or Git Bash at the repository root.

### 1. Export the prepared HDL source

```sh
bash docker-run.sh --target libresdr --prepare-hdl
```

This pins and combines PlutoSDR v0.38, the LibreSDR port, and this repository's
GPS HDL overlay under `output/libresdr-hdl/`.

### 2. Build the FPGA image on Windows

```powershell
.\tools\build-libresdr-hdl.ps1 `
  -VivadoRoot C:\Xilinx `
  -MakeExe C:\Xilinx\Vitis_HLS\2022.2\tps\win64\msys64\mingw64\bin\make.exe
```

Alternatively, pass a Cygwin installation such as
`-MakeExe C:\cygwin64\bin\make.exe`.

The result is `output/libresdr-hdl/system_top.bit`.

The build uses `libresdr_lvds_timing.xdc` to constrain the source-synchronous
AD9361 receive interface at its maximum 245.76 MHz 2R2T clock. ADI's published
0.25 ns to 1.25 ns clock-to-data limits are applied on both DDR edges with an
explicit zero-inter-signal-PCB-skew assumption. FPGA input delay and lane skew
also have explicit routing budgets.

Linux calibrates the AD9361 clock/data delay and FPGA IDELAY taps before it
registers the RX IIO device. Static hold analysis at the bitstream reset tap
therefore does not represent the operating link. Only those external-input to
RX-IDDR hold paths are excepted; their replacement acceptance check is the
mandatory runtime PRBS matrix in `verify_lvds.sh`. All internal hold and setup
paths remain timed. A post-route Tcl guard rejects missing, unconstrained,
non-finite, or failing constraints. Reports are written below
`output/libresdr-hdl/projects/libre/libre.runs/impl_1/`:

- `libresdr_lvds_setup.rpt`
- `libresdr_lvds_hold.rpt`
- `libresdr_lvds_lane_delays.rpt`
- `libresdr_timing_summary.rpt`
- `libresdr_check_timing.rpt`

Do not restore a global `Performance_Explore` implementation override to make
an unrelated path pass. Correct real internal violations locally by registering
long logic, controlling fanout, or applying justified CDC constraints.

The PPS-counter TDD gate uses registered boundary events rather than
combinational 32-bit range comparators at the 245.76 MHz clock. Its half-open
window behavior has a host-side regression:

```powershell
python hdl/pps_counter/test_tdd_window_model.py
```

### 3. Build Linux and stage the SD image

```sh
bash docker-run.sh --target libresdr \
  --prebuilt-bit output/libresdr-hdl/system_top.bit
```

### 4. Generate BOOT.bin with Windows bootgen

```powershell
.\tools\finalize-libresdr-sd.ps1 -VivadoRoot C:\Xilinx
```

Copy the **contents** of `output/libresdr-sd/` to the root of the FAT32 SD card.

## Expected devices and addresses

| Function | Interface |
|---|---|
| GPS UART | `/dev/ttyUL0`, 9600 8N1 |
| Linux PPS | `/dev/pps0`, EMIO GPIO 71 |
| AXI UART Lite | `0x40600000`, GIC SPI 54 (Linux IRQ 57 on the tested image) |
| AXI TDD (`CONFIG_ADI_AXI_TDD`) | `0x7C440000` |
| PPS counter | `0x7C460000` |
| Telemetry | ZMQ PUB 5560 / REP 5561 |
| Capture control | ZMQ REP 5562 |

## Hardware acceptance checklist

First boot with RF output terminated or otherwise safely configured.

```sh
cat /etc/gps-timing-board
ls -l /dev/ttyUL0 /dev/pps0
stty -F /dev/ttyUL0 9600 raw -echo
# gpsd normally owns ttyUL0; use gpsmon, or stop gpsd before a raw `cat`.
gpsmon
ppstest /dev/pps0

chronyc sources -v
chronyc tracking

devmem 0x7C460000 32
devmem 0x7C460008 32
devmem 0x7C440000 32

iio_info
iio_readdev -s 8192 -b 8192 cf-ad9361-lpc voltage0 voltage1 > /tmp/rx.iq
pluto_zmqd --print
```

With capture clients idle, run the packaged LVDS acceptance test:

```sh
verify_lvds.sh | tee /tmp/libresdr-lvds-$(date +%Y%m%d-%H%M%S).txt
```

It rejects a missing RX IIO device or boot-time tuning failure, runs the
kernel's non-transmitting 16x16 RX PRBS clock/data-delay analysis, requires a
passing run with at least two delay settings of margin on each side, and reads
8192 samples from both receive channels. The matrix characterizes the complete
AD9361 + PCB + FPGA link; it must not be reported as PCB-only skew. Record the
matrix with the bitstream SHA256, board revision, sample rate, temperature, and
cold-boot count.

Then run `hdl/pps_counter/tdd_verify.sh` and
`hdl/pps_counter/tdd_tx_test.sh`. Verify PPS loss enters holdover, PPS return
reacquires, non-TDD streaming still works, and the ZMQ capture endpoint returns
a timestamped SigMF capture.

The target is not considered hardware validated until a cold SD boot passes
Ethernet, both RX channels, TX, GPS/chrony, sample-clock discipline, TDD capture,
and both ZMQ services.

## QSPI promotion after SD validation

Once the SD-booted image has passed the checklist above, you can promote the
same firmware to QSPI and stop rewriting SD cards for normal updates:

```powershell
python -m pip install paramiko
python flash_libresdr_qspi.py --host <board-ip> --run-lvds-test --yes
```

The helper flashes `output/libre.frm` to the firmware/FIT MTD partition only.
It verifies the transfer on the board before writing, refuses bootloader/env
partitions, reboots, and performs a quick IIO/PPS smoke check. It does not write
`BOOT.bin`, FSBL, U-Boot, or the U-Boot environment.

See [`LIBRESDR_QSPI.md`](LIBRESDR_QSPI.md) for the full safety notes and
options such as `--no-reboot`. Read
[`LIBRESDR_RECOVERY.md`](LIBRESDR_RECOVERY.md) before the first QSPI experiment.

## Recovery

For SD-only testing, remove the SD card and boot the previously known-good
LibreSDR card. Retain a copy of the upstream `baseclock_cpu750_ddr525` SD image
before testing.

If a QSPI-promoted firmware does not boot, recover with the known-good SD card or
U-Boot/DFU path. The QSPI promotion helper writes only the firmware partition, so
the bootloader should remain intact unless it was already damaged or a separate
bootloader write was attempted. The detailed recovery ladder is in
[`LIBRESDR_RECOVERY.md`](LIBRESDR_RECOVERY.md).
