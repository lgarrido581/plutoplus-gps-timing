`timescale 1ns/1ps
// Regression for reset and clock-crossing behaviour of pps_counter.
// +define+CNT_HALF=<ns> selects the sample-clock half period.
`ifndef CNT_HALF
 `define CNT_HALF 2.0
`endif
module tb_pps_cdc;
    reg cnt_clk = 0, axi_clk = 0, resetn = 0, pps = 0, cnt_run = 1;
    integer reopened, k;
    always #(`CNT_HALF) if (cnt_run) cnt_clk = ~cnt_clk;
    always #5 axi_clk = ~axi_clk;

    reg  [6:0]  awaddr = 0, araddr = 0;
    reg  [31:0] wdata = 0;
    reg         awvalid = 0, wvalid = 0, arvalid = 0;
    wire        awready, wready, bvalid, arready, rvalid;
    wire [31:0] rdata;
    wire        tdd_sync, tdd_enable, tdd_txnrx;
    integer     failures = 0;

    pps_counter dut (
        .cnt_clk(cnt_clk), .cnt_resetn(resetn), .pps_in(pps), .latch_trig(1'b0),
        .tdd_sync(tdd_sync), .tdd_enable(tdd_enable), .tdd_txnrx(tdd_txnrx),
        .s_axi_aclk(axi_clk), .s_axi_aresetn(resetn),
        .s_axi_awaddr(awaddr), .s_axi_awprot(3'b0), .s_axi_awvalid(awvalid), .s_axi_awready(awready),
        .s_axi_wdata(wdata), .s_axi_wstrb(4'hF), .s_axi_wvalid(wvalid), .s_axi_wready(wready),
        .s_axi_bvalid(bvalid), .s_axi_bready(1'b1),
        .s_axi_araddr(araddr), .s_axi_arprot(3'b0), .s_axi_arvalid(arvalid), .s_axi_arready(arready),
        .s_axi_rdata(rdata), .s_axi_rvalid(rvalid), .s_axi_rready(1'b1)
    );

    task check(input ok, input [511:0] what);
        if (ok !== 1'b1) begin failures = failures + 1; $display("FAIL: %0s", what); end
        else $display("ok:   %0s", what);
    endtask
    task wr(input [6:0] a, input [31:0] d);
        begin
            @(negedge axi_clk); awaddr = a; wdata = d; awvalid = 1; wvalid = 1;
            wait (bvalid); @(negedge axi_clk); awvalid = 0; wvalid = 0; @(negedge axi_clk);
        end
    endtask
    task rd(input [6:0] a, output [31:0] d);
        begin
            @(negedge axi_clk); araddr = a; arvalid = 1;
            wait (rvalid); d = rdata; @(negedge axi_clk); arvalid = 0; @(negedge axi_clk);
        end
    endtask

    // Window outputs may only move just after a sample-clock edge.
    realtime last_edge = 0;
    reg armed_check = 0;
    integer async_moves = 0;
    always @(posedge cnt_clk) last_edge = $realtime;
    always @(tdd_enable or tdd_txnrx)
        if (armed_check && ($realtime - last_edge) > 0.05) async_moves = async_moves + 1;

    integer since_sync, period;
    task measure_period(output integer p);
        integer n;
        begin
            n = 0; p = -1;
            while (tdd_sync !== 1'b1 && n < 2000) begin @(posedge cnt_clk); #0.1; n = n + 1; end
            n = 0; @(posedge cnt_clk); #0.1; n = 1;
            while (tdd_sync !== 1'b1 && n < 2000) begin @(posedge cnt_clk); #0.1; n = n + 1; end
            if (tdd_sync === 1'b1) p = n;
        end
    endtask

    reg [31:0] a, b;
    initial begin
        repeat (10) @(posedge axi_clk); resetn = 1; repeat (20) @(posedge axi_clk);

        // 1. reconfiguring while enabled must not leave the frame counter running away
        wr(7'h20, 32'd200); wr(7'h24, 32'd0); wr(7'h28, 32'd50); wr(7'h1C, 32'h5);
        repeat (150) @(posedge cnt_clk);
        wr(7'h20, 32'd20);
        repeat (40) @(posedge cnt_clk);
        measure_period(period);
        check(period == 20, "shorter FRAME_LEN written while enabled takes effect");

        // 2. a clear request must never be lost on a slow sample clock
        repeat (600) @(posedge cnt_clk);
        rd(7'h0C, a);
        wr(7'h04, 32'h3);
        // status is a snapshot: allow one handshake to apply and one to report
        repeat (40) @(posedge axi_clk); repeat (20) @(posedge cnt_clk);
        rd(7'h0C, b);
        $display("note: before clear %0d, after %0d", a, b);
        check(a > 500 && b < 400, "CTRL.clear resets LIVE_COUNT");

        // 3. reads track the counter
        rd(7'h0C, a); repeat (100) @(posedge cnt_clk); rd(7'h0C, b);
        check(b > a + 90 && b < a + 200, "LIVE_COUNT advances coherently");

        // 4. PPS values arrive
        pps = 1; repeat (10) @(posedge cnt_clk); pps = 0; repeat (300) @(posedge cnt_clk);
        pps = 1; repeat (10) @(posedge cnt_clk); pps = 0; repeat (20) @(posedge cnt_clk);
        rd(7'h18, a); rd(7'h14, b);
        check(a == 2 && b >= 308 && b <= 314, "PPS_SEQ and PPS_DELTA report the two edges");
        rd(7'h08, a); check(a[0], "STATUS.pps_present set");

        // 5. reset assertion between clock edges must not glitch the DMA-facing outputs
        wr(7'h1C, 32'h0); wr(7'h20, 32'd40); wr(7'h28, 32'd40); wr(7'h1C, 32'h5);
        repeat (60) @(posedge cnt_clk);
        check(tdd_enable === 1'b1, "window open before reset");
        armed_check = 1; async_moves = 0;
        @(posedge cnt_clk); #(`CNT_HALF * 0.5); resetn = 0;
        repeat (8) @(posedge cnt_clk); #0.1;
        check(async_moves == 0, "no asynchronous movement on window outputs at reset");
        check(tdd_enable === 1'b0, "window closed after reset");
        armed_check = 0;

        // 6. a reset pulse that happens entirely while the sample clock is stopped
        resetn = 1; repeat (30) @(posedge axi_clk); repeat (30) @(posedge cnt_clk);
        wr(7'h20, 32'd40); wr(7'h24, 32'd0); wr(7'h28, 32'd40); wr(7'h1C, 32'h5);
        repeat (40) @(posedge axi_clk); repeat (600) @(posedge cnt_clk);
        check(tdd_enable === 1'b1, "window open before stopped-clock reset");
        @(negedge cnt_clk); cnt_run = 0;
        repeat (10) @(posedge axi_clk); resetn = 0; repeat (10) @(posedge axi_clk); resetn = 1;
        repeat (10) @(posedge axi_clk); cnt_run = 1;
        repeat (8) @(posedge cnt_clk); #0.1;
        check(dut.counter < 32'd32, "stopped-clock reset pulse still resets the counter");
        reopened = 0;
        repeat (300) begin @(posedge cnt_clk); #0.1; if (tdd_enable === 1'b1) reopened = reopened + 1; end
        check(reopened == 0, "no window from pre-reset configuration after reset");

        // 7. exactly 256 configuration writes and clears while the clock is stopped
        wr(7'h20, 32'd1000); wr(7'h28, 32'd50); wr(7'h1C, 32'h5);
        repeat (40) @(posedge axi_clk); repeat (400) @(posedge cnt_clk);
        @(negedge cnt_clk); cnt_run = 0;
        repeat (10) @(posedge axi_clk);
        for (k = 0; k < 255; k = k + 1) wr(7'h28, 32'd10);
        wr(7'h20, 32'd20);
        for (k = 0; k < 256; k = k + 1) wr(7'h04, 32'h3);
        a = dut.counter; cnt_run = 1;
        repeat (40) @(posedge axi_clk); repeat (60) @(posedge cnt_clk); #0.1;
        check(dut.frame_cnt < 32'd20, "new FRAME_LEN applies after 256 writes");
        check(dut.counter < a, "clear applies after 256 requests");

        if (failures == 0) $display("PPS_CDC_TEST_PASS");
        else $fatal(1, "PPS_CDC_TEST_FAIL count=%0d", failures);
        $finish;
    end
    initial begin #20000000; $fatal(1, "PPS_CDC_TEST_FAIL timeout"); end
endmodule
