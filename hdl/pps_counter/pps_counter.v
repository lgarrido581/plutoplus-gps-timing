// =============================================================================
// pps_counter.v  -  GPS-timing helper for Pluto+ (xo_correction / TDOA)
//
// A free-running counter clocked by `cnt_clk` (wire this to the AD9361/63 sample
// clock so it measures the AD936x reference that xo_correction tunes), with an
// OPTIONAL hardware latch on a PPS rising edge. Exposed as an AXI4-Lite slave.
//
// Two usage modes (the IP supports both; pick per how you wire `pps_in`):
//   * SOFTWARE latch (no extra FPGA pin): leave pps_in tied 0; read LIVE_COUNT
//     from the PPS IRQ handler (/dev/pps0 on MIO9). ~us jitter -> fine for
//     frequency discipline (xo_correction).
//   * HARDWARE latch (needs PPS routed to a PL pin): drive pps_in; read
//     PPS_COUNT/PPS_DELTA -> sample-accurate (1 cnt_clk period), for TDOA.
//
// Dual-input mux (LibreSDR CN1 vs front MMCX; Pluto ties pps_in_alt=0):
//   CTRL[2] selects the active PPS: 0 = pps_in, 1 = pps_in_alt (default 0).
//   `pps_selected` mirrors the chosen pin for EMIO /dev/pps0 (or leave open).
//
// Register map (AXI4-Lite, 32-bit words, offset from base):
//   0x00 ID        RO  0x50505343 ("PPSC")
//   0x04 CTRL      RW  bit0 enable(1=run, default 1), bit1 clear(self-clearing, reads 0),
//                      bit2 pps_src (0=pps_in, 1=pps_in_alt), bits[5:4] gpio_out
//                      (I/O-voltage test outputs; default 0)
//   0x08 STATUS    RO  bit0 pps_present = (PPS_SEQ != 0): >=1 PPS edge since reset
//                      (sticky -- not liveness; watch PPS_SEQ advance for that),
//                      bit1 pps_src mirror
//   0x0C LIVE_COUNT RO current free-running counter (CDC-synced snapshot)
//   0x10 PPS_COUNT RO  counter latched at the last PPS rising edge
//   0x14 PPS_DELTA RO  PPS_COUNT(n) - PPS_COUNT(n-1)  (== cnt_clk Hz when locked)
//   0x18 PPS_SEQ   RO  number of PPS rising edges observed
//   --- PPS-aligned TDD frame timing (see TDD_PPS_DESIGN.md) ---
//   0x1C TDD_CTRL  RW  bit0 enable, bit1 pps_sync_en (reset frame on PPS),
//                      bit2 drive_pins (drive ENABLE/TXNRX), bit3 txnrx_pol, bit4 enable_pol
//   0x20 FRAME_LEN RW  frame length in cnt_clk samples (must divide samples/PPS)
//   0x24 RX_START  RW  RX window opens at this frame-count
//   0x28 RX_STOP   RW  RX window closes (window=[start,stop); 0 disables)
//   0x2C TX_START  RW  TX window opens
//   0x30 TX_STOP   RW  TX window closes (0 disables)
//   0x34 FRAME_POS RO  live frame counter (CDC-synced)
//   0x38 FRAME_SEQ RO  frames elapsed since the last PPS (confirms FRAME_LEN divides the second)
//   Configure while TDD disabled (TDD_CTRL.enable=0), then enable (CDC contract).
//   --- DMA-start latch (latch_trig = the RX-DMA sync) ---
//   0x3C LATCH_COUNT RO counter latched at the last latch_trig rising edge
//                      (= cnt_clk count of sample[0] of a gated capture)
//   0x40 LATCH_SEQ RO  number of latch_trig rising edges observed
//   Unlisted offsets in 0x00-0x7C read 0. (Images built before LATCH_* used a 6-bit
//   decode, so there 0x40 aliases 0x00 and reads the ID.)
//
// Notes:
//   * 32-bit counter wraps ~107 s at 40 MHz / ~43 s at 100 MHz; far longer than
//     the 1 s PPS interval, and PPS_DELTA is computed modulo-2^32 so wrap is fine.
//   * LIVE_COUNT crosses clock domains via a Gray-code 2-FF synchronizer.
//   * PPS_* update at most once/sec (cnt_clk), so a simple 2-FF sync is safe.
// =============================================================================
`timescale 1ns/1ps

module pps_counter #(
    parameter integer C_S_AXI_ADDR_WIDTH = 7,   // 0x00-0x7C (added LATCH_* at 0x3C/0x40)
    parameter integer C_S_AXI_DATA_WIDTH = 32
) (
    // ---- counter clock domain ----
    input  wire                              cnt_clk,     // e.g. AD936x sample clk
    input  wire                              cnt_resetn,  // active-low reset
    input  wire                              pps_in,      // primary PPS (tie 0 if unused)
    // Alternate PPS input for runtime mux (LibreSDR: CN1 vs MMCX). Tie 0 on
    // single-pin boards (Pluto+). Selected by CTRL[2]; see pps_selected.
    input  wire                              pps_in_alt,
    // DMA-start latch trigger: wire to the RX-DMA sync itself (= the transfer-start
    // level; on Pluto+ the dma_sync_or/Res output, axi_tdd tdd_channel_1 | tdd_enable,
    // see docker-build-inner.sh). A rising edge latches the free-run counter ->
    // LATCH_COUNT (0x3C) = the exact cnt_clk count of sample[0] of a TDD-gated
    // capture, with NO host read race. Pure observe (a fan-out load) -> never gates
    // the DMA, so it cannot wedge RX. Tie 0 if unused. Same cnt_clk domain (no CDC).
    input  wire                              latch_trig,
    output wire [1:0]                        gpio_out,    // CTRL[5:4]: test outputs (I/O voltage probe)
    // Live mux output (pin domain): feed EMIO pps-gpio so /dev/pps0 follows CTRL[2].
    output wire                              pps_selected,

    // ---- PPS-aligned TDD frame timing (cnt_clk domain) ----
    // tdd_sync is a 1-cyc pulse at each frame start, re-anchored to the GPS second
    // on every PPS edge -> feed it to ADI's TDD/ENSM controller as its sync (Opt A).
    // tdd_enable/tdd_txnrx optionally drive ENABLE/TXNRX directly (Opt B, drive_pins).
    output wire                              tdd_sync,
    output wire                              tdd_enable,
    output wire                              tdd_txnrx,
    // 1-cyc pulse on every PPS rising edge (l_clk domain). Independent of the TDD
    // frame logic -> drives ADI axi_tdd's sync_in to GPS-anchor its frame counter.
    output wire                              pps_tick,
    // High while the PPS window drives tdd_enable (TDD_CTRL enable & drive_pins).
    // For designs whose capture-start input is shared with another source (e.g. a
    // JESD SYSREF into an RX transport layer's external sync): select the PPS
    // window while this is high. Unused on Pluto+/LibreSDR.
    output wire                              tdd_armed,

    // ---- AXI4-Lite slave (FCLK / s_axi_aclk domain) ----
    // Explicit interface attributes. In some projects (seen in ADI's 2023_R2
    // ZynqMP designs, Vivado 2023.2) module-reference inference takes the
    // parameter-sized ports for an interface array and builds no s_axi interface,
    // so ad_cpu_interconnect fails. They name the interface that inference
    // produces where it works (s_axi, AXI4-Lite, same clock/reset). Metadata only.
    (* X_INTERFACE_INFO = "xilinx.com:signal:clock:1.0 s_axi_aclk CLK" *)
    (* X_INTERFACE_PARAMETER = "ASSOCIATED_BUSIF s_axi, ASSOCIATED_RESET s_axi_aresetn" *)
    input  wire                              s_axi_aclk,
    (* X_INTERFACE_INFO = "xilinx.com:signal:reset:1.0 s_axi_aresetn RST" *)
    (* X_INTERFACE_PARAMETER = "POLARITY ACTIVE_LOW" *)
    input  wire                              s_axi_aresetn,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 s_axi AWADDR" *)
    (* X_INTERFACE_PARAMETER = "PROTOCOL AXI4LITE" *)
    input  wire [C_S_AXI_ADDR_WIDTH-1:0]     s_axi_awaddr,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 s_axi AWPROT" *)
    input  wire [2:0]                        s_axi_awprot,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 s_axi AWVALID" *)
    input  wire                              s_axi_awvalid,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 s_axi AWREADY" *)
    output reg                               s_axi_awready,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 s_axi WDATA" *)
    input  wire [C_S_AXI_DATA_WIDTH-1:0]     s_axi_wdata,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 s_axi WSTRB" *)
    input  wire [(C_S_AXI_DATA_WIDTH/8)-1:0] s_axi_wstrb,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 s_axi WVALID" *)
    input  wire                              s_axi_wvalid,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 s_axi WREADY" *)
    output reg                               s_axi_wready,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 s_axi BRESP" *)
    output reg  [1:0]                        s_axi_bresp,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 s_axi BVALID" *)
    output reg                               s_axi_bvalid,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 s_axi BREADY" *)
    input  wire                              s_axi_bready,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 s_axi ARADDR" *)
    input  wire [C_S_AXI_ADDR_WIDTH-1:0]     s_axi_araddr,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 s_axi ARPROT" *)
    input  wire [2:0]                        s_axi_arprot,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 s_axi ARVALID" *)
    input  wire                              s_axi_arvalid,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 s_axi ARREADY" *)
    output reg                               s_axi_arready,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 s_axi RDATA" *)
    output reg  [C_S_AXI_DATA_WIDTH-1:0]     s_axi_rdata,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 s_axi RRESP" *)
    output reg  [1:0]                        s_axi_rresp,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 s_axi RVALID" *)
    output reg                               s_axi_rvalid,
    (* X_INTERFACE_INFO = "xilinx.com:interface:aximm:1.0 s_axi RREADY" *)
    input  wire                              s_axi_rready
);

    // ----------------------------------------------------------------- //
    // Control bits live in the AXI domain, synced into the counter domain
    // ----------------------------------------------------------------- //
    reg        ctrl_enable  = 1'b1;
    reg        ctrl_clear   = 1'b0;    // pulse
    reg        ctrl_pps_src = 1'b0;    // 0=pps_in, 1=pps_in_alt
    reg  [1:0] ctrl_gpio    = 2'b00;   // CTRL[5:4] -> gpio_out (I/O voltage test)
    assign     gpio_out     = ctrl_gpio;
    // Combinatorial pin mux for EMIO (GPIO can tolerate async select glitch on write).
    assign     pps_selected = ctrl_pps_src ? pps_in_alt : pps_in;
    reg  [1:0] en_sync, clr_sync, src_sync;
    always @(posedge cnt_clk) begin
        en_sync  <= {en_sync[0],  ctrl_enable};
        clr_sync <= {clr_sync[0], ctrl_clear};
        src_sync <= {src_sync[0], ctrl_pps_src};
    end
    wire cnt_en  = en_sync[1];
    wire cnt_clr = clr_sync[1];
    wire pps_mux = src_sync[1] ? pps_in_alt : pps_in;

    // ----------------------------------------------------------------- //
    // TDD config (AXI domain). CDC contract: write these while TDD is
    // DISABLED (tdd_ctrl[0]=0); the cnt_clk side only consumes them once the
    // synced enable is high, by which point the buses are long stable (no
    // multi-bit skew). Reconfigure = disable, write, re-enable.
    // ----------------------------------------------------------------- //
    reg  [4:0]  tdd_ctrl  = 5'd0;   // 0 enable, 1 pps_sync_en, 2 drive_pins, 3 txnrx_pol, 4 enable_pol
    reg  [31:0] frame_len = 32'd0;  // frame length in cnt_clk samples (must divide samples/PPS)
    reg  [31:0] rx_start  = 32'd0;
    reg  [31:0] rx_stop   = 32'd0;  // RX window = [rx_start, rx_stop); disabled when rx_stop==0
    reg  [31:0] tx_start  = 32'd0;
    reg  [31:0] tx_stop   = 32'd0;  // TX window = [tx_start, tx_stop); disabled when tx_stop==0
    // Boundary-minus-two values are calculated once in the 100 MHz AXI
    // domain. Equality detectors set one-cycle event registers ahead of each
    // boundary, keeping their carry chains out of the window/DMA control path.
    reg  [31:0] frame_len_m2 = 32'hFFFFFFFE;
    reg  [31:0] rx_start_m2  = 32'hFFFFFFFE;
    reg  [31:0] rx_stop_m2   = 32'hFFFFFFFE;
    reg  [31:0] tx_start_m2  = 32'hFFFFFFFE;
    reg  [31:0] tx_stop_m2   = 32'hFFFFFFFE;
    reg         frame_len_valid = 1'b0;
    reg         frame_len_one   = 1'b0;
    reg         rx_zero_active  = 1'b0;
    reg         tx_zero_active  = 1'b0;
    reg         rx_start_one    = 1'b0;
    reg         rx_stop_one     = 1'b0;
    reg         tx_start_one    = 1'b0;
    reg         tx_stop_one     = 1'b0;

    // 2-FF sync config into cnt_clk (stable-while-enabled contract above)
    reg  [4:0]  tdc_s1, tdc_s2;
    reg  [31:0] flen_s1, flen_s2, rxa_s1, rxa_s2, rxo_s1, rxo_s2, txa_s1, txa_s2, txo_s1, txo_s2;
    reg  [31:0] flenm2_s1, flenm2_s2, rxam2_s1, rxam2_s2, rxom2_s1, rxom2_s2;
    reg  [31:0] txam2_s1, txam2_s2, txom2_s1, txom2_s2;
    reg  [7:0]  tdf_s1, tdf_s2;
    always @(posedge cnt_clk) begin
        tdc_s1  <= tdd_ctrl;  tdc_s2  <= tdc_s1;
        flen_s1 <= frame_len; flen_s2 <= flen_s1;
        rxa_s1  <= rx_start;  rxa_s2  <= rxa_s1;
        rxo_s1  <= rx_stop;   rxo_s2  <= rxo_s1;
        txa_s1  <= tx_start;  txa_s2  <= txa_s1;
        txo_s1  <= tx_stop;   txo_s2  <= txo_s1;
        flenm2_s1 <= frame_len_m2; flenm2_s2 <= flenm2_s1;
        rxam2_s1  <= rx_start_m2;  rxam2_s2  <= rxam2_s1;
        rxom2_s1  <= rx_stop_m2;   rxom2_s2  <= rxom2_s1;
        txam2_s1  <= tx_start_m2;  txam2_s2  <= txam2_s1;
        txom2_s1  <= tx_stop_m2;   txom2_s2  <= txom2_s1;
        tdf_s1 <= {tx_stop_one, tx_start_one, rx_stop_one, rx_start_one,
                   tx_zero_active, rx_zero_active, frame_len_one, frame_len_valid};
        tdf_s2 <= tdf_s1;
    end
    wire        tdd_en    = tdc_s2[0];
    wire        tdd_ppsr  = tdc_s2[1];   // re-anchor frame on PPS
    wire        tdd_drive = tdc_s2[2];
    wire        tdd_txpol = tdc_s2[3];
    wire        tdd_enpol = tdc_s2[4];
    wire        flen_valid_s2 = tdf_s2[0];
    wire        flen_one_s2   = tdf_s2[1];
    wire        rx_zero_s2    = tdf_s2[2];
    wire        tx_zero_s2    = tdf_s2[3];
    wire        rxa_one_s2    = tdf_s2[4];
    wire        rxo_one_s2    = tdf_s2[5];
    wire        txa_one_s2    = tdf_s2[6];
    wire        txo_one_s2    = tdf_s2[7];

    // ----------------------------------------------------------------- //
    // Counter domain: free-run counter + PPS edge detect + latch
    // ----------------------------------------------------------------- //
    reg  [31:0] counter   = 32'd0;
    reg  [31:0] pps_count = 32'd0;
    reg  [31:0] pps_prev  = 32'd0;
    reg  [31:0] pps_delta = 32'd0;
    reg  [31:0] pps_seq   = 32'd0;
    reg  [1:0]  pps_meta  = 2'b00;     // sync PPS into cnt_clk
    reg         pps_d     = 1'b0;
    reg         pps_tick_r = 1'b0;     // registered 1-cyc PPS-edge pulse -> axi_tdd sync
    wire        pps_s     = pps_meta[1];
    wire        pps_rise  = pps_s & ~pps_d;
    assign      pps_tick  = pps_tick_r;

    always @(posedge cnt_clk or negedge cnt_resetn) begin
        if (!cnt_resetn) begin
            counter <= 0; pps_count <= 0; pps_prev <= 0;
            pps_delta <= 0; pps_seq <= 0; pps_meta <= 0; pps_d <= 0; pps_tick_r <= 0;
        end else begin
            pps_meta <= {pps_meta[0], pps_mux};
            pps_d    <= pps_s;
            pps_tick_r <= pps_rise;
            if (cnt_clr) counter <= 0;
            else if (cnt_en) counter <= counter + 32'd1;
            if (pps_rise) begin
                pps_count <= counter;
                pps_prev  <= pps_count;
                pps_delta <= counter - pps_count;  // modulo 2^32
                pps_seq   <= pps_seq + 32'd1;
            end
        end
    end

    // ----------------------------------------------------------------- //
    // PPS-aligned TDD frame counter (cnt_clk domain). Counts samples per frame
    // and reloads 0 on the PPS edge (re-anchor to the GPS second) -> frame phase
    // is common across nodes to +-1 cnt_clk. sync_pulse is a 1-cyc frame-start
    // marker for ADI's TDD controller; in_tx/in_rx drive ENABLE/TXNRX in Opt B.
    // ----------------------------------------------------------------- //
    reg  [31:0] frame_cnt  = 32'd0;
    reg  [31:0] frame_seq  = 32'd0;     // frames since last PPS (resets on PPS)
    reg         sync_pulse = 1'b0;
    reg         in_rx_r    = 1'b0;
    reg         in_tx_r    = 1'b0;
    reg         frame_wrap_r = 1'b0;
    reg         rx_start_event_r = 1'b0;
    reg         rx_stop_event_r  = 1'b0;
    reg         tx_start_event_r = 1'b0;
    reg         tx_stop_event_r  = 1'b0;
    always @(posedge cnt_clk or negedge cnt_resetn) begin
        if (!cnt_resetn) begin
            frame_cnt <= 0; frame_seq <= 0; sync_pulse <= 0;
            in_rx_r <= 0; in_tx_r <= 0;
            frame_wrap_r <= 0;
            rx_start_event_r <= 0; rx_stop_event_r <= 0;
            tx_start_event_r <= 0; tx_stop_event_r <= 0;
        end else begin
            sync_pulse <= 1'b0;
            if (!tdd_en || !flen_valid_s2) begin
                frame_cnt <= 0; frame_seq <= 0;
                // Preload zero-based windows while disabled. Configuration is
                // required to be stable before enable, so the first enabled
                // frame starts with the correct state and no warm-up frame.
                in_rx_r <= rx_zero_s2; in_tx_r <= tx_zero_s2;
                frame_wrap_r <= flen_one_s2;
                rx_start_event_r <= rxa_one_s2; rx_stop_event_r <= rxo_one_s2;
                tx_start_event_r <= txa_one_s2; tx_stop_event_r <= txo_one_s2;
            end else if (pps_rise && tdd_ppsr) begin
                frame_cnt <= 0; frame_seq <= 0; sync_pulse <= 1'b1;  // GPS re-anchor
                in_rx_r <= rx_zero_s2; in_tx_r <= tx_zero_s2;
                frame_wrap_r <= flen_one_s2;
                rx_start_event_r <= rxa_one_s2; rx_stop_event_r <= rxo_one_s2;
                tx_start_event_r <= txa_one_s2; tx_stop_event_r <= txo_one_s2;
            end else if (frame_wrap_r) begin
                frame_cnt <= 0; frame_seq <= frame_seq + 32'd1; sync_pulse <= 1'b1;
                in_rx_r <= rx_zero_s2; in_tx_r <= tx_zero_s2;
                frame_wrap_r <= flen_one_s2;
                rx_start_event_r <= rxa_one_s2; rx_stop_event_r <= rxo_one_s2;
                tx_start_event_r <= txa_one_s2; tx_stop_event_r <= txo_one_s2;
            end else begin
                frame_cnt <= frame_cnt + 32'd1;
                if (rx_start_event_r) in_rx_r <= 1'b1;
                if (rx_stop_event_r)  in_rx_r <= 1'b0;
                if (tx_start_event_r) in_tx_r <= 1'b1;
                if (tx_stop_event_r)  in_tx_r <= 1'b0;
                frame_wrap_r <= (frame_cnt == flenm2_s2);
                rx_start_event_r <= (frame_cnt == rxam2_s2);
                rx_stop_event_r  <= (frame_cnt == rxom2_s2);
                tx_start_event_r <= (frame_cnt == txam2_s2);
                tx_stop_event_r  <= (frame_cnt == txom2_s2);
            end
        end
    end

    assign tdd_sync   = sync_pulse;
    assign tdd_txnrx  = (tdd_en && tdd_drive) ? (in_tx_r ^ tdd_txpol) : 1'b0;
    assign tdd_enable = (tdd_en && tdd_drive) ?
                        ((in_tx_r | in_rx_r) ^ tdd_enpol) : 1'b0;
    assign tdd_armed  = tdd_en && tdd_drive;

    // FRAME_POS CDC: Gray-code (changes every cnt_clk), like live_count
    reg [31:0] fgray;
    always @(posedge cnt_clk) fgray <= bin2gray(frame_cnt);
    reg [31:0] fgray_s1, fgray_s2;
    always @(posedge s_axi_aclk) begin fgray_s1 <= fgray; fgray_s2 <= fgray_s1; end
    wire [31:0] frame_pos = gray2bin(fgray_s2);
    // FRAME_SEQ changes <= once/frame -> 2-FF sync
    reg [31:0] fseq_s1, fseq_s2;
    always @(posedge s_axi_aclk) begin fseq_s1 <= frame_seq; fseq_s2 <= fseq_s1; end

    // ----------------------------------------------------------------- //
    // LIVE_COUNT CDC: Gray-code the free-run counter, 2-FF sync, ungray
    // ----------------------------------------------------------------- //
    function [31:0] bin2gray(input [31:0] b); bin2gray = b ^ (b >> 1); endfunction
    function [31:0] gray2bin(input [31:0] g);
        integer i; reg [31:0] b;
        begin b[31] = g[31];
              for (i=30;i>=0;i=i-1) b[i] = b[i+1] ^ g[i];
              gray2bin = b; end
    endfunction

    reg [31:0] gray_cnt;
    always @(posedge cnt_clk) gray_cnt <= bin2gray(counter);
    reg [31:0] gray_s1, gray_s2;
    always @(posedge s_axi_aclk) begin gray_s1 <= gray_cnt; gray_s2 <= gray_s1; end
    wire [31:0] live_count = gray2bin(gray_s2);

    // ----------------------------------------------------------------- //
    // DMA-start latch: capture `counter` on a rising edge of latch_trig
    // (= the RX-DMA sync, dma_sync_or/Res on Pluto+). latch_count then holds the
    // exact cnt_clk count of the capture's first sample. Both OR inputs are in the
    // cnt_clk (l_clk) domain, so the capture is glitch-free, same-domain. The
    // value changes only on a capture (<=1/frame) -> simple 2-FF sync to AXI like
    // pps_count. latch_seq increments per latch so the host can tell it is fresh.
    // ----------------------------------------------------------------- //
    reg [31:0] latch_count = 32'd0;
    reg [31:0] latch_seq   = 32'd0;
    reg        ltrig_d     = 1'b0;
    always @(posedge cnt_clk) begin
        ltrig_d <= latch_trig;
        if (latch_trig & ~ltrig_d) begin           // rising edge = transfer start
            latch_count <= counter;
            latch_seq   <= latch_seq + 32'd1;
        end
    end
    reg [31:0] lc_s1, lc_s2, lseq_s1, lseq_s2;
    always @(posedge s_axi_aclk) begin
        lc_s1   <= latch_count; lc_s2   <= lc_s1;
        lseq_s1 <= latch_seq;   lseq_s2 <= lseq_s1;
    end

    // PPS_* change <=1/sec -> simple 2-FF sync into AXI domain
    reg [31:0] ppsc_s1, ppsc_s2, ppsd_s1, ppsd_s2, ppss_s1, ppss_s2;
    always @(posedge s_axi_aclk) begin
        ppsc_s1 <= pps_count; ppsc_s2 <= ppsc_s1;
        ppsd_s1 <= pps_delta; ppsd_s2 <= ppsd_s1;
        ppss_s1 <= pps_seq;   ppss_s2 <= ppss_s1;
    end
    wire        pps_present = (ppss_s2 != 32'd0);

    // ----------------------------------------------------------------- //
    // AXI4-Lite write channel
    // ----------------------------------------------------------------- //
    reg [C_S_AXI_ADDR_WIDTH-1:0] awaddr_q;
    always @(posedge s_axi_aclk) begin
        if (!s_axi_aresetn) begin
            s_axi_awready <= 0; s_axi_wready <= 0; s_axi_bvalid <= 0;
            s_axi_bresp <= 0; ctrl_enable <= 1'b1; ctrl_clear <= 1'b0;
            ctrl_pps_src <= 1'b0; ctrl_gpio <= 2'b00;
            tdd_ctrl <= 5'd0; frame_len <= 32'd0;
            rx_start <= 32'd0; rx_stop <= 32'd0; tx_start <= 32'd0; tx_stop <= 32'd0;
            frame_len_m2 <= 32'hFFFFFFFE;
            rx_start_m2 <= 32'hFFFFFFFE; rx_stop_m2 <= 32'hFFFFFFFE;
            tx_start_m2 <= 32'hFFFFFFFE; tx_stop_m2 <= 32'hFFFFFFFE;
            frame_len_valid <= 0; frame_len_one <= 0;
            rx_zero_active <= 0; tx_zero_active <= 0;
            rx_start_one <= 0; rx_stop_one <= 0;
            tx_start_one <= 0; tx_stop_one <= 0;
        end else begin
            ctrl_clear <= 1'b0;  // auto-clear pulse
            // address latch
            if (!s_axi_awready && s_axi_awvalid && s_axi_wvalid) begin
                s_axi_awready <= 1'b1; awaddr_q <= s_axi_awaddr;
            end else s_axi_awready <= 1'b0;
            // data accept
            if (!s_axi_wready && s_axi_wvalid && s_axi_awvalid) s_axi_wready <= 1'b1;
            else s_axi_wready <= 1'b0;
            // perform write
            if (s_axi_awready && s_axi_awvalid && s_axi_wready && s_axi_wvalid) begin
                case (awaddr_q[6:2])
                    4'h1: begin                       // 0x04 CTRL
                        ctrl_enable  <= s_axi_wdata[0];
                        ctrl_clear   <= s_axi_wdata[1];
                        ctrl_pps_src <= s_axi_wdata[2];
                        ctrl_gpio    <= s_axi_wdata[5:4];
                    end
                    4'h7: tdd_ctrl  <= s_axi_wdata[4:0];  // 0x1C TDD_CTRL
                    4'h8: begin
                        frame_len <= s_axi_wdata; frame_len_m2 <= s_axi_wdata - 2;
                        frame_len_valid <= (s_axi_wdata != 0);
                        frame_len_one <= (s_axi_wdata == 1);
                    end
                    4'h9: begin
                        rx_start <= s_axi_wdata; rx_start_m2 <= s_axi_wdata - 2;
                        rx_start_one <= (s_axi_wdata == 1);
                        rx_zero_active <= (s_axi_wdata == 0) && (rx_stop != 0);
                    end
                    4'hA: begin
                        rx_stop <= s_axi_wdata; rx_stop_m2 <= s_axi_wdata - 2;
                        rx_stop_one <= (s_axi_wdata == 1);
                        rx_zero_active <= (rx_start == 0) && (s_axi_wdata != 0);
                    end
                    4'hB: begin
                        tx_start <= s_axi_wdata; tx_start_m2 <= s_axi_wdata - 2;
                        tx_start_one <= (s_axi_wdata == 1);
                        tx_zero_active <= (s_axi_wdata == 0) && (tx_stop != 0);
                    end
                    4'hC: begin
                        tx_stop <= s_axi_wdata; tx_stop_m2 <= s_axi_wdata - 2;
                        tx_stop_one <= (s_axi_wdata == 1);
                        tx_zero_active <= (tx_start == 0) && (s_axi_wdata != 0);
                    end
                    default: ;
                endcase
                s_axi_bvalid <= 1'b1; s_axi_bresp <= 2'b00;
            end else if (s_axi_bvalid && s_axi_bready) s_axi_bvalid <= 1'b0;
        end
    end

    // ----------------------------------------------------------------- //
    // AXI4-Lite read channel
    // ----------------------------------------------------------------- //
    always @(posedge s_axi_aclk) begin
        if (!s_axi_aresetn) begin
            s_axi_arready <= 0; s_axi_rvalid <= 0; s_axi_rresp <= 0; s_axi_rdata <= 0;
        end else begin
            if (!s_axi_arready && s_axi_arvalid) s_axi_arready <= 1'b1;
            else s_axi_arready <= 1'b0;
            if (s_axi_arready && s_axi_arvalid && !s_axi_rvalid) begin
                s_axi_rvalid <= 1'b1; s_axi_rresp <= 2'b00;
                case (s_axi_araddr[6:2])
                    4'h0: s_axi_rdata <= 32'h50505343;     // "PPSC"
                    4'h1: s_axi_rdata <= {26'd0, ctrl_gpio, 1'b0, ctrl_pps_src, 1'b0, ctrl_enable};
                    4'h2: s_axi_rdata <= {30'd0, ctrl_pps_src, pps_present};
                    4'h3: s_axi_rdata <= live_count;
                    4'h4: s_axi_rdata <= ppsc_s2;
                    4'h5: s_axi_rdata <= ppsd_s2;
                    4'h6: s_axi_rdata <= ppss_s2;
                    4'h7: s_axi_rdata <= {27'd0, tdd_ctrl};   // TDD_CTRL
                    4'h8: s_axi_rdata <= frame_len;           // FRAME_LEN
                    4'h9: s_axi_rdata <= rx_start;            // RX_START
                    4'hA: s_axi_rdata <= rx_stop;             // RX_STOP
                    4'hB: s_axi_rdata <= tx_start;            // TX_START
                    4'hC: s_axi_rdata <= tx_stop;             // TX_STOP
                    4'hD: s_axi_rdata <= frame_pos;           // FRAME_POS (live)
                    4'hE: s_axi_rdata <= fseq_s2;             // FRAME_SEQ (since PPS)
                    5'h0F: s_axi_rdata <= lc_s2;              // 0x3C LATCH_COUNT (sample[0] cnt)
                    5'h10: s_axi_rdata <= lseq_s2;            // 0x40 LATCH_SEQ (latches seen)
                    default: s_axi_rdata <= 32'd0;
                endcase
            end else if (s_axi_rvalid && s_axi_rready) s_axi_rvalid <= 1'b0;
        end
    end

endmodule
